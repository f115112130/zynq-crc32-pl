#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_DEV_PATH   "/dev/crc32_gpio"
#define DEFAULT_FILE_PATH  "/mnt/usb/test.txt"
#define STATE_DIR_PATH     "/var/lib/crc32_guard"
#define BASELINE_FILE_PATH "/var/lib/crc32_guard/baseline.crc32"
#define IO_BUF_SIZE        (64 * 1024)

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

/* ---------------- CRC32 256-entry 查表法 ---------------- */
static uint32_t crc32_table[256];
static int table_initialized = 0;

void init_crc32_table(void)
{
    uint32_t polynomial = 0xEDB88320U;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (size_t j = 0; j < 8; j++) {
            if (c & 1U)
                c = polynomial ^ (c >> 1);
            else
                c >>= 1;
        }
        crc32_table[i] = c;
    }
    table_initialized = 1;
}

static inline uint32_t crc32_update_chunk(uint32_t crc, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        crc = crc32_table[(crc ^ buf[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc;
}

uint32_t compute_crc32(const void *buf, size_t len)
{
    if (!table_initialized)
        init_crc32_table();
    uint32_t c = 0xFFFFFFFFU;
    c = crc32_update_chunk(c, (const uint8_t *)buf, len);
    return c ^ 0xFFFFFFFFU;
}

/* ---------------- 時間與檔案工具 ---------------- */
static double elapsed_ms(const struct timespec *start, const struct timespec *end)
{
    double sec = (double)(end->tv_sec - start->tv_sec);
    double nsec = (double)(end->tv_nsec - start->tv_nsec) / 1e6;
    return sec * 1000.0 + nsec;
}

static const char *state_to_str(enum fsm_state s)
{
    switch (s) {
    case STATE_INIT:      return "INIT";
    case STATE_SAFE:      return "SAFE";
    case STATE_ALARM:     return "ALARM";
    case STATE_UNTRUSTED: return "UNTRUSTED";
    default:            return "UNKNOWN";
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

static int compute_file_crc32_timed(const char *path, uint32_t *out_crc,
                                    uint64_t *out_bytes, double *out_calc_ms,
                                    double *out_total_ms)
{
    struct timespec t0, t1, t2;
    clock_gettime(CLOCK_MONOTONIC, &t0);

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
    uint64_t total_bytes = 0;
    double calc_ms = 0.0;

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

        total_bytes += (uint64_t)n;

        clock_gettime(CLOCK_MONOTONIC, &t1);
        crc = crc32_update_chunk(crc, io_buf, (size_t)n);
        clock_gettime(CLOCK_MONOTONIC, &t2);
        calc_ms += elapsed_ms(&t1, &t2);
    }

    free(io_buf);
    flock(fd, LOCK_UN);
    close(fd);

    clock_gettime(CLOCK_MONOTONIC, &t2);

    *out_crc = crc ^ 0xFFFFFFFFU;
    *out_bytes = total_bytes;
    *out_calc_ms = calc_ms;
    *out_total_ms = elapsed_ms(&t0, &t2);
    return 0;
}

/* ---------------- 主迴圈：等待按鈕中斷事件並執行 FSM ---------------- */
int main(int argc, char *argv[])
{
    const char *dev_path  = (argc > 1) ? argv[1] : DEFAULT_DEV_PATH;
    const char *file_path = (argc > 2) ? argv[2] : DEFAULT_FILE_PATH;

    init_crc32_table();

    int dev_fd = open(dev_path, O_RDWR);
    if (dev_fd < 0) {
        perror("open /dev/crc32_gpio");
        return 1;
    }

    uint32_t baseline_crc = 0;
    uint32_t latest_crc = 0;
    int has_baseline = 0;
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
            uint64_t bytes = 0;
            double calc_ms = 0.0, total_ms = 0.0;

            if (compute_file_crc32_timed(file_path, &latest_crc, &bytes, &calc_ms, &total_ms) != 0) {
                fprintf(stderr, "[ERR] Verify failed on %s\n", file_path);
                continue;
            }

            printf("[CRC32] File=%s Size=%llu bytes CalcTime=%.3f ms TotalTime=%.3f ms CRC=0x%08X\n",
                   file_path, (unsigned long long)bytes, calc_ms, total_ms, latest_crc);

            if (state == STATE_INIT || !has_baseline) {
                baseline_crc = latest_crc;
                has_baseline = 1;
                if (save_baseline(baseline_crc) == 0) {
                    state = STATE_SAFE;
                    set_led_mode(dev_fd, LED_ON);
                    printf("[FSM] INIT -> SAFE (Baseline established: 0x%08X, LED ON)\n", baseline_crc);
                }
            } else {
                if (latest_crc == baseline_crc) {
                    state = STATE_SAFE;
                    set_led_mode(dev_fd, LED_ON);
                    printf("[FSM] %s -> SAFE (Match baseline 0x%08X, LED ON)\n",
                           state_to_str(state), baseline_crc);
                } else {
                    state = STATE_ALARM;
                    set_led_mode(dev_fd, LED_BLINK);
                    printf("[FSM] -> ALARM (Mismatch! Calc=0x%08X vs Base=0x%08X, LED BLINK)\n",
                           latest_crc, baseline_crc);
                }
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
            if (state == STATE_ALARM) {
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