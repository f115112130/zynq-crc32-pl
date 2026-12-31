/*
 * crc32-guard-fsm-pl.c -- PL 版 CRC32 檔案守護狀態機（user-space app）
 *
 * 由 PS 版 crc32-guard-fsm.c 修改：狀態機、按鈕、LED、基準值檔案完全相同，
 * 只把「計算 CRC32」從 PS 軟體查表法換成 PL 硬體 IP：
 *
 *   檔案 --read()--> app --write()--> /dev/crc32pl (crc32pl.ko)
 *        --> DMA buffer --AXI DMA MM2S--> crc32_axis_0 (CRC32 IP) --irq--> driver
 *   app <--ioctl(CRC32PL_IOC_GET)-- CRC_RESULT 暫存器
 *
 * 用法：crc32-guard-fsm-pl [gpio_dev] [file] [pl|sw|both]
 *       crc32-guard-fsm-pl --once <file> [pl|sw|both]   不用按鈕，算一次就結束（量測用）
 *   pl   (預設) 用 PL 硬體算；/dev/crc32pl 打不開時自動退回 sw
 *   sw   用 PS 軟體查表法（和 PS 版完全相同，方便對照）
 *   both 兩種都算：用 PL 的結果跑狀態機，並印出兩者時間與是否一致（PPA 展示用）
 *
 * 需要：crc32-gpio-ctrl.ko（/dev/crc32_gpio）+ crc32pl.ko（/dev/crc32pl）
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "crc32_pl_ioctl.h"

#define DEFAULT_DEV_PATH   "/dev/crc32_gpio"
#define DEFAULT_FILE_PATH  "/mnt/usb/test.txt"
#define CRC_PL_DEV_PATH    "/dev/crc32pl"
#define STATE_DIR_PATH     "/var/lib/crc32_guard"
#define BASELINE_FILE_PATH "/var/lib/crc32_guard/baseline.crc32"
#define IO_BUF_SIZE        (1024 * 1024)   /* PL：一次送 1 MB 給 DMA，減少系統呼叫 */
#define PL_CLK_MHZ         50.0            /* FCLK_CLK0（Final_SAMBA_CRC32_PL = 50 MHz），用來把 hw_cycles 換算成時間 */

/* LED 模式對應 crc32-gpio-ctrl.c: 0=熄滅, 1=恆亮, 2=閃爍 */
enum led_mode {
    LED_OFF   = 0,
    LED_ON    = 1,
    LED_BLINK = 2
};

enum fsm_state {
    STATE_INIT      = 0,
    STATE_SAFE      = 1,
    STATE_ALARM     = 2,
    STATE_UNTRUSTED = 3
};

enum crc_engine {
    ENGINE_PL   = 0,
    ENGINE_SW   = 1,
    ENGINE_BOTH = 2
};

/* ---------------- PS 軟體版 CRC32（256-entry 查表法，與 PS 版相同） ---------------- */
static uint32_t crc32_table[256];
static int table_initialized = 0;

static void init_crc32_table(void)
{
    uint32_t polynomial = 0xEDB88320U;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (size_t j = 0; j < 8; j++)
            c = (c & 1U) ? (polynomial ^ (c >> 1)) : (c >> 1);
        crc32_table[i] = c;
    }
    table_initialized = 1;
}

static inline uint32_t crc32_update_chunk(uint32_t crc, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i)
        crc = crc32_table[(crc ^ buf[i]) & 0xFFU] ^ (crc >> 8);
    return crc;
}

/* ---------------- 時間與檔案工具 ---------------- */
static double elapsed_ms(const struct timespec *start, const struct timespec *end)
{
    return (double)(end->tv_sec - start->tv_sec) * 1000.0 +
           (double)(end->tv_nsec - start->tv_nsec) / 1e6;
}

static const char *state_to_str(enum fsm_state s)
{
    switch (s) {
    case STATE_INIT:      return "INIT";
    case STATE_SAFE:      return "SAFE";
    case STATE_ALARM:     return "ALARM";
    case STATE_UNTRUSTED: return "UNTRUSTED";
    default:              return "UNKNOWN";
    }
}

