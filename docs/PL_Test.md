# PL_Test：PL 版 CRC32 系統測試流程與分析邏輯

> 對應 PS 組員的 PS_Test_1224。流程相同，差別是 CRC32 由 PL 硬體計算，並用腳本 `pl_test.sh` 自動完成量測與分析。
> 平台：ego-xz7（Zynq-7020）、PetaLinux 2018.3、FCLK_CLK0 = 50 MHz

## 0. 準備

- SD 卡：PL 版 `BOOT.BIN`、`image.ub`（rootfs 需含 Samba，見第 5 節）
- 板子：插 USB 隨身碟、網路線，UART 接 PuTTY（115200）
- 登入：`root` / `root`
- 指令總覽：

| 指令 | 對應 PS_Test 的步驟 | 做什麼 |
|---|---|---|
| `pl_test.sh setup` | 第一階段 1～3 | 掛載 USB 到 `/mnt/usb`、建立 Samba 帳號、寫 `smb.conf`、啟動 Samba |
| `pl_test.sh drivers` | 第二階段 1 | 載入 `crc32-gpio-ctrl.ko`、`crc32pl.ko`，硬體自我測試 |
| `pl_test.sh gen` | 1224 測三種檔案大小（準備檔案） | 在 `/mnt/usb` 產生 `test_1KB.txt`、`test_1MB.txt`、`test_50MB.txt` |
| `pl_test.sh bench 5` | 1224 冷讀取 / 暖快取量測 | 每種大小 × 冷讀取 / 暖快取 × 5 次，PS 與 PL 都量，自動產生報告 |
| `pl_test.sh report` | 填表 | 分析最新的量測 log，輸出比較表 |
| `pl_test.sh fsm` | 第二階段 2～3 | 清除基準值，前景執行 PL 版狀態機，log 存檔（按鈕測試） |
| `pl_test.sh all 5` | 全部 | setup → drivers → gen → bench → report |

log 與報告存在 `/mnt/usb/pl_logs/`，電腦可直接經 Samba 開啟。

---

## 第一階段：Samba 環境與傳檔測試

```sh
pl_test.sh setup
```

腳本內容（與 PS_Test 相同的設定）：

1. 確認 `/dev/sda1` 存在；卸載開機自動掛載的位置（例如 `/run/media/sda1`）。
2. 建立 Samba 使用者 `sambauser`（`adduser -S -H -s /bin/false`），設定密碼（預設 `1234`，可用 `SAMBA_PASS=xxxx pl_test.sh setup` 改）。
3. `mount -t vfat -o uid=<sambauser>,gid=65534,umask=0000 /dev/sda1 /mnt/usb`
4. 寫入 `/etc/samba/smb.conf`（原檔備份成 `smb.conf.orig`）：

```ini
[global]
workgroup = WORKGROUP
server role = standalone server
map to guest = Bad User
security = user

[usb_share]
path = /mnt/usb
browseable = yes
writable = yes
valid users = sambauser
create mask = 0666
directory mask = 0777
```

5. `testparm -s` 檢查語法 → `/etc/init.d/samba stop` / `start` → 確認 `smbd` 有在跑。
6. 印出連線位址 `\\<Zynq_IP>\usb_share`。eth0 沒有 IP 時先執行 `udhcpc -i eth0`。

**Verification**：PC A 連線 `\\<Zynq_IP>\usb_share` 存入 `test.txt`，PC B 開啟並修改；板端 `cat /mnt/usb/test.txt` 看到 PC B 修改後的內容。

---

## 第二階段：載入驅動並執行 PL 版狀態機

### 1. 載入 driver 與硬體自我測試

```sh
pl_test.sh drivers
```

| 檢查 | 期待 |
|---|---|
| `lsmod` | `crc32pl`、`crc32_gpio_ctrl` |
| `/dev/crc32pl`、`/dev/crc32_gpio` | 存在 |
| `dmesg` | `CRC32 PL ready: /dev/crc32pl, crc 0x43c00000, irq ..` |
| `crc32bench -t` | SW、PL 都是 `0xCBF43926 OK` |

### 2. 狀態機（按鈕）測試

```sh
pl_test.sh fsm /mnt/usb/test.txt
```

