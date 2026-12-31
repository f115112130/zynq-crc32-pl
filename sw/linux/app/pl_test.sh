#!/bin/sh
# =============================================================================
# pl_test.sh -- PL 版 CRC32 系統的板端測試腳本（對應 PS 組員的 PS_Test 流程）
#
#   pl_test.sh net            設定不重複的 MAC（BOARD_MAC，預設 02:12:34:56:78:9a）並 DHCP
#   pl_test.sh setup          第一階段：net + 掛載 USB 到 /mnt/usb、設定並啟動 Samba
#   pl_test.sh drivers        載入 crc32-gpio-ctrl.ko / crc32pl.ko，硬體自我測試
#   pl_test.sh gen            在 /mnt/usb 產生 test_1KB.txt / test_1MB.txt / test_50MB.txt
#   pl_test.sh bench [N]      1KB / 1MB / 50MB × 冷讀取 / 暖快取 × N 次（預設 5），PS 與 PL 都量
#   pl_test.sh report [log]   分析 log，輸出比較表（預設最新的 bench log）
#   pl_test.sh fsm [file]     第二階段：清除基準值，前景執行狀態機（按鈕測試），log 存檔
#   pl_test.sh all [N]        setup → drivers → gen → bench → report
#
# 可用環境變數：USB_DEV（預設 /dev/sda1）、USB_DIR（預設 /mnt/usb）、SAMBA_USER（sambauser）、SAMBA_PASS（1234）
# log 與報告都存在 /mnt/usb/pl_logs/，可直接從電腦經 Samba 開啟。
# =============================================================================

USB_DEV=${USB_DEV:-/dev/sda1}
USB_DIR=${USB_DIR:-/mnt/usb}
LOG_DIR=$USB_DIR/pl_logs
SAMBA_USER=${SAMBA_USER:-sambauser}
SAMBA_PASS=${SAMBA_PASS:-1234}
FSM=crc32-guard-fsm-pl
KDIR=/lib/modules/$(uname -r)/extra
BASELINE=/var/lib/crc32_guard/baseline.crc32
SIZES="1KB 1MB 50MB"

say()  { echo; echo "===== $* ====="; }
ok()   { echo "  [OK]   $*"; }
warn() { echo "  [WARN] $*"; }
fail() { echo "  [FAIL] $*"; }
ts()   { date +%Y%m%d_%H%M%S; }
# 沒掛上隨身碟時 /mnt/usb 只是 RAM 裡的資料夾，量到的會是記憶體速度
need_usb() {
    grep -q " $USB_DIR " /proc/mounts && return 0
    [ "${ALLOW_RAM:-0}" = "1" ] && { warn "$USB_DIR 沒有掛載隨身碟，ALLOW_RAM=1：用 RAM 測"; return 0; }
    fail "$USB_DIR 沒有掛載隨身碟（先 pl_test.sh setup；只想用 RAM 測就加 ALLOW_RAM=1）"
    return 1
}

# ----------------------------------------------------------------------------- net
# PetaLinux 預設每塊板子的 MAC 都是 00:0a:35:00:1e:53 → 同一個網路上好幾塊板子會拿到同一個 IP
BOARD_MAC=${BOARD_MAC:-02:12:34:56:78:9a}
do_net() {
    say "0. 網路（MAC $BOARD_MAC）"
    cur=$(cat /sys/class/net/eth0/address 2>/dev/null)
    if [ "$cur" != "$BOARD_MAC" ]; then
        ifconfig eth0 down
        ifconfig eth0 hw ether "$BOARD_MAC"
        ifconfig eth0 up
        ok "MAC $cur -> $BOARD_MAC"
        sleep 3                                   # 等 link up
    fi
    udhcpc -i eth0 -n -q -t 10 >/dev/null 2>&1 && ok "DHCP 完成" || warn "DHCP 沒拿到 IP（直連電腦時改用 ifconfig eth0 192.168.10.2 up）"
    ifconfig eth0 | grep -E "HWaddr|inet addr"
}