static int set_led_mode(int dev_fd, enum led_mode mode)
{
    char buf[8];
    int len = snprintf(buf, sizeof(buf), "%d\n", (int)mode);
    ssize_t w = write(dev_fd, buf, (size_t)len);
    return (w == len) ? 0 : -1;
}

static int save_baseline(uint32_t crc)
{
    if (mkdir(STATE_DIR_PATH, 0755) != 0 && errno != EEXIST) {
        perror("mkdir state dir");
        return -1;
    }
    FILE *fp = fopen(BASELINE_FILE_PATH, "w");
    if (!fp) {
        perror("fopen baseline for write");
        return -1;
    }
    fprintf(fp, "%08X\n", crc);
    fclose(fp);
    return 0;
}

static int load_baseline(uint32_t *out_crc, int *has_baseline)
{
    FILE *fp = fopen(BASELINE_FILE_PATH, "r");
    if (!fp) {
        if (errno == ENOENT) {
            *has_baseline = 0;
            return 0;
        }
        perror("fopen baseline for read");
        return -1;
    }
    unsigned int val = 0;
    if (fscanf(fp, "%x", &val) == 1) {
        *out_crc = (uint32_t)val;
        *has_baseline = 1;
    } else {
        *has_baseline = 0;
    }
    fclose(fp);
    return 0;
}

/* 計算結果 */
struct crc_report {
    uint32_t crc;
    uint64_t bytes;
    double   calc_ms;      /* 只算 CRC 計算（PL：write + 等中斷；SW：查表迴圈） */
    double   total_ms;     /* 含開檔、讀檔 */
    double   hw_ms;        /* PL：IP 實際收資料的時間（hw_cycles / FCLK） */
    uint32_t transfers;    /* PL：DMA 傳輸次數 */
    double   cpu_pct;      /* 這次計算（含讀檔）的 CPU 佔用率 = CPU 時間 / 經過時間 */
};

/* 行程已用掉的 CPU 時間（user + kernel，睡眠等待不算），單位 ms */
static double cpu_ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* PS 軟體版：與原本 compute_file_crc32_timed() 相同 */
static int compute_file_crc32_sw(const char *path, struct crc_report *rep)
{
    struct timespec t0, t1, t2;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    double c0 = cpu_ms_now();

    if (!table_initialized)
        init_crc32_table();
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open target file");
        return -1;
    }
    if (flock(fd, LOCK_SH) != 0) {
        perror("flock target file");
        close(fd);
        return -1;
    }
    uint8_t *io_buf = malloc(IO_BUF_SIZE);
    if (!io_buf) {
        flock(fd, LOCK_UN);
        close(fd);
        return -1;
    }

    uint32_t crc = 0xFFFFFFFFU;
    memset(rep, 0, sizeof(*rep));
    for (;;) {
        ssize_t n = read(fd, io_buf, IO_BUF_SIZE);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("read target file");
            free(io_buf);
            flock(fd, LOCK_UN);
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        rep->bytes += (uint64_t)n;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        crc = crc32_update_chunk(crc, io_buf, (size_t)n);
        clock_gettime(CLOCK_MONOTONIC, &t2);
        rep->calc_ms += elapsed_ms(&t1, &t2);
    }
    free(io_buf);
    flock(fd, LOCK_UN);
    close(fd);

    clock_gettime(CLOCK_MONOTONIC, &t2);
    rep->crc = crc ^ 0xFFFFFFFFU;
    rep->total_ms = elapsed_ms(&t0, &t2);
    rep->cpu_pct  = rep->total_ms > 0 ? 100.0 * (cpu_ms_now() - c0) / rep->total_ms : 0.0;
    if (rep->cpu_pct > 100.0) rep->cpu_pct = 100.0;   /* 時鐘解析度造成的誤差 */
    return 0;
}