腳本會清除基準值，執行 `crc32-guard-fsm-pl /dev/crc32_gpio /mnt/usb/test.txt both`，並把輸出存到 `/mnt/usb/pl_logs/fsm_<時間>.log`。`both` 模式每次按按鈕 1 都會同時用 PL 與 PS 計算，並印出是否一致。

| 步驟 | 操作 | 期待輸出 | LED |
|---|---|---|---|
| 1 建立基準 | PC A 寫入 test.txt → 按鈕 1 | `INIT -> SAFE (Baseline established ...)` | 恆亮 |
| 2 竄改偵測 | PC B 修改 test.txt → 按鈕 1 | `SAFE -> ALARM (Mismatch! ...)` | 閃爍 |
| 3 解除警報 | 按鈕 2 | `ALARM -> UNTRUSTED (Alarm muted, keep baseline ...)` | 熄滅 |
| 4 仍不一致 | 按鈕 1 | `UNTRUSTED -> ALARM` | 閃爍 |
| 5 信任修改 | 按鈕 3 | `ALARM -> SAFE (Updated baseline ...)` | 恆亮 |
| 6 還原後驗證 | 改回原內容 → 按鈕 1 | `... -> SAFE (Match baseline ...)` | 恆亮 |

每次計算的輸出格式：

```
[CRC32-PL] File=... Size=... CalcTime=... ms HwTime=... ms DMA=... TotalTime=... ms CPU=..% CRC=0x...
[CRC32-PS] File=... Size=... CalcTime=... ms TotalTime=... ms CPU=..% CRC=0x...
[CRC32] PL vs PS: MATCH, speed-up (CalcTime) = ...x
```

**Verification**：四種狀態與 LED 皆正確，且每一筆都是 `MATCH`。

---

## 第三階段：1KB / 1MB / 50MB 效能量測

```sh
pl_test.sh gen
pl_test.sh bench 5
```

### 量測流程（腳本邏輯）

```mermaid
flowchart TD
  A[pl_test.sh bench N] --> B{每個檔案<br/>1KB → 1MB → 50MB}
  B --> C[第 i 次，i = 1..N]
  C --> D["sync + echo 3 > /proc/sys/vm/drop_caches<br/>清除 page cache"]
  D --> E["crc32-guard-fsm-pl --once 檔案 both<br/>→ log 加上 [cold]"]
  E --> F["立刻再跑一次<br/>→ log 加上 [warm]"]
  F --> G{i < N ?}
  G -- 是 --> C
  G -- 否 --> B
  B -- 全部完成 --> H[pl_test.sh report<br/>awk 分析 log]
  H --> I["bench_時間_report.md<br/>比較表"]
```

| 項目 | PS_Test 的做法 | PL_Test 的做法 |
|---|---|---|
| 觸發計算 | 每次手動按按鈕 1 | `--once` 模式自動執行，不用按按鈕 |
| 冷讀取 | 手動在視窗 B 執行 `drop_caches` | 腳本每次自動清除 |
| CPU 佔用率 | 另開視窗跑 `top -d 1`，用眼睛看 | 程式自己計算每一次的 CPU 佔用率並印出 |
| 記錄 | 手動抄 CalcTime / TotalTime | 自動寫 log，再自動統計平均 |
| 比較對象 | 只有 PS | **同一次執行 PS 與 PL 都算**，直接比較 |

### 每一欄是怎麼量的

| 欄位 | 怎麼量 |
|---|---|
| **CalcTime（PS）** | 每讀一塊資料，用 `CLOCK_MONOTONIC` 量查表迴圈的時間，全部加總 |
| **PL 送資料** | `ioctl(CLEAR)` + 每次 `write()` + `ioctl(GET)` 的時間加總。`write()` 把資料複製進 DMA 緩衝區、啟動 DMA 就返回，DMA 和下一段 `read()` 同時進行，所以這個數字可能比 HwTime 還短，**不能當運算時間** |
| **PL HwTime** | IP 的 `CYCLE_CNT ÷ 50 MHz`，硬體真正在算的時間 |
| **TotalTime** | 從開檔到關檔的總時間，包含讀檔 |
| **CPU %** | （計算結束時的 `CLOCK_PROCESS_CPUTIME_ID` − 開始時）÷ TotalTime × 100%。PL 等中斷時程式睡眠，這段不算 CPU 時間 |
| **PL HwTime** | IP 的 `CYCLE_CNT` 暫存器 ÷ 50 MHz，只算 IP 實際收資料的時間 |
| **冷讀取** | 量之前先 `sync; echo 3 > /proc/sys/vm/drop_caches`，資料要從 USB 讀 |
| **暖快取** | 緊接著再量一次，資料已在 Linux page cache（記憶體）中 |