# ----------------------------------------------------------------------------- setup
do_setup() {
    say "1. 掛載 USB 隨身碟到 $USB_DIR"
    if [ ! -b "$USB_DEV" ]; then             # 沒有分割區的隨身碟只有 /dev/sda
        for d in /dev/sda1 /dev/sda /dev/sdb1 /dev/sdb; do
            [ -b "$d" ] && { warn "找不到 $USB_DEV，改用 $d"; USB_DEV=$d; break; }
        done
    fi
    if [ ! -b "$USB_DEV" ]; then
        fail "找不到 $USB_DEV（插好隨身碟後用 dmesg | tail 確認裝置名稱，例如 USB_DEV=/dev/sdb1）"
        return 1
    fi
    mkdir -p $USB_DIR
    # 開機自動掛載的位置先卸載
    for m in $(grep "^$USB_DEV " /proc/mounts | awk '{print $2}'); do
        umount "$m" && ok "已卸載自動掛載點 $m"
    done

    if command -v smbpasswd >/dev/null 2>&1; then
        id "$SAMBA_USER" >/dev/null 2>&1 || \
            adduser -S -H -s /bin/false "$SAMBA_USER" 2>/dev/null || \
            useradd -M -s /bin/false "$SAMBA_USER" 2>/dev/null
        UID_S=$(id -u "$SAMBA_USER" 2>/dev/null || echo 0)
    else
        UID_S=0
    fi
    mount -t vfat -o uid=$UID_S,gid=65534,umask=0000 "$USB_DEV" $USB_DIR || { fail "mount 失敗"; return 1; }
    df -h $USB_DIR | tail -1
    ls -ld $USB_DIR
    ok "USB 已掛載到 $USB_DIR"

    say "2. Samba"
    if ! command -v smbd >/dev/null 2>&1 && [ ! -x /etc/init.d/samba ]; then
        warn "這個映像檔沒有 Samba（petalinux-config -c rootfs 勾選 samba 後重新 build），跳過"
        return 0
    fi
    printf '%s\n%s\n' "$SAMBA_PASS" "$SAMBA_PASS" | smbpasswd -s -a "$SAMBA_USER" >/dev/null && \
        smbpasswd -e "$SAMBA_USER" >/dev/null && ok "Samba 帳號 $SAMBA_USER（密碼 $SAMBA_PASS）"
    [ -f /etc/samba/smb.conf ] && [ ! -f /etc/samba/smb.conf.orig ] && cp /etc/samba/smb.conf /etc/samba/smb.conf.orig
    mkdir -p /etc/samba /var/log/samba
    cat > /etc/samba/smb.conf <<EOF
[global]
workgroup = WORKGROUP
netbios name = CRC32PL
server role = standalone server
security = user
passdb backend = tdbsam
# Windows 11 會先拿自己的登入帳號試；Bad User 會把它變成訪客，而 Win11 封鎖訪客 → 跳密碼錯誤
map to guest = Never
server min protocol = SMB2
server signing = auto
load printers = no
printing = bsd
printcap name = /dev/null
disable spoolss = yes
log file = /var/log/samba/log.%m
max log size = 200
log level = 2

[usb_share]
path = $USB_DIR
browseable = yes
writable = yes
valid users = $SAMBA_USER
create mask = 0666
directory mask = 0777
EOF
    testparm -s >/dev/null 2>&1 && ok "smb.conf 語法正確" || warn "testparm 有警告，請執行 testparm -s 查看"
    # 主機名稱 crc32_pl_linux 不在 /etc/hosts 時，smbd 每次登入都會查 DNS 失敗
    grep -q "$(hostname)" /etc/hosts 2>/dev/null || echo "127.0.1.1 $(hostname)" >> /etc/hosts
    # init 腳本的 stop 只看 pid 檔，舊的 smbd 可能沒被停掉而沿用舊密碼 → 直接全部結束再啟動
    /etc/init.d/samba stop  >/dev/null 2>&1
    killall smbd nmbd >/dev/null 2>&1
    sleep 1
    # rootfs 在 RAM，開機後這些資料夾可能不存在 → smbd 拿不到 domain SID，登入時好時壞
    mkdir -p /var/lib/samba/private /var/run/samba /var/lock /var/cache/samba /var/log/samba
    /etc/init.d/samba start >/dev/null 2>&1
    sleep 1
    sleep 5                                   # smbd 剛啟動的幾秒內登入會失敗
    n=$(ps | grep -v grep | grep -c "smbd -D")
    if [ "$n" -ge 1 ]; then ok "smbd 已啟動（等 5 秒後再從 Windows 連線）"; else fail "smbd 沒有啟動"; fi
    IP=$(ifconfig eth0 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p')
    if [ -n "$IP" ]; then
        ok "電腦連線：\\\\$IP\\usb_share（帳號 $SAMBA_USER / $SAMBA_PASS）"
    else
        warn "eth0 沒有 IP：插網路線後執行 udhcpc -i eth0"
    fi
}

# ----------------------------------------------------------------------------- drivers
do_drivers() {
    say "載入 driver"
    lsmod | grep -q "^crc32pl " || insmod $KDIR/crc32pl.ko
    lsmod | grep -q "^crc32pl " && ok "crc32pl 已載入" || fail "crc32pl 載入失敗"
    lsmod | grep -q "crc32_gpio_ctrl" || insmod $KDIR/crc32-gpio-ctrl.ko
    [ -c /dev/crc32_gpio ] && ok "/dev/crc32_gpio 存在" || fail "/dev/crc32_gpio 不存在"
    [ -c /dev/crc32pl ]    && ok "/dev/crc32pl 存在"    || fail "/dev/crc32pl 不存在"
    dmesg | grep -E "crc32pl|crc32_gpio" | tail -3
    grep -E "crc32" /proc/interrupts

    say "硬體自我測試（\"123456789\" 應為 0xCBF43926）"
    crc32bench -t && ok "PL / PS 都正確" || fail "自我測試失敗"
}

# ----------------------------------------------------------------------------- gen
do_gen() {
    say "產生測試檔到 $USB_DIR"
    need_usb || return 1
    [ -d $USB_DIR ] || mkdir -p $USB_DIR
    crc32bench -g $USB_DIR >/dev/null || { fail "crc32bench -g 失敗"; return 1; }
    for s in $SIZES; do
        mv -f $USB_DIR/test_$s.bin $USB_DIR/test_$s.txt
    done
    sync
    ls -l $USB_DIR/test_*.txt
    echo "  期待值：test_1KB.txt = 0x4AC297AA、test_1MB.txt = 0xE6568D53、test_50MB.txt = 0xDD92ABBE"
}

# ----------------------------------------------------------------------------- bench
drop_cache() { sync; echo 3 > /proc/sys/vm/drop_caches 2>/dev/null; }

do_bench() {
    N=${1:-5}
    need_usb || return 1
    mkdir -p $LOG_DIR
    LOG=$LOG_DIR/bench_$(ts).log
    say "量測：$SIZES × 冷讀取 / 暖快取 × $N 次 → $LOG"
    for s in $SIZES; do
        f=$USB_DIR/test_$s.txt
        [ -f "$f" ] || { fail "找不到 $f，先執行 pl_test.sh gen"; return 1; }
        i=1
        while [ $i -le $N ]; do
            # 冷讀取：PL、PS 各自先清 cache，兩邊都要從 USB 讀（both 會讓先跑的 PL 吃掉 USB 讀取）
            drop_cache
            $FSM --once "$f" pl 2>&1 | sed "s/^/[cold] /" >> "$LOG"
            drop_cache
            $FSM --once "$f" sw 2>&1 | sed "s/^/[cold] /" >> "$LOG"
            # 暖快取：資料已在記憶體，一次跑 both 並比對 PL / PS 結果
            $FSM --once "$f" both 2>&1 | sed "s/^/[warm] /" >> "$LOG"
            echo "  $s 第 $i/$N 次完成"
            i=$((i + 1))
        done
    done
    sync
    ok "原始 log：$LOG"
    do_report "$LOG"
}

# ----------------------------------------------------------------------------- report
do_report() {
    LOG=${1:-$(ls -t $LOG_DIR/bench_*.log 2>/dev/null | head -1)}
    [ -f "$LOG" ] || { fail "找不到 bench log"; return 1; }
    OUT=${LOG%.log}_report.md
    say "分析 $LOG"
    awk '
    function val(line, key,    i, n, f, kv) {          # 取出 key=value 的 value
        n = split(line, f, " ")
        for (i = 1; i <= n; i++) {
            if (index(f[i], key "=") == 1) { split(f[i], kv, "="); return kv[2] }
        }
        return ""
    }
    function human(b) {
        if (b >= 1048576) return sprintf("%d MB", b / 1048576)
        if (b >= 1024)    return sprintf("%d KB", b / 1024)
        return b " B"
    }
    /\[CRC32-PL\]|\[CRC32-PS\]/ {
        mode = ($1 == "[cold]") ? "冷讀取" : "暖快取"
        eng  = ($2 == "[CRC32-PL]") ? "PL" : "PS"
        size = val($0, "Size") + 0
        k = size SUBSEP mode
        if (!(k in seen)) { seen[k] = 1; keys[++nk] = k }
        calc[k, eng]  += val($0, "CalcTime")
        total[k, eng] += val($0, "TotalTime")
        cpu[k, eng]   += val($0, "CPU")
        cnt[k, eng]++
        if (eng == "PL") hw[k] += val($0, "HwTime")
        crc = val($0, "CRC")
        want = (size == 1024) ? "0x4AC297AA" : (size == 1048576) ? "0xE6568D53" : (size == 52428800) ? "0xDD92ABBE" : ""
        if (want != "" && crc != want) bad[k]++
        crcv[k] = crc
    }
    /PL vs PS: MATCH/    { match_n[last_k]++ }
    /\[CRC32-PS\]/        { last_k = k }
    /PL vs PS: MISMATCH/  { mism[last_k]++ }
    END {
        print "| 檔案 | 讀取 | 次數 | PS CalcTime | PL HwTime | 運算加速 | PL 送資料 | PS TotalTime | PL TotalTime | Total 加速 | PS CPU | PL CPU | CRC32 | 正確 |"
        print "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|"
        for (i = 1; i <= nk; i++) {
            k = keys[i]; split(k, p, SUBSEP)
            n = cnt[k, "PL"]; if (n == 0) n = 1
            m = cnt[k, "PS"]; if (m == 0) m = 1
            pc = calc[k, "PS"] / m;  lc = calc[k, "PL"] / n
            pt = total[k, "PS"] / m; lt = total[k, "PL"] / n
            okv = (bad[k] == 0 && mism[k] == 0) ? "✅" : "❌"
            hh = hw[k] / n
            printf "| %s | %s | %d | %.3f ms | %.3f ms | %.2fx | %.3f ms | %.3f ms | %.3f ms | %.2fx | %.0f%% | %.0f%% | %s | %s |\n", \
                human(p[1]), p[2], cnt[k, "PL"], pc, hh, (hh > 0 ? pc / hh : 0), lc, pt, lt, (lt > 0 ? pt / lt : 0), \
                cpu[k, "PS"] / m, cpu[k, "PL"] / n, crcv[k], okv
        }
        print ""
        print "- PS CalcTime：CPU 查表迴圈的時間（不含讀檔）"
        print "- PL HwTime：IP 真正在算的時間 = CYCLE_CNT ÷ 50 MHz；運算加速 = PS CalcTime ÷ PL HwTime"
        print "- PL 送資料：程式花在 write()/ioctl() 的時間。write() 把資料放進 DMA 緩衝區就返回，"
        print "  DMA 和下一段 read() 同時進行，所以它可能比 HwTime 還短，不能當成運算時間"
        print "- TotalTime：含開檔、讀檔（冷讀取 = 先清除 page cache，資料從 USB 讀；暖快取 = 資料已在記憶體）"
        print "- CPU：這次計算的 CPU 時間 / 經過時間（PL 等中斷時睡眠，不計入）"
        print "- 正確：CRC 等於期待值，且 PL 與 PS 結果一致"
    }' "$LOG" | tee "$OUT"
    ok "報告：$OUT"
}

# ----------------------------------------------------------------------------- fsm
do_fsm() {
    f=${1:-$USB_DIR/test.txt}
    mkdir -p $LOG_DIR
    LOG=$LOG_DIR/fsm_$(ts).log
    say "狀態機測試：$f（log：$LOG）"
    rm -f $BASELINE && ok "已清除基準值"
    echo "  按鈕 1 = 驗證 / 建立基準、按鈕 2 = 解除警報（ALARM 時）、按鈕 3 = 信任修改（ALARM 時）、Ctrl+C 結束"
    $FSM /dev/crc32_gpio "$f" both 2>&1 | tee "$LOG"
}

# ----------------------------------------------------------------------------- main
case "$1" in
    net)     do_net ;;
    setup)   do_net; do_setup ;;
    drivers) do_drivers ;;
    gen)     do_gen ;;
    bench)   do_bench "$2" ;;
    report)  do_report "$2" ;;
    fsm)     do_fsm "$2" ;;
    all)     do_net; do_setup || [ "${ALLOW_RAM:-0}" = "1" ] || { fail "USB 沒掛上，停止"; exit 1; }
             do_drivers; do_gen || exit 1; do_bench "$2" ;;
    *) sed -n '3,15p' "$0"; exit 1 ;;
esac