/* PL 硬體版：檔案資料交給 /dev/crc32pl，由 AXI DMA 送進 CRC32 IP */
static int compute_file_crc32_pl(const char *path, struct crc_report *rep)
{
    struct timespec t0, t1, t2;
    struct crc32pl_result res;
    int ret = -1;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    double c0 = cpu_ms_now();
    memset(rep, 0, sizeof(*rep));

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open target file");
        return -2;   /* 檔案問題，不是 PL 問題 */
    }
    if (flock(fd, LOCK_SH) != 0) {
        perror("flock target file");
        close(fd);
        return -2;   /* 檔案問題，不是 PL 問題 */
    }

    /* 每次驗證才開 /dev/crc32pl（driver 同時只允許一個使用者，用完就關） */
    int crc_fd = open(CRC_PL_DEV_PATH, O_RDWR);
    uint8_t *io_buf = malloc(IO_BUF_SIZE);
    if (crc_fd < 0 || !io_buf) {
        if (crc_fd < 0)
            perror("open " CRC_PL_DEV_PATH);
        goto out;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (ioctl(crc_fd, CRC32PL_IOC_CLEAR) < 0) {      /* CRC 暫存器回到初值 0xFFFFFFFF */
        perror("CRC32PL_IOC_CLEAR");
        goto out;
    }
    clock_gettime(CLOCK_MONOTONIC, &t2);
    rep->calc_ms += elapsed_ms(&t1, &t2);

    for (;;) {
        ssize_t n = read(fd, io_buf, IO_BUF_SIZE);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("read target file");
            goto out;
        }
        if (n == 0)
            break;
        rep->bytes += (uint64_t)n;

        clock_gettime(CLOCK_MONOTONIC, &t1);
        for (ssize_t off = 0; off < n; ) {          /* 送給硬體（DMA 傳輸由 driver 處理） */
            ssize_t w = write(crc_fd, io_buf + off, (size_t)(n - off));
            if (w <= 0) {
                perror("write " CRC_PL_DEV_PATH);
                goto out;
            }
            off += w;
        }
        clock_gettime(CLOCK_MONOTONIC, &t2);
        rep->calc_ms += elapsed_ms(&t1, &t2);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (ioctl(crc_fd, CRC32PL_IOC_GET, &res) < 0) {  /* 等最後一段 DMA 完成，讀 CRC_RESULT */
        perror("CRC32PL_IOC_GET");
        goto out;
    }
    clock_gettime(CLOCK_MONOTONIC, &t2);
    rep->calc_ms  += elapsed_ms(&t1, &t2);
    rep->crc       = res.crc;
    rep->hw_ms     = res.hw_cycles / PL_CLK_MHZ / 1000.0;
    rep->transfers = res.transfers;
    ret = 0;

out:
    free(io_buf);
    if (crc_fd >= 0)
        close(crc_fd);
    flock(fd, LOCK_UN);
    close(fd);
    clock_gettime(CLOCK_MONOTONIC, &t2);
    rep->total_ms = elapsed_ms(&t0, &t2);
    rep->cpu_pct  = rep->total_ms > 0 ? 100.0 * (cpu_ms_now() - c0) / rep->total_ms : 0.0;
    if (rep->cpu_pct > 100.0) rep->cpu_pct = 100.0;   /* 時鐘解析度造成的誤差 */
    return ret;
}