### 分析邏輯（`pl_test.sh report`）

1. 逐行讀 log，只取 `[CRC32-PL]`、`[CRC32-PS]`、`[CRC32] PL vs PS` 三種行。
2. 用 `Size` + 冷/暖 當作分組，例如「1 MB・冷讀取」。
3. 每組分別累加 PS、PL 的 CalcTime、TotalTime、CPU、HwTime，最後除以次數取平均。
4. 加速倍數：`運算加速 = PS CalcTime ÷ PL HwTime`、`Total 加速 = PS TotalTime ÷ PL TotalTime`。
5. 正確性：每一筆 CRC 都要等於期待值（1KB = `0x4AC297AA`、1MB = `0xE6568D53`、50MB = `0xDD92ABBE`），而且不能出現 `MISMATCH`；任何一筆不對，該組標 ❌。
6. 輸出 Markdown 表格到螢幕與 `/mnt/usb/pl_logs/bench_<時間>_report.md`。

報告表格欄位：

| 檔案 | 讀取 | 次數 | PS CalcTime | PL HwTime | 運算加速 | PL 送資料 | PS TotalTime | PL TotalTime | Total 加速 | PS CPU | PL CPU | CRC32 | 正確 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 KB | 冷讀取 | 5 | | | | | | | | | | 0x4AC297AA | |
| 1 KB | 暖快取 | 5 | | | | | | | | | | 0x4AC297AA | |
| 1 MB | 冷讀取 | 5 | | | | | | | | | | 0xE6568D53 | |
| 1 MB | 暖快取 | 5 | | | | | | | | | | 0xE6568D53 | |
| 50 MB | 冷讀取 | 5 | | | | | | | | | | 0xDD92ABBE | |
| 50 MB | 暖快取 | 5 | | | | | | | | | | 0xDD92ABBE | |

### 結果解讀重點

- **PL HwTime 應等於理論值**：1MB = 5.243 ms、50MB = 262.144 ms（檔案大小 ÷ 4 bytes ÷ 50 MHz）。
- **冷讀取的 TotalTime 會被 USB 讀取速度拉長**，PS 與 PL 都一樣；比較「純計算」要看 PS CalcTime 和 PL HwTime。
- **一定要先掛上隨身碟**：`/mnt/usb` 沒掛載時只是 RAM 裡的資料夾，量到的是記憶體速度，冷讀取和暖快取會一樣。`gen` / `bench` 會檢查，沒掛上就停止（只想用 RAM 測可加 `ALLOW_RAM=1`）。
- **小檔案（1KB）PL 較慢**：系統呼叫、啟動 DMA、等中斷的固定成本大於計算時間。
- **大檔案 PL 較快，且 CPU 佔用低**：CPU 只花在把資料複製到 DMA buffer。
- 已知的 `crc32bench` 結果（資料預先讀入記憶體，不含讀檔）：50MB PS 790 ms、PL 266 ms（2.98x），CPU 100% → 28%。

---

## 5. 映像檔需要 Samba（建置時）

PL 版 PetaLinux 專案若沒有 Samba，`pl_test.sh setup` 會顯示警告並跳過 Samba。加入方式（在虛擬機）：

```bash
cd ~/crc32-pl
WITH_SAMBA=1 ./scripts/add_to_petalinux.sh ~/crc32_pl_linux ~/hw_crc32
```

（PetaLinux 2018.3 的 rootfs 選單沒有 samba，腳本改在 `project-spec/meta-user/conf/petalinuxbsp.conf` 加入 `IMAGE_INSTALL_append = " samba dosfstools"`。）只需更新 SD 卡的 `image.ub`。

## 6. 後續維護

- USB 未正常卸載：`umount /mnt/usb; fsck.vfat -a /dev/sda1`
- 隨身碟裝置名稱不同：`USB_DEV=/dev/sdb1 pl_test.sh setup`
- 重開機後 `/var/lib/crc32_guard/` 與 Samba 設定會清空（rootfs 在 RAM），重新執行 `pl_test.sh setup`、`pl_test.sh drivers`