/* 依模式計算，回傳狀態機要用的 CRC */
static int compute_file_crc32(const char *path, enum crc_engine *engine, uint32_t *out_crc)
{
    struct crc_report pl, sw;

    memset(&pl, 0, sizeof(pl));
    memset(&sw, 0, sizeof(sw));

    if (*engine != ENGINE_SW) {
        int r = compute_file_crc32_pl(path, &pl);
        if (r == -2)                       /* 檔案不存在 / 打不開：不要因此改用 PS */
            return -1;
        if (r != 0) {
            fprintf(stderr, "[WARN] PL CRC32 failed -> fallback to PS software CRC32 (this time)\n");
            /* 只有這次改用 PS，*engine 不改，下次仍先用 PL */
            if (compute_file_crc32_sw(path, &sw) != 0)
                return -1;
            printf("[CRC32-PS] File=%s Size=%llu bytes CalcTime=%.3f ms TotalTime=%.3f ms CPU=%.0f%% CRC=0x%08X\n",
                   path, (unsigned long long)sw.bytes, sw.calc_ms, sw.total_ms, sw.cpu_pct, sw.crc);
            *out_crc = sw.crc;
            return 0;
        } else {
            printf("[CRC32-PL] File=%s Size=%llu bytes CalcTime=%.3f ms HwTime=%.3f ms "
                   "DMA=%u TotalTime=%.3f ms CPU=%.0f%% CRC=0x%08X\n",
                   path, (unsigned long long)pl.bytes, pl.calc_ms, pl.hw_ms, pl.transfers,
                   pl.total_ms, pl.cpu_pct, pl.crc);
        }
    }
    if (*engine == ENGINE_SW || *engine == ENGINE_BOTH) {
        if (compute_file_crc32_sw(path, &sw) != 0)
            return -1;
        printf("[CRC32-PS] File=%s Size=%llu bytes CalcTime=%.3f ms TotalTime=%.3f ms CPU=%.0f%% CRC=0x%08X\n",
               path, (unsigned long long)sw.bytes, sw.calc_ms, sw.total_ms, sw.cpu_pct, sw.crc);
    }
    if (*engine == ENGINE_BOTH) {
        printf("[CRC32] PL vs PS: %s, speed-up (CalcTime) = %.2fx\n",
               pl.crc == sw.crc ? "MATCH" : "MISMATCH!",
               pl.calc_ms > 0 ? sw.calc_ms / pl.calc_ms : 0.0);
    }
    *out_crc = (*engine == ENGINE_SW) ? sw.crc : pl.crc;
    return 0;
}

/* ---------------- 主迴圈：等待按鈕中斷事件並執行 FSM（與 PS 版相同） ---------------- */
int main(int argc, char *argv[])
{
    /* 量測模式：不用按鈕，算一次就結束（給 pl_test.sh 用）
     *   crc32-guard-fsm-pl --once <file> [pl|sw|both]   預設 both */
    if (argc > 1 && !strcmp(argv[1], "--once")) {
        const char *f = (argc > 2) ? argv[2] : DEFAULT_FILE_PATH;
        enum crc_engine e = ENGINE_BOTH;
        uint32_t crc = 0;
        if (argc > 3)
            e = !strcmp(argv[3], "pl") ? ENGINE_PL : !strcmp(argv[3], "sw") ? ENGINE_SW : ENGINE_BOTH;
        init_crc32_table();
        if (compute_file_crc32(f, &e, &crc) != 0)
            return 1;
        fflush(stdout);
        return 0;
    }

    const char *dev_path  = (argc > 1) ? argv[1] : DEFAULT_DEV_PATH;
    const char *file_path = (argc > 2) ? argv[2] : DEFAULT_FILE_PATH;
    enum crc_engine engine = ENGINE_PL;

    if (argc > 3) {
        if (!strcmp(argv[3], "sw"))        engine = ENGINE_SW;
        else if (!strcmp(argv[3], "both")) engine = ENGINE_BOTH;
        else if (strcmp(argv[3], "pl")) {
            fprintf(stderr, "usage: %s [gpio_dev] [file] [pl|sw|both]\n", argv[0]);
            return 1;
        }
    }

    init_crc32_table();

    int dev_fd = open(dev_path, O_RDWR);
    if (dev_fd < 0) {
        perror("open /dev/crc32_gpio");
        return 1;
    }

    /* 開機時確認 PL CRC32 IP 是否可用（同時做 "123456789" 自我檢查） */
    if (engine != ENGINE_SW) {
        struct crc32pl_result res;
        int crc_fd = open(CRC_PL_DEV_PATH, O_RDWR);
        if (crc_fd < 0 || ioctl(crc_fd, CRC32PL_IOC_CLEAR) < 0 || write(crc_fd, "123456789", 9) != 9 ||
            ioctl(crc_fd, CRC32PL_IOC_GET, &res) < 0 || res.crc != 0xCBF43926U) {
            fprintf(stderr, "[BOOT] PL CRC32 IP not available -> using PS software CRC32\n");
            engine = ENGINE_SW;
        } else {
            printf("[BOOT] PL CRC32 IP OK (self-test \"123456789\" = 0x%08X)\n", res.crc);
        }
        if (crc_fd >= 0)
            close(crc_fd);
    }
    printf("[BOOT] CRC32 engine: %s\n",
           engine == ENGINE_PL ? "PL hardware" : engine == ENGINE_SW ? "PS software" : "PL + PS (compare)");

    uint32_t baseline_crc = 0;
    uint32_t latest_crc = 0;
    int has_baseline = 0;
    int has_latest = 0;
    enum fsm_state state = STATE_INIT;

    if (load_baseline(&baseline_crc, &has_baseline) == 0 && has_baseline) {
        state = STATE_SAFE;
        set_led_mode(dev_fd, LED_ON);
        printf("[BOOT] Loaded existing baseline CRC32 = 0x%08X -> State: SAFE\n", baseline_crc);
    } else {
        state = STATE_INIT;
        set_led_mode(dev_fd, LED_OFF);
        printf("[BOOT] No baseline found -> State: INIT\n");
    }
    fflush(stdout);

    for (;;) {
        char line[64];
        ssize_t r = read(dev_fd, line, sizeof(line) - 1);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            perror("read button event");
            break;
        }
        if (r == 0)
            continue;
        line[r] = '\0';

        int btn = 0;
        unsigned int cnt = 0;
        if (sscanf(line, "btn=%d count=%u", &btn, &cnt) != 2) {
            fprintf(stderr, "[WARN] Unexpected event: %s", line);
            continue;
        }

        printf("\n[EVENT] Button %d pressed (irq count=%u), current state=%s\n",
               btn, cnt, state_to_str(state));

        if (btn == 1) {
            /* 按鈕 1 (Verify): 計算 CRC32 並校驗 */
            enum fsm_state prev = state;

            if (compute_file_crc32(file_path, &engine, &latest_crc) != 0) {
                fprintf(stderr, "[ERR] Verify failed on %s\n", file_path);
                continue;
            }
            has_latest = 1;

            if (state == STATE_INIT || !has_baseline) {
                baseline_crc = latest_crc;
                has_baseline = 1;
                if (save_baseline(baseline_crc) == 0) {
                    state = STATE_SAFE;
                    set_led_mode(dev_fd, LED_ON);
                    printf("[FSM] INIT -> SAFE (Baseline established: 0x%08X, LED ON)\n", baseline_crc);
                }
            } else if (latest_crc == baseline_crc) {
                state = STATE_SAFE;
                set_led_mode(dev_fd, LED_ON);
                printf("[FSM] %s -> SAFE (Match baseline 0x%08X, LED ON)\n",
                       state_to_str(prev), baseline_crc);
            } else {
                state = STATE_ALARM;
                set_led_mode(dev_fd, LED_BLINK);
                printf("[FSM] %s -> ALARM (Mismatch! Calc=0x%08X vs Base=0x%08X, LED BLINK)\n",
                       state_to_str(prev), latest_crc, baseline_crc);
            }
        } else if (btn == 2) {
            /* 按鈕 2 (Ack / Mute): 僅在 ALARM 下解除警報，保留舊基準值 */
            if (state == STATE_ALARM) {
                state = STATE_UNTRUSTED;
                set_led_mode(dev_fd, LED_OFF);
                printf("[FSM] ALARM -> UNTRUSTED (Alarm muted, keep baseline 0x%08X, LED OFF)\n",
                       baseline_crc);
            } else {
                printf("[FSM] Button 2 ignored in state %s (only active in ALARM)\n", state_to_str(state));
            }
        } else if (btn == 3) {
            /* 按鈕 3 (Update / Trust): 在 ALARM 下將最新 CRC32 更新為新基準值 */
            if (state == STATE_ALARM && has_latest) {
                baseline_crc = latest_crc;
                has_baseline = 1;
                if (save_baseline(baseline_crc) == 0) {
                    state = STATE_SAFE;
                    set_led_mode(dev_fd, LED_ON);
                    printf("[FSM] ALARM -> SAFE (Updated baseline to 0x%08X, LED ON)\n", baseline_crc);
                }
            } else {
                printf("[FSM] Button 3 ignored in state %s (only active in ALARM)\n", state_to_str(state));
            }
        }

        fflush(stdout);
    }

    close(dev_fd);
    return 0;
}
