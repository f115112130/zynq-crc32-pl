# 基於 Zynq-7000 軟硬體協同設計的網路檔案完整性驗證系統（CRC32）— PL 端

> 專案：`SAMBA_CRC32_PL`（由 `SAMBA_CRC32_PS` 另存，加入 PL 硬體加速）
> 平台：ego-xz7（Zynq-7020）、Vivado 2018.3、PetaLinux 2018.3（Linux 4.14）
> 組員：`TODO 學號 / 姓名`

PS 端把 USB 隨身碟以 Samba 分享給區網電腦，並以 C 狀態機（INIT / SAFE / ALARM / UNTRUSTED）監控檔案是否被竄改。本 repo 是 **PL 端**：用 **AXI DMA（MM2S）** 從 DDR 讀檔案資料，經 **AXI4-Stream** 送進自製的 **CRC32 IP**（每 clock 4 bytes），算完以**中斷**通知 PS，取代 PS 端的軟體查表法。

```
檔案 (USB / Samba) ─> PS 記憶體 ─> crc32pl.ko ─> DMA buffer (DDR)
                                                    │  S_AXI_HP0 (AXI Master)
                                       axi_dma_0 MM2S
                                                    │  AXI4-Stream 32-bit
                                       crc32_axis_0 ──irq──> IRQ_F2P[1]
                                                    │  AXI4-Lite (AXI Slave)
                                       CRC_RESULT ─> crc32_guard_fsm
```

### 實機結果摘要（2026-12-24，ego-xz7，FCLK 50 MHz）
| 檔案 | PS 軟體 | PL 硬體（端到端） | 加速 | CPU 佔用率 |
|---|---|---|---|---|
| 1 KB | 0.015 ms | 0.028 ms | 0.53x | 98% → 75% |
| 1 MB | 15.8 ms | 6.7 ms | 2.37x | 100% → 21% |
| 50 MB | 790 ms | 266 ms | **2.98x** | 100% → **28%** |

CRC 全部與期待值相符，PL / PS 結果一致；PL 版狀態機（按鈕、LED）所有狀態轉換實測通過。

快速導覽：[Breakdown](#2-analysisbreakdown) ｜ [系統狀態機](#36-系統狀態機fsm) ｜ [Block Diagram](#31-block-design-連接) ｜ [APIs](#35-apis) ｜ [PS vs PL 比較](#55-ps-與-pl-的差異) ｜ [CPU 佔用率算法](#56-cpu-佔用率怎麼算)

---

## 1. Specifications

### 1.1 功能
- 計算任意長度資料（0 byte ~ 4 GB）的 IEEE 802.3 CRC-32，結果與 PS 端 `compute_crc32()` 完全相同。
- 大檔案可分成多次 DMA 傳輸，**CRC 在 IP 內跨傳輸累積**，最後讀一次結果即可。
- 每次 DMA 傳輸結束（TLAST）發出 level-high 中斷；PS 端以中斷等待，不需 polling。
- 提供 byte / beat / clock 計數暫存器，用於 PPA 量測。

### 1.2 CRC32 演算法規格（與 PS 端一致）
| 參數 | 值 |
|---|---|
| 多項式 | 0x04C11DB7（reflected：**0xEDB88320**） |
| Init | 0xFFFFFFFF |
| RefIn / RefOut | true / true（每個 byte 低位元先處理） |
| XorOut | 0xFFFFFFFF |
| 檢查值 | `"123456789"` → **0xCBF43926** |

### 1.3 規格
| 項目 | 規格 |
|---|---|
| 運算吞吐量 | 4 bytes / clock（本專案 FCLK_CLK0 = 50 MHz → 200 MB/s；100 MHz 時 400 MB/s） |
| 資料介面 | AXI4-Stream slave 32-bit（TDATA、TKEEP、TLAST、TVALID、TREADY），TREADY 恆為 1 |
| 控制介面 | AXI4-Lite slave 32-bit，接 `ps7_0_axi_periph` |
| DMA | AXI DMA simple mode，只開 MM2S，32-bit，burst 16，長度暫存器 23 bit（單次最多 8 MB） |
| 記憶體路徑 | `axi_dma_0/M_AXI_MM2S` → `S_AXI_HP0`（32-bit）→ DDR |
| 中斷 | `crc32_axis_0/irq` → `xlconcat_0/In1` → IRQ_F2P[1]（GIC 62，DT `<0 30 4>`） |
| Linux 介面 | `/dev/crc32pl`：`write()` 送資料、`ioctl()` / `read()` 取結果 |

### 1.4 暫存器表（crc32_axis_top，AXI4-Lite）
| Offset | 名稱 | R/W | 說明 |
|---|---|---|---|
| 0x00 | CTRL | R/W | bit0 `CLEAR`（寫 1：CRC = 0xFFFFFFFF、計數歸零、DONE 清除，自動回 0）；bit1 `IRQ_EN` |
| 0x04 | STATUS | R / W1C | bit0 `BUSY`（傳輸中：第一個 beat 到 TLAST）；bit1 `DONE`（收到 TLAST，寫 1 清除並清中斷） |
| 0x08 | CRC_RESULT | R | 自上次 CLEAR 以來所有 bytes 的 CRC32（= state ^ 0xFFFFFFFF） |
| 0x0C | BYTE_CNT | R | 收到的 bytes 數（低 32 bit） |
| 0x10 | BEAT_CNT | R | 收到的 stream beats 數 |
| 0x14 | CYCLE_CNT | R | 傳輸期間的 clock 數（PPA 用） |
| 0x18 | ID | R | 固定 0x43524333（"CRC3"） |

`irq = IRQ_EN & DONE`

AXI DMA 只用到 MM2S 的 `DMACR (0x00)`、`DMASR (0x04)`、`SA (0x18)`、`LENGTH (0x28)`，由 driver 直接操作。

### 1.5 驗證方式
| 層級 | 方法 | 比對對象 |
|---|---|---|
| RTL | `hw/tb/run_sim.py`（Icarus Verilog），testbench 模擬 DMA 的 TLAST / TKEEP / 隨機 TVALID 空檔 | Python `zlib.crc32` |
| 實機 | `crc32bench -t`、`crc32bench /tmp/test_*.bin` | PS 端軟體查表法（同 `compute_crc32()`） |

### 1.6 限制
- AXI4-Stream 只支援 32-bit、TKEEP 需為「低位連續」的 bytes（AXI DMA 未開 DRE 時就是如此）。
- DMA buffer 起始位址需 4-byte 對齊（driver 的 buffer 由 `dma_alloc_coherent` 配置，已對齊）。
- 單次 DMA 傳輸 ≤ 8 MB（長度暫存器 23 bit）；driver 預設每次 1 MB，大檔案自動切段。
- driver 同一時間只允許一個程式開啟 `/dev/crc32pl`（其他回傳 `EBUSY`）。
- CYCLE_CNT 為 32 bit，在 100 MHz 下約 42 秒溢位（50 MB 只需約 0.13 秒，足夠）。

### 1.7 效能需求與驗收計畫
每一項都有「驗收標準」與「怎麼驗」，結果對應第 4、5 章的實測。

| # | 類別 | 驗收項目 | 驗收標準 | 驗證方法 | 結果 |
|---|---|---|---|---|---|
| A1 | 功能 | CRC32 正確性 | `"123456789"` = 0xCBF43926；1KB / 1MB / 50MB 與期待值、PS 結果 100% 相同 | RTL 模擬比對 zlib；`crc32bench -t`；`pl_test.sh bench` | ✅ 模擬 19/19；實機兩輪 bench 共 120 次計算（PL 60、PS 60）全對（4.1、5.1-2） |
| A2 | 功能 | 任意長度 | 長度不是 4 的倍數也正確 | 模擬 1/2/3/5/7 bytes、每段 333 bytes；實機 11~13 bytes 檔案 | ✅（4.1、4.5） |
| A3 | 功能 | 狀態機 | INIT / SAFE / ALARM / UNTRUSTED 所有轉換與按鈕忽略規則符合 3.6 節 | `pl_test.sh fsm`，Windows 經 Samba 改檔 | ✅ 9/9（4.5） |
| A4 | 介面 | Linux driver | `write` / `ioctl` / `read`、`cat` 都能使用；中斷計數正確 | `cat file > /dev/crc32pl; cat /dev/crc32pl`；`/proc/interrupts` | ✅（4.3） |
| A5 | 介面 | 系統整合 | Windows 經 Samba 讀寫 USB 隨身碟 | `net use \\IP\usb_share` | ✅（4.3、9.1） |
| P1 | 效能 | 硬體吞吐量 | 達到理論 4 B/clock（50 MHz = 200 MB/s） | CYCLE_CNT；50 MB 純硬體時間 | ✅ 262.144 ms = 理論值（5.1） |
| P2 | 效能 | 運算加速 | 大檔案（≥ 1 MB）PL 運算比 PS 快 ≥ 2 倍 | PS CalcTime ÷ PL HwTime | ✅ 3.2 倍（5.1-2） |
| P3 | 效能 | CPU 釋放 | 大檔案 PL 版 CPU 佔用率低於 PS 版 | `CLOCK_PROCESS_CPUTIME_ID` | ✅ 50 MB 冷讀取 40% → 17%（5.1-2、5.6） |
| C1 | 限制 | 面積 | 整個設計 < 10% LUT、不用 DSP | `report_utilization` | ✅ 3.83% LUT、CRC IP 0.48%（5.2） |
| C2 | 限制 | 時序 | 50 MHz 下 WNS ≥ 0、無失敗路徑 | `report_timing_summary` | ✅ WNS +11.081 ns（5.3-2） |
| C3 | 限制 | 功耗 | 加入 PL 後總功耗增加 < 5% | `report_power` | ✅ +0.4%（5.3） |

**未達成 / 已知限制**：1 KB 以下的小檔案 PL 比 PS 慢（固定開銷約 0.4 ms，估計約 40 KB 以上 PL 才划算，5.1-2）；冷讀取時瓶頸在 USB 2.0（約 25 MB/s），總時間只快 1.25 倍。

---

## 2. Analysis（Breakdown）

### 2.1 由需求往下拆
| 層級 | 內容 |
|---|---|
| 需求 | 監控 Samba 分享的檔案是否被竄改，用按鈕操作、LED 顯示狀態，並用 PL 硬體加速 CRC32 |
| 功能 | ① 讀取檔案 ② 計算 CRC32 ③ 與基準值比對 ④ 狀態機（INIT / SAFE / ALARM / UNTRUSTED）⑤ 按鈕輸入 ⑥ LED 輸出 ⑦ 效能量測 |
| 軟硬體分工 | 運算量大、規則固定的 ② 放 PL；需要檔案系統、流程判斷的 ①③④⑦ 放 PS（user space）；硬體存取 ⑤⑥ 與 DMA 控制放 PS（kernel driver） |
| 模組 | 見 2.2 的樹狀圖，每個模組的 input / output 見 2.4 |

### 2.2 設計 Breakdown（PS / PL）

依課堂格式，系統拆成 **PS（軟體）** 與 **PL（硬體 IP）** 兩大塊，每一個葉節點都是一個「元件」，在 2.3 節列出它的 inputs / outputs / parameters / method / use case。

```
CRC32 網路檔案完整性驗證系統
├── PS（軟體）
│   ├── ① app：流程
│   │   ├── ①-a FSM 互動 ………………………… crc32-guard-fsm-pl（按鈕 → 狀態機 → LED）
│   │   └── ①-b CRC32 對照組 ……………………… PS 查表法 sw_crc32()、crc32bench、pl_test.sh
│   ├── ② Samba ……………………………………………… smbd / nmbd，分享 /mnt/usb
│   │   ├── ②-a eth driver ……………………… Linux macb（Cadence GEM）→ eth0
│   │   └── ②-b file sys ………………………… vfat 掛載 /mnt/usb、page cache
│   ├── ③ USB host driver ………………………… ChipIdea USB host + usb-storage → /dev/sda1
│   ├── ④ CRC32 driver（Linux）………………… crc32pl.ko → /dev/crc32pl
│   └── ⑤ LED + SW GPIO driver ………………… crc32-gpio-ctrl.ko → /dev/crc32_gpio
└── PL（硬體 IP）
    ├── ⑥ CRC32（soft IP）……………………… crc32_axis_0（自製）+ axi_dma_0 + axi_smc
    ├── ⑦ USB host（Zynq hard IP）……………… PS7 USB0 控制器（MIO 28..39，ULPI PHY）
    ├── ⑧ Ethernet（Zynq hard IP）…………… PS7 GEM0（MIO 16..27 RGMII，MDIO 52..53）
    └── ⑨ LED + SW GPIO（AXI）………………… axi_gpio_0（3 顆按鈕）、axi_gpio_1（LED）
```

> ⑦、⑧ 是 Zynq 晶片內建的硬體控制器（實體位於 PS 側，在 Vivado 的 MIO 設定中開啟），依課堂分類與其他硬體 IP 放在同一層；⑥、⑨ 位於 FPGA 可程式邏輯。

```mermaid
flowchart LR
  subgraph PS[PS 軟體]
    direction TB
    A1["① app：流程<br/>①-a FSM 互動<br/>①-b CRC32 對照組"]
    S["② Samba<br/>②-a eth driver<br/>②-b file sys"]
    U["③ USB host driver"]
    C["④ CRC32 driver"]
    G["⑤ LED + SW GPIO driver"]
  end
  subgraph HW[PL / 硬體 IP]
    direction TB
    CI["⑥ CRC32 soft IP<br/>+ AXI DMA"]
    UH["⑦ USB host<br/>Zynq hard IP"]
    EH["⑧ Ethernet<br/>Zynq hard IP"]
    GI["⑨ LED + SW GPIO<br/>AXI GPIO"]
  end
  A1 --> C --> CI
  A1 --> G --> GI
  A1 -- 讀檔 --> S
  S --> EH
  S --> U --> UH
  PC[電腦 A / B] <-- SMB --> EH
  USB[(USB 隨身碟)] --- UH
```

| 對應關係（軟體元件 → 它驅動的硬體） | 中間的介面 |
|---|---|
| ④ CRC32 driver → ⑥ CRC32 soft IP | AXI4-Lite 暫存器（0x43C0_0000、DMA 0x4040_0000）、IRQ_F2P[1] |
| ⑤ LED + SW GPIO driver → ⑨ AXI GPIO | AXI4-Lite 暫存器（0x4120_0000、0x4121_0000）、IRQ_F2P[0] |
| ②-a eth driver → ⑧ Ethernet | GEM 暫存器 0xE000_B000、GIC 54 |
| ③ USB host driver → ⑦ USB host | USB0 暫存器 0xE000_2000、GIC 53 |
| ① app → ④、⑤ | `/dev/crc32pl`、`/dev/crc32_gpio`（read / write / ioctl） |
| ① app → ②-b file sys | `open` / `read` / `flock` 檔案 `/mnt/usb/...` |

### 2.3 元件規格（inputs / outputs / parameters / method / use case）

#### ①-a app：FSM 互動 — `crc32-guard-fsm-pl`
| 項目 | 內容 |
|---|---|
| 種類 | user-space 程式（C），`sw/linux/app/crc32-guard-fsm-pl.c` |
| inputs | 按鈕事件：`read(/dev/crc32_gpio)` 回傳 `"btn=N count=M\n"`（N = 1/2/3）；受監控檔案 `/mnt/usb/test.txt`；基準值檔 `/var/lib/crc32_guard/baseline.crc32` |
| outputs | LED 模式：`write(/dev/crc32_gpio, "0"/"1"/"2")`（熄滅 / 恆亮 / 閃爍）；終端機 log：`[EVENT]`、`[CRC32-PL]`、`[CRC32-PS]`、`[FSM]`；更新後的基準值檔 |
| parameters | `argv[1]` gpio 裝置（預設 `/dev/crc32_gpio`）；`argv[2]` 檔案（預設 `/mnt/usb/test.txt`）；`argv[3]` 計算引擎 `pl`（預設）/ `sw` / `both`；`--once <file> [engine]` 量測模式；`PL_CLK_MHZ = 50` |
| method | ① 以 "123456789" 自我測試 PL（須為 0xCBF43926，否則改用 `sw`）② 讀回基準值 → 有則 SAFE、無則 INIT ③ 阻塞等待按鈕 ④ 按鈕 1：計算 CRC → INIT 時存為基準 → 否則比對：相同 SAFE、不同 ALARM ⑤ 按鈕 2（僅 ALARM）：→ UNTRUSTED，保留舊基準 ⑥ 按鈕 3（僅 ALARM）：目前 CRC 存為新基準 → SAFE ⑦ 寫 LED 模式，回到 ③ |
| use case | `crc32-guard-fsm-pl /dev/crc32_gpio /mnt/usb/test.txt both` → PC B 經 Samba 改檔 → 按鈕 1 → `SAFE -> ALARM (Mismatch!)`，LED 閃爍 |

API：

| 操作 | inputs | outputs |
|---|---|---|
| `crc32-guard-fsm-pl [gpio_dev] [file] [pl\|sw\|both]` | gpio 裝置、監控檔案、計算引擎（預設 `pl`） | 常駐執行；按鈕事件觸發驗證、印出 `[EVENT]` / `[CRC32-PL]` / `[FSM]` |
| `crc32-guard-fsm-pl --once <file> [pl\|sw\|both]` | 檔案、計算引擎 | 算一次就結束：`[CRC32-PL] ... CalcTime HwTime DMA TotalTime CPU CRC`（量測用） |
| 按鈕 1 | 檔案內容 | INIT → SAFE（建立基準）；SAFE / UNTRUSTED / ALARM → 相同則 SAFE、不同則 ALARM |
| 按鈕 2 | —（僅 ALARM 有效） | ALARM → UNTRUSTED，保留舊基準，LED 熄滅 |
| 按鈕 3 | —（僅 ALARM 有效） | ALARM → SAFE，上次算出的 CRC 成為新基準 |
| 基準值檔 | `/var/lib/crc32_guard/baseline.crc32` | 開機讀回 → 有則 SAFE、無則 INIT |

#### ①-b app：CRC32 對照組 — `sw_crc32()`、`crc32bench`、`pl_test.sh`
| 項目 | 內容 |
|---|---|
| 種類 | C 函式（`pl_crc32.h`）、量測程式（`crc32bench.c`）、測試腳本（`pl_test.sh`） |
| inputs | 資料緩衝區或檔案路徑；`crc32bench` 的檔案清單；`pl_test.sh` 的子指令 |
| outputs | CRC32 值；比較表（SW / PL 時間、MB/s、CPU %、加速倍數、是否一致）；`/mnt/usb/pl_logs/*.log`、`*_report.md` |
| parameters | 多項式 0xEDB88320（reflected）、初值 / XorOut 0xFFFFFFFF、256-entry 表；`crc32bench -n`（次數，預設 10）、`-f`（PL 時脈，填 50）；`pl_test.sh bench N`（每組次數，預設 5） |
| method | 查表法：`crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8)`，結束後 XOR 0xFFFFFFFF；量測：資料先讀入記憶體 → 用 `CLOCK_MONOTONIC` 量經過時間、`CLOCK_PROCESS_CPUTIME_ID` 量 CPU 時間 → 重複取平均 → 與 PL 結果比對 |
| use case | `crc32bench -t` → `SW / PL crc32("123456789") = 0xCBF43926 OK`；`crc32bench -f 50 /tmp/test_50MB.bin` → PS 790 ms、PL 266 ms、2.98x |

API：

| 函式 | inputs | outputs |
|---|---|---|
| `uint32_t sw_crc32(const void *buf, size_t len)` | 資料、長度 | CRC32 |
| `uint32_t sw_crc32_update(uint32_t crc, const void *buf, size_t len)` | 目前狀態、資料、長度 | 新狀態（分段計算用，最後 XOR 0xFFFFFFFF） |
| `int pl_crc32_buf(const void *buf, size_t len, uint32_t *crc)` | 資料、長度 | `*crc`；回傳 0 成功、-1 失敗 |
| `int pl_crc32_file(const char *path, uint32_t *crc)` | 檔案路徑 | `*crc`；回傳 0 成功、-1 失敗 |

#### ② Samba — `smbd` / `nmbd`
| 項目 | 內容 |
|---|---|
| 種類 | user-space 服務（samba 4.6.7，PetaLinux rootfs 套件） |
| inputs | 電腦 A / B 的 SMB 連線（TCP 445 / 139，經 eth0）；設定檔 `/etc/samba/smb.conf`；帳號資料（`smbpasswd`） |
| outputs | 對 `/mnt/usb` 的檔案讀寫（經 file sys） |
| parameters | `[usb_share]`：`path = /mnt/usb`、`writable = yes`、`valid users = sambauser`、`create mask = 0666`、`directory mask = 0777`；`[global]`：`security = user`、`map to guest = Never`、`server min protocol = SMB2`、`netbios name = CRC32PL`（改成 Never 的原因見第 9 節） |
| method | ① 建立 `sambauser` 並 `smbpasswd -a` 設密碼 ② 寫 `smb.conf`、`testparm -s` 檢查 ③ `/etc/init.d/samba start` ④ 電腦連線 `\\<Zynq_IP>\usb_share` 讀寫檔案 |
| use case | `pl_test.sh setup` → 電腦 A 存入 `test.txt`、電腦 B 修改 → 板端 `cat /mnt/usb/test.txt` 看到修改內容 |

API：

| 操作 | inputs | outputs |
|---|---|---|
| `/etc/init.d/samba start` / `smbd -D -s /etc/samba/smb.conf` | `smb.conf` | smbd 開始監聽 TCP 445 |
| `smbpasswd -s -a sambauser`、`smbpasswd -e sambauser` | 帳號、密碼（`1234`） | 建立 / 啟用 Samba 帳號 |
| `testparm -s` | `smb.conf` | 語法檢查結果 |
| Windows `net use \\<IP>\usb_share /user:sambauser 1234` | IP、帳號、密碼 | 「命令已經成功完成」或錯誤 86 / 1326 |
| 檔案總管 `\\<IP>\usb_share` | — | 瀏覽、新增、修改 `/mnt/usb` 裡的檔案 |

#### ②-a eth driver — Linux `macb`（Cadence GEM）
| 項目 | 內容 |
|---|---|
| 種類 | Linux 內建 driver（built-in），device tree `&gem0 { status = "okay"; phy-mode = "rgmii-id"; }` |
| inputs | ⑧ GEM0 收到的封包（DMA 到記憶體 + 中斷 GIC 54）；TCP/IP stack 要送出的封包 |
| outputs | 網路介面 `eth0`（給 Samba、SSH、udhcpc 使用） |
| parameters | 暫存器 0xE000_B000；phy-mode `rgmii-id`；MAC 位址（PetaLinux 預設 `00:0a:35:00:1e:53`，多塊板子會重複 → 改為 `02:12:34:56:78:9a`，見 9.1）；IP 由 `udhcpc -i eth0` 取得 |
| method | probe → 透過 MDIO 找到 PHY → 建立 eth0 → 收送封包以 DMA descriptor + 中斷完成 |
| use case | `udhcpc -i eth0` → `ifconfig eth0` 出現 `inet addr` 與 `RUNNING` → 電腦連 `\\IP\usb_share` |

API：

| 操作 | inputs | outputs |
|---|---|---|
| `ifconfig eth0 hw ether 02:12:34:56:78:9a` | MAC 位址 | 改用不重複的 MAC（見 9.1） |
| `udhcpc -i eth0` | — | `Lease of 192.168.50.x obtained` |
| `ifconfig eth0 192.168.10.2 netmask 255.255.255.0 up` | 靜態 IP | 與電腦直連時使用 |
| `ifconfig eth0`、`cat /sys/class/net/eth0/carrier` | — | IP、MAC、`RUNNING`、連線狀態（1 = 接通） |
| socket API（`socket` / `bind` / `send` / `recv`） | 封包資料 | 經 ⑧ GEM0 收送 |

#### ②-b file sys — vfat、`/mnt/usb`、page cache
| 項目 | 內容 |
|---|---|
| 種類 | Linux VFS + vfat 檔案系統（built-in） |
| inputs | 區塊裝置 `/dev/sda1`（③ 提供）；app 與 Samba 的 `open` / `read` / `write` |
| outputs | 檔案內容（第一次從 USB 讀，之後由 page cache 提供） |
| parameters | `mount -t vfat -o uid=<sambauser>,gid=65534,umask=0000 /dev/sda1 /mnt/usb`；`/proc/sys/vm/drop_caches`（量測冷讀取時清除快取） |
| method | 掛載 → 檔案讀寫經 page cache → `sync` 寫回 USB；app 讀檔時加 `flock(LOCK_SH)` 避免與 Samba 寫入衝突 |
| use case | 冷讀取：`sync; echo 3 > /proc/sys/vm/drop_caches` 後讀檔（從 USB 讀）；暖快取：再讀一次（從記憶體讀） |

API：

| 操作 | inputs | outputs |
|---|---|---|
| `mount -t vfat -o uid=...,umask=0000 /dev/sda1 /mnt/usb` | 區塊裝置 | 掛載點 `/mnt/usb` |
| `open(path, O_RDONLY)` / `read(fd, buf, n)` / `close(fd)` | 路徑、緩衝區 | 檔案內容 |
| `flock(fd, LOCK_SH)` / `flock(fd, LOCK_UN)` | fd | 讀檔期間避免與 Samba 寫入衝突 |
| `sync; echo 3 > /proc/sys/vm/drop_caches` | — | 清除 page cache（冷讀取量測） |

#### ③ USB host driver — ChipIdea USB host + usb-storage
| 項目 | 內容 |
|---|---|
| 種類 | Linux 內建 driver（built-in）：Zynq USB（ChipIdea `ci_hdrc`）+ EHCI + `usb-storage` + SCSI disk |
| inputs | ⑦ USB0 控制器的中斷（GIC 53）與資料；插入的 USB 隨身碟 |
| outputs | 區塊裝置 `/dev/sda`、`/dev/sda1`；開機自動掛載點 `/run/media/sda1` |
| parameters | 暫存器 0xE000_2000；device tree `usb-host.dtsi`：`&usb0 { dr_mode = "host"; usb-phy = <&usb_phy0>; }` + `ulpi-phy`（view-port 0x170、drv-vbus）；USB 2.0 |
| method | 偵測裝置 → 列舉（enumerate）→ usb-storage 當成 SCSI 磁碟 → 產生 `/dev/sda1` |
| use case | 插入隨身碟 → `dmesg \| tail` 出現 `sda: sda1` → `pl_test.sh setup` 卸載 `/run/media/sda1` 並重新掛載到 `/mnt/usb` |

API：

| 操作 | inputs | outputs |
|---|---|---|
| 插入隨身碟 | — | `dmesg`：`usb 1-1.x: new high-speed USB device`、`sda: sda1` |
| `ls /dev/sd*`、`blkid /dev/sda1` | — | 區塊裝置、檔案系統類型（`TYPE="vfat"`） |
| 區塊讀寫（`submit_bio`，由 ②-b 呼叫） | 區段位址、資料 | 經 ⑦ USB0 讀寫隨身碟 |
| 重新 probe：`echo e0002000.usb > /sys/bus/platform/drivers/chipidea-usb2/unbind` 再 `bind` | — | PHY 開機逾時（`-110`）時重新初始化 |

#### ④ CRC32 driver（Linux）— `crc32pl.ko`
| 項目 | 內容 |
|---|---|
| 種類 | Linux kernel module（out-of-tree），`sw/linux/driver/crc32_pl.c` |
| inputs | user 資料（`write()`）；`ioctl` 指令；⑥ 的中斷（IRQ_F2P[1] = GIC 62）；device tree：`reg = <0x43c00000 0x10000>`、`interrupts = <0 30 4>`、`ego,dma = <&axi_dma_0>` |
| outputs | `/dev/crc32pl`；`struct crc32pl_result { crc, bytes, beats, hw_cycles, transfers, chunk_size, total_bytes }`；`read()` 文字結果 `crc32=0x... bytes=...` |
| parameters | module 參數 `chunk_kb`（預設 1024 → 2 × 1 MB DMA buffer）；逾時 2000 ms；DMA mask 32-bit |
| method | probe：檢查 ID = 0x43524333 → reset DMA → 註冊中斷 → 配置 DMA buffer；write：切成 1 MB → `copy_from_user` 到 buffer[cur] → 等上一段中斷 → 寫 DMA `SA`、`LENGTH` 開始傳輸 → 換 buffer；ISR：讀 STATUS → W1C 清中斷 → `complete()`；GET：等最後一段 → 讀 `CRC_RESULT` 等暫存器 |
| use case | `cat /mnt/usb/test_1MB.txt > /dev/crc32pl; cat /dev/crc32pl` → `crc32=0xE6568D53 bytes=1048576 transfers=256 hw_cycles=262146`（實測） |

API：

| 操作 | inputs | outputs |
|---|---|---|
| `open("/dev/crc32pl", O_RDWR)` | （`O_TRUNC` 時自動 CLEAR） | fd；同時只允許一個使用者（否則 `EBUSY`） |
| `write(fd, buf, len)` | 任意長度、可多次 | 已送出 bytes 數；CRC 跨多次 write 累積 |
| `ioctl(fd, CRC32PL_IOC_CLEAR)` | — | CRC 回到初值、計數歸零 |
| `ioctl(fd, CRC32PL_IOC_GET, &res)` | — | 等最後一段完成，填入 `res`；錯誤回傳 `-EIO` |
| `read(fd, buf, n)` | — | 文字結果 |

#### ⑤ LED + SW GPIO driver — `crc32-gpio-ctrl.ko`（PS 組員）
| 項目 | 內容 |
|---|---|
| 種類 | Linux kernel module，`sw/linux/ps_shared/crc32-gpio-ctrl.c`（PS / PL 版共用，未修改） |
| inputs | ⑨ axi_gpio_0 的中斷（IRQ_F2P[0] = GIC 61）與按鈕值；app 寫入的 LED 模式 |
| outputs | `/dev/crc32_gpio`：`read()` 回傳 `"btn=N count=M\n"`；axi_gpio_1 DATA（LED 0 / 1） |
| parameters | device tree compatible `crc32,btns-gpio`、`crc32,status-led`；3 顆按鈕（mask 0x07）、`BTN_ACTIVE_LOW = 0`；閃爍週期 HZ/4（約 2 Hz）；AXI GPIO 暫存器 DATA 0x000、TRI 0x004、GIER 0x11C、IPISR 0x120、IPIER 0x128 |
| method | init：以 compatible 找到兩個 GPIO → 設定方向（按鈕輸入、LED 輸出）→ 清除並開啟中斷；ISR：讀 IPISR → 讀按鈕 → W1C → 記錄按鈕編號與次數 → 喚醒 `read()`；write：`"0"` 熄滅、`"1"` 恆亮、`"2"` 啟動 kernel timer 閃爍 |
| use case | `insmod crc32-gpio-ctrl.ko` → `cat /dev/crc32_gpio`，按下按鈕 1 → 印出 `btn=1 count=1` |

API：

| 操作 | inputs | outputs |
|---|---|---|
| `open("/dev/crc32_gpio", O_RDWR)` | — | fd |
| `read(fd, buf, n)` | —（阻塞到有按鈕；`O_NONBLOCK` 時回傳 `EAGAIN`） | `"btn=N count=M\n"`（N = 1~3） |
| `write(fd, "0", 1)` | 模式 0 | LED 熄滅（INIT / UNTRUSTED） |
| `write(fd, "1", 1)` | 模式 1 | LED 恆亮（SAFE） |
| `write(fd, "2", 1)` | 模式 2 | LED 閃爍約 2 Hz（ALARM） |

#### ⑥ CRC32（soft IP）— `crc32_axis_0`（+ `axi_dma_0`、`axi_smc`）
| 項目 | 內容 |
|---|---|
| 種類 | 自製 RTL（Verilog），包成 Vivado IP `ego:user:crc32_axis:1.0`；搭配 Xilinx AXI DMA（MM2S）與 AXI SmartConnect |
| inputs | `s_axis_tdata[31:0]`、`s_axis_tkeep[3:0]`、`s_axis_tlast`、`s_axis_tvalid`（來自 axi_dma_0）；`s_axi_*`（AXI4-Lite 暫存器寫入）；`aclk`（FCLK_CLK0 = 50 MHz）、`aresetn` |
| outputs | `s_axis_tready`（恆為 1）；`s_axi_rdata`（暫存器讀出）；`irq`（level high → xlconcat_0/In1） |
| parameters | `C_S_AXI_ADDR_WIDTH = 5`；基底位址 0x43C0_0000；CRC 參數同 ①-b；DMA：simple mode、MM2S only、32-bit、burst 16、長度暫存器 23 bit（單次 ≤ 8 MB）、基底 0x4040_0000 |
| method | 每個 TVALID 的 clock：`crc_state ← crc32_core(crc_state, TDATA, TKEEP)`（依 TKEEP 處理 byte0→byte3，每 byte 8 次右移 / XOR 0xEDB88320）；BYTE / BEAT / CYCLE 計數；TLAST → DONE = 1 → `irq = IRQ_EN & DONE`；CLEAR → state = 0xFFFFFFFF；`CRC_RESULT = ~crc_state` |
| use case | 3 拍送入 "123456789"（TKEEP 1111、1111、0001 + TLAST）→ 第 3 拍後 `CRC_RESULT = 0xCBF43926`、irq = 1 |

暫存器（API）：

| Offset | 名稱 | 存取 | 內容 |
|---|---|---|---|
| 0x00 | CTRL | R/W | [0] CLEAR（寫 1 自動清除）、[1] IRQ_EN |
| 0x04 | STATUS | R / W1C | [0] BUSY、[1] DONE |
| 0x08 | CRC_RESULT | R | 自 CLEAR 以來所有資料的 CRC32 |
| 0x0C | BYTE_CNT | R | 收到的 bytes 數 |
| 0x10 | BEAT_CNT | R | 收到的 beats 數 |
| 0x14 | CYCLE_CNT | R | 傳輸期間的 clock 數 |
| 0x18 | ID | R | 0x43524333（"CRC3"） |
| DMA 0x00 / 0x04 / 0x18 / 0x28 | MM2S_DMACR / DMASR / SA / LENGTH | R/W | 啟動（RS）、重設、狀態、來源位址、長度（寫入即開始） |

#### ⑦ USB host（Zynq hard IP）— PS7 USB0
| 項目 | 內容 |
|---|---|
| 種類 | Zynq 內建 USB 2.0 控制器（Vivado ZYNQ7 Processing System 設定開啟） |
| inputs | USB 隨身碟的資料（經外部 ULPI PHY）；③ driver 寫入的暫存器與 DMA descriptor |
| outputs | 中斷 GIC 53；資料 DMA 到 DDR |
| parameters | `PCW_USB0_PERIPHERAL_ENABLE = 1`；MIO 28..39（ULPI）；Host 模式；暫存器 0xE000_2000 |
| method | 由 ③ 設定成 host 模式 → 偵測 / 列舉裝置 → 依 USB 協定以 DMA 傳輸區塊資料 |
| use case | 插入隨身碟 → 板子出現 `/dev/sda1` |

暫存器 / 訊號（API）：

| 介面 | inputs | outputs |
|---|---|---|
| EHCI 暫存器 0xE000_2000 | ③ 寫入的命令、descriptor 位址 | 狀態、port 狀態 |
| ULPI（MIO 28..39）→ USB3320 PHY | 隨身碟 USB 訊號 | 開機訊息 `Found SMSC USB3320 ULPI transceiver` |
| 中斷 GIC 53 | 傳輸完成 / 裝置插拔 | 通知 ③ |

#### ⑧ Ethernet（Zynq hard IP）— PS7 GEM0
| 項目 | 內容 |
|---|---|
| 種類 | Zynq 內建 Gigabit Ethernet MAC（Cadence GEM） |
| inputs | 網路線上的封包（經外部 RGMII PHY）；②-a driver 設定的暫存器與 DMA descriptor |
| outputs | 中斷 GIC 54；封包 DMA 到 DDR |
| parameters | `PCW_ENET0_PERIPHERAL_ENABLE = 1`；MIO 16..27（RGMII）、MDIO MIO 52..53；暫存器 0xE000_B000 |
| method | 收：PHY → GEM → DMA 寫入記憶體 → 中斷；送：driver 寫 descriptor → GEM 以 DMA 讀出 → PHY |
| use case | 板子取得 IP 後，電腦以 SMB 連線讀寫 `\\IP\usb_share` |

暫存器 / 訊號（API）：

| 介面 | inputs | outputs |
|---|---|---|
| GEM 暫存器 0xE000_B000 | ②-a 寫入的 MAC 位址、descriptor 位址、啟動收送 | 收送狀態 |
| RGMII（MIO 16..27）、MDIO（MIO 52..53）→ 88E1510 PHY | 網路線訊號 | `macb ... eth0: link up (1000/Full)` |
| 中斷 GIC 54 | 收到 / 送完封包 | 通知 ②-a |

#### ⑨ LED + SW GPIO（AXI）— `axi_gpio_0`、`axi_gpio_1`（PS 組員）
| 項目 | 內容 |
|---|---|
| 種類 | Xilinx AXI GPIO IP × 2（位於 PL） |
| inputs | axi_gpio_0：3 顆按鈕 `btns_3bits_tri_i[2:0]`（N15、P16、R18）；兩者的 AXI4-Lite 暫存器寫入 |
| outputs | axi_gpio_0：`ip2intc_irpt` → xlconcat_0/In0 → IRQ_F2P[0]（GIC 61）；axi_gpio_1：LED `status_led_tri_o[0]`（T22） |
| parameters | axi_gpio_0：`C_GPIO_WIDTH = 3`、`C_ALL_INPUTS = 1`、`C_INTERRUPT_PRESENT = 1`、0x4120_0000；axi_gpio_1：`C_GPIO_WIDTH = 1`、`C_ALL_OUTPUTS = 1`、0x4121_0000；LVCMOS33 |
| method | 按鈕電位改變 → IPISR 置位 → 中斷；寫 DATA 暫存器 → LED 腳位輸出 |
| use case | 按下按鈕 1 → GIC 61 中斷 → ⑤ 回報 `btn=1`；⑤ 寫 DATA = 1 → LED 亮 |

暫存器（API）：

| Offset | 名稱 | axi_gpio_0（按鈕，0x4120_0000） | axi_gpio_1（LED，0x4121_0000） |
|---|---|---|---|
| 0x000 | GPIO_DATA | R：bit[2:0] = 按鈕 3 / 2 / 1 | W：bit0 = LED |
| 0x004 | GPIO_TRI | 1 = 輸入 | 0 = 輸出 |
| 0x11C | GIER | bit31 = 1 開啟全域中斷 | — |
| 0x120 | IP_ISR | R / W1C：bit0 = channel 1 有變化 | — |
| 0x128 | IP_IER | bit0 = 1 開啟 channel 1 中斷 | — |

### 2.4 分層架構圖
由外往內分成 4 層，每層一張圖，下一層只展開上一層的一個方塊。

#### Level 0：系統與外部
```mermaid
flowchart LR
  PCA[電腦 A] -- Samba 修改檔案 --> BOARD
  PCB[電腦 B] -- Samba 修改檔案 --> BOARD
  USB[(USB 隨身碟<br/>受監控的檔案)] --- BOARD
  USER((使用者)) -- 按鈕 1 / 2 / 3 --> BOARD
  BOARD[ego-xz7<br/>CRC32 檔案完整性驗證系統] -- LED 恆亮 / 閃爍 / 熄滅 --> USER
  BOARD -- UART log --> PC[PuTTY]
```

#### Level 1：PS / PL 分工
```mermaid
flowchart LR
  subgraph PS[PS：ARM Cortex-A9 + Linux]
    APP[user space<br/>crc32-guard-fsm-pl]
    DRV[kernel<br/>crc32pl.ko、crc32-gpio-ctrl.ko]
    DDR[(DDR)]
  end
  subgraph PL[PL：FPGA]
    ACC[CRC32 加速器<br/>axi_dma_0 + crc32_axis_0]
    IO[按鈕 / LED<br/>axi_gpio_0 / axi_gpio_1]
  end
  APP <--> DRV
  DRV -- AXI4-Lite 暫存器 --> ACC
  DRV -- AXI4-Lite 暫存器 --> IO
  ACC -- HP0 讀資料 --> DDR
  ACC -- 中斷 --> DRV
  IO -- 中斷 --> DRV
```

#### Level 2-a：PL 硬體
```mermaid
flowchart LR
  GP0[M_AXI_GP0] --> PERIPH[ps7_0_axi_periph]
  PERIPH --> DMA[axi_dma_0<br/>MM2S]
  PERIPH --> CRC[crc32_axis_0]
  PERIPH --> G0[axi_gpio_0 按鈕]
  PERIPH --> G1[axi_gpio_1 LED]
  DMA -- M_AXI_MM2S --> SMC[axi_smc] --> HP0[S_AXI_HP0 → DDR]
  DMA -- M_AXIS_MM2S --> CRC
  G0 -- In0 --> CC[xlconcat_0]
  CRC -- In1 --> CC
  CC -- IRQ_F2P 1:0 --> GIC[GIC]
```

#### Level 2-b：CRC32 IP 內部（crc32_axis_top）
```mermaid
flowchart LR
  AXIS[s_axis<br/>tdata 32 / tkeep 4 / tlast] --> CORE[crc32_core<br/>組合邏輯 4 bytes]
  STATE[(crc_state<br/>32-bit 暫存器)] --> CORE
  CORE -- 每拍更新 --> STATE
  AXIS --> CNT[計數器<br/>BYTE / BEAT / CYCLE]
  AXIS -- tlast --> DONE[DONE 旗標]
  DONE --> IRQ[irq = IRQ_EN & DONE]
  REGS[AXI4-Lite 暫存器<br/>CTRL / STATUS / RESULT / ID] -- CLEAR --> STATE
  REGS -- CLEAR / W1C --> DONE
  STATE -- 取反 --> REGS
  CNT --> REGS
```

#### Level 2-c：crc32pl.ko（kernel driver）
```mermaid
flowchart TD
  W["write(fd, buf, len)"] --> SPLIT[切成 1 MB 一段]
  SPLIT --> COPY[copy_from_user → buffer cur]
  COPY --> WAIT[等上一段的中斷]
  WAIT --> START[寫 DMA SA / LENGTH → 開始傳輸]
  START --> SWAP[cur 換到另一塊 buffer]
  SWAP --> MORE{還有資料?}
  MORE -- 是 --> COPY
  MORE -- 否 --> RET[回傳]
  ISR[ISR：讀 STATUS → W1C → complete] -.喚醒.-> WAIT
  GET["ioctl(GET)"] --> WAIT2[等最後一段] --> READ[讀 CRC_RESULT / 計數器]
```

#### Level 2-d：crc32-guard-fsm-pl（user space）
```mermaid
flowchart TD
  BOOT[開機] --> SELF[自我測試 123456789]
  SELF --> LOAD[讀回基準值 → INIT 或 SAFE]
  LOAD --> EV[等待按鈕事件<br/>read /dev/crc32_gpio]
  EV --> B1{按鈕?}
  B1 -- 1 --> CALC[計算 CRC<br/>PL：write + ioctl]
  CALC --> CMP[與基準比對 → 狀態轉換]
  B1 -- 2 / 3 --> ACT[ALARM 時解除警報 / 更新基準]
  CMP --> LED[寫 LED 模式]
  ACT --> LED
  LED --> EV
```

### 2.5 軟硬體分工（PS / PL partition）
| 功能 | 放在哪裡 | 原因 |
|---|---|---|
| CRC32 運算 | **PL**（crc32_axis_0） | 每個 byte 都要做相同的位元運算，硬體可以 4 bytes 平行處理；這是整個系統最耗時的部分 |
| 資料搬移（DDR → IP） | **PL**（axi_dma_0） | 交給 DMA，CPU 不用逐 byte 搬；Xilinx IP 已處理好 AXI burst、4KB 邊界 |
| DMA buffer、啟動 DMA、接中斷 | **PS kernel**（crc32pl.ko） | 需要實體位址連續的記憶體與中斷，只有 kernel 能做 |
| 按鈕中斷、LED 閃爍 | **PS kernel**（crc32-gpio-ctrl.ko） | 中斷與計時器（閃爍）在 kernel 處理 |
| 讀檔、狀態機、基準值 | **PS user space**（crc32-guard-fsm-pl） | 需要檔案系統（USB / Samba）與流程判斷，變動多，用軟體最有彈性 |
| 效能量測 | **PS user space**（crc32bench） | 需要時間、CPU 時間統計 |

### 2.6 模組之間的介面
| 介面 | 協定 / 形式 | 寬度 | 方向 |
|---|---|---|---|
| M_AXI_GP0 → ps7_0_axi_periph → DMA / CRC32 / GPIO | AXI4-Lite | 32-bit | PS → PL（暫存器讀寫） |
| axi_dma_0 → axi_smc → S_AXI_HP0 | AXI4（burst 16） | 32-bit | PL 讀 DDR |
| axi_dma_0 → crc32_axis_0 | AXI4-Stream | 32-bit + TKEEP + TLAST | PL 內部資料流 |
| crc32_axis_0 → IRQ_F2P[1] | level 中斷 | 1-bit | PL → PS（GIC 62） |
| axi_gpio_0 → IRQ_F2P[0] | 中斷 | 1-bit | PL → PS（GIC 61） |
| app ↔ crc32pl.ko | /dev/crc32pl：write / ioctl / read | — | user ↔ kernel |
| app ↔ crc32-gpio-ctrl.ko | /dev/crc32_gpio：read（按鈕事件）、write（LED 0/1/2） | — | user ↔ kernel |

### 2.7 設計取捨
| 選擇 | 原因 |
|---|---|
| AXI DMA + AXI4-Stream（不自己寫 AXI Master） | CRC 是循序讀取的串流運算，不需要隨機存取；DMA 處理 burst 與 4KB 邊界，自製 IP 只需處理串流，容易驗證 |
| 每 clock 4 bytes | 和 32-bit 資料寬度相同，DMA 每拍送 4 bytes，IP 不會成為等待的一方（實測達理論值） |
| CRC 跨傳輸累積、CLEAR 才重設 | 大檔案可切成多段 DMA，最後讀一次結果；不需一次配置 50 MB 連續記憶體 |
| driver 2 × 1 MB ping-pong | 一塊在 DMA 傳輸時，CPU 同時把下一段複製到另一塊（50 MB 端到端只比純硬體多 1.3%） |
| driver 直接操作 DMA 暫存器 | 比透過 Linux dmaengine 簡單、流程可控；device tree 把 axi_dma_0 的 compatible 改掉，避免 kernel 內建 driver 搶走 |
| level 中斷 + W1C | 與 HW4 相同的做法，中斷不會遺失，ISR 寫 1 清除 |
| 開機自我測試 + 自動改用 PS | PL 沒載入或結果錯誤時，系統仍能運作 |

### 2.8 一次驗證週期的細分（按下按鈕 1 → LED 改變）

```mermaid
sequenceDiagram
  participant U as 使用者
  participant G as axi_gpio_0 / crc32-gpio-ctrl
  participant A as crc32-guard-fsm-pl
  participant K as crc32pl.ko
  participant D as axi_dma_0
  participant C as crc32_axis_0
  U->>G: 按下按鈕 1
  G->>A: 中斷 GIC 61 → read() 回傳 "btn=1 count=N"
  A->>A: open + flock 檔案
  A->>K: ioctl(CLEAR)
  K->>C: CTRL = IRQ_EN | CLEAR
  loop 每 1 MB
    A->>K: write(1 MB)
    K->>K: copy_from_user → DMA buffer
    K->>D: SA、LENGTH（開始傳輸）
    D->>C: AXI4-Stream，每 clock 4 bytes，最後一拍 TLAST
    C->>K: 中斷 GIC 62（DONE）
  end
  A->>K: ioctl(GET)
  K->>C: 讀 CRC_RESULT
  K-->>A: crc、hw_cycles
  A->>A: 與基準值比對 → 狀態轉換
  A->>G: write LED 模式（0 / 1 / 2）
  G->>U: LED 恆亮 / 閃爍 / 熄滅
```

| 步驟 | 執行者 | 做什麼 | 時間（實測 / 推算） |
|---|---|---|---|
| ① 按鈕中斷 | axi_gpio_0 → crc32-gpio-ctrl.ko | ISR 讀按鈕、清中斷、喚醒 app | 微秒等級 |
| ② 開檔 | app | `open` + `flock`、配置 1 MB 讀檔 buffer | 小檔案 TotalTime 0.13～0.22 ms（含 ②～⑦，實測） |
| ③ CLEAR | app → driver → IP | CRC 回到 0xFFFFFFFF、計數歸零 | 包含在 CalcTime |
| ④ 讀檔 + write | app → driver | 每 1 MB：`read()` 檔案 → `write()` 給 driver → 複製到 DMA buffer | 50 MB 時 CPU 共約 74 ms（≈ 1.5 ms / MB，由 CPU 28% 推算） |
| ⑤ DMA + CRC | axi_dma_0 → crc32_axis_0 | DDR → AXI4-Stream → 每 clock 4 bytes | 1 MB = 262,144 clocks = **5.243 ms**（@50 MHz，實測與理論相同） |
| ⑥ 中斷 | crc32_axis_0 → crc32pl.ko | 每段結束 DONE → ISR W1C → 喚醒 | 50 MB 共 50 次 |
| ⑦ 取結果 | app → driver | `ioctl(GET)` 讀 CRC_RESULT | 小檔案 CalcTime（③～⑦）約 0.02 ms（實測） |
| ⑧ 比對 / 狀態 | app | 與基準比較，必要時寫基準檔 | 微秒等級 |
| ⑨ LED | app → crc32-gpio-ctrl.ko → axi_gpio_1 | 寫 0 / 1 / 2，ALARM 時 kernel timer 每 0.25 s 切換 | 立即 |

50 MB 時 ④（複製下一段）與 ⑤（傳輸上一段）透過 ping-pong 同時進行，所以總時間 265.5 ms ≈ ⑤ 的 262.1 ms，只多 1.3%。

### 2.9 一個 clock 週期的細分（CRC32 IP 內部）
IP 的 `s_axis_tready` 恆為 1，所以 TVALID = 1 的每個 clock 上升緣都收一拍：

| 同一個 clock 內（組合邏輯） | 上升緣時（暫存器更新） |
|---|---|
| `crc32_core` 依 TKEEP 依序處理 byte0 → byte3，每個 byte：`x = state ^ byte`，做 8 次「右移，LSB=1 就 XOR 0xEDB88320」 | `crc_state ← crc_next`；`BYTE_CNT += TKEEP 的 1 個數`；`BEAT_CNT += 1`；若 TLAST = 1 → `DONE ← 1`（下一個 clock 起 irq = 1） |

以 `"123456789"`（9 bytes，3 拍）為例，逐拍的暫存器值：

| Clock | TDATA | TKEEP | TLAST | 處理的 bytes | crc_state（上升緣後） | CRC_RESULT（= ~state） |
|---|---|---|---|---|---|---|
| CLEAR 後 | — | — | — | — | 0xFFFFFFFF | 0x00000000 |
| 1 | 0x34333231 | 1111 | 0 | "1234" | 0x641C1F5C | 0x9BE3E0A3 |
| 2 | 0x38373635 | 1111 | 0 | "5678" | 0x651F2550 | 0x9AE0DAAF |
| 3 | 0x??????39 | 0001 | 1 | "9" | 0x340BC6D9 | **0xCBF43926** ✅ |
| 4 | — | — | — | — | 不變 | DONE = 1，irq = 1 |

- TDATA[7:0] 是記憶體中的第一個 byte（little-endian），所以 "1234" 讀成 0x34333231。
- 第 3 拍只有 1 byte 有效（TKEEP = 0001），其餘 3 個 byte 不參與計算（testbench 中故意放垃圾資料驗證）。
- 3 個 clock 算完 9 bytes；資料連續時每 clock 4 bytes，50 MHz → 200 MB/s。

---

## 3. Design

### 3.1 Block Design 連接

![Vivado Block Design](docs/img/block_design.png)

*Vivado Block Design（Final_SAMBA_CRC32_PL）：`axi_dma_0` → `crc32_axis_0`，`irq` → `xlconcat_0/In1`，DMA 經 AXI SmartConnect（`axi_smc`）接 `S_AXI_HP0`。*


```mermaid
flowchart LR
  subgraph PS[processing_system7_0]
    GP0[M_AXI_GP0]
    HP0[S_AXI_HP0 32-bit]
    F2P[IRQ_F2P 1:0]
    DDR[(DDR)]
  end
  IC[ps7_0_axi_periph]
  G0[axi_gpio_0<br/>3 buttons]
  G1[axi_gpio_1<br/>status LED]
  DMA[axi_dma_0<br/>MM2S only]
  CRC[crc32_axis_0]
  CC[xlconcat_0]
  GP0 --> IC
  IC --> G0
  IC --> G1
  IC -- S_AXI_LITE --> DMA
  IC -- s_axi --> CRC
  DMA -- M_AXI_MM2S --> HP0
  HP0 --- DDR
  DMA -- M_AXIS_MM2S --> CRC
  G0 -- ip2intc_irpt --> CC
  CRC -- irq --> CC
  CC -- In0, In1 --> F2P
```

| 元件 | 位址（以 Address Editor 為準） | 中斷 |
|---|---|---|
| axi_gpio_0（按鈕） | 0x4120_0000 | xlconcat_0/In0 → IRQ_F2P[0]（GIC 61，`<0 29 4>`） |
| axi_gpio_1（LED） | 0x4121_0000 | — |
| axi_dma_0 S_AXI_LITE | 自動分配（通常 0x4040_0000） | 不使用 |
| crc32_axis_0 s_axi | 自動分配（通常 0x43C0_0000） | xlconcat_0/In1 → IRQ_F2P[1]（GIC 62，`<0 30 4>`） |

### 3.2 CRC32 IP 架構與時序

```mermaid
flowchart LR
  AXIS[s_axis<br/>tdata/tkeep/tlast] --> CORE[crc32_core<br/>4 bytes 組合邏輯]
  STATE[(crc_state<br/>32-bit)] --> CORE
  CORE -->|每個 beat 更新| STATE
  STATE -->|~state| RES[CRC_RESULT]
  AXIS -->|tlast| DONE[DONE → irq]
  AXIL[s_axi 暫存器] -->|CLEAR| STATE
```

每個時脈只要 `TVALID=1` 就收一個 beat：`state ← crc_core(state, TDATA, TKEEP)`。`crc_core` 依序處理 byte0（TDATA[7:0]，記憶體中的第一個 byte）到 byte3，每個 byte 做 8 次「右移、LSB=1 時 XOR 0xEDB88320」，綜合後是一個 XOR 網路，沒有額外延遲。

### 3.3 IP 狀態（BUSY / DONE）

```mermaid
stateDiagram-v2
  [*] --> IDLE: reset / CLEAR
  IDLE --> IN_PKT: beat, TLAST=0
  IDLE --> DONE: beat, TLAST=1
  IN_PKT --> IN_PKT: beat, TLAST=0
  IN_PKT --> DONE: beat, TLAST=1 / irq
  DONE --> IDLE: STATUS 寫 1（W1C）
  DONE --> IN_PKT: 下一次 DMA 的 beat
```
CLEAR 才會把 CRC 重設；DONE → 下一段傳輸時 CRC 繼續累積。

### 3.4 Driver 流程（ping-pong）

```mermaid
sequenceDiagram
  participant App as PS 程式
  participant Drv as crc32pl.ko
  participant DMA as axi_dma_0
  participant CRC as crc32_axis_0
  App->>Drv: ioctl(CLEAR)
  Drv->>CRC: CTRL = IRQ_EN | CLEAR
  App->>Drv: write(data, 50 MB)
  loop 每 1 MB
    Drv->>Drv: copy_from_user → buf[cur]（同時上一段還在 DMA）
    Drv->>Drv: 等上一段的中斷
    Drv->>DMA: SA = buf[cur]，LENGTH = n（開始傳輸）
    DMA->>CRC: AXI4-Stream，最後一拍 TLAST
    CRC-->>Drv: irq（DONE）→ W1C
  end
  App->>Drv: ioctl(GET)
  Drv-->>App: crc、bytes、hw_cycles
```

### 3.5 APIs

#### 3.5.0 Breakdown ↔ API 對應總表
2.2 節的每一個元件，對上層「提供」什麼 API、對下層「呼叫」什麼 API。上一層呼叫的 API，就是下一層提供的 API，所以整張表從 ① 一路接到硬體暫存器。

| 元件（2.2） | 提供給上層的 API | 呼叫下層的 API | 程式 / 位置 |
|---|---|---|---|
| **①-a FSM 互動** | 指令：`crc32-guard-fsm-pl [gpio_dev] [file] [pl\|sw\|both]`、`--once <file> [pl\|sw\|both]` | ⑤ `read(/dev/crc32_gpio)`、`write(/dev/crc32_gpio, "0\|1\|2")`；①-b `pl_crc32` 流程（④ `/dev/crc32pl`）；②-b `open` / `flock` / `read` | `sw/linux/app/crc32-guard-fsm-pl.c` |
| **①-b CRC32 對照組** | `uint32_t sw_crc32(buf, len)`、`sw_crc32_update(crc, buf, len)`、`int pl_crc32_buf(buf, len, &crc)`、`int pl_crc32_file(path, &crc)`；指令 `crc32bench -t / -g / -f / -n`、`pl_test.sh net\|setup\|drivers\|gen\|bench\|report\|fsm\|all` | ④ `open` / `write` / `ioctl(CLEAR / GET)`；②-b 檔案 I/O | `sw/linux/app/pl_crc32.h`、`crc32bench.c`、`pl_test.sh` |
| **② Samba** | 網路檔案分享：SMB2 / SMB3，`\\<IP>\usb_share`（帳號 `sambauser`） | ②-a TCP socket（port 445）；②-b `open` / `read` / `write` 在 `/mnt/usb` | `smbd`，設定 `/etc/samba/smb.conf` |
| **②-a eth driver** | Linux 網路介面 `eth0`（socket API、`ifconfig` / `udhcpc`） | ⑧ GEM 暫存器、DMA descriptor、GIC 54 中斷 | kernel `macb` |
| **②-b file sys** | POSIX 檔案 API：`open` / `read` / `write` / `flock` / `close`；`mount -t vfat` | ③ block device `/dev/sda1`（`submit_bio`） | kernel VFS + vfat、page cache |
| **③ USB host driver** | block device `/dev/sda`、`/dev/sda1` | ⑦ EHCI 暫存器（0xE000_2000）、ULPI PHY、GIC 53 中斷 | kernel `ci_hdrc` + `usb-storage`；device tree `usb-host.dtsi` |
| **④ CRC32 driver** | `/dev/crc32pl`：`open` / `write(buf, len)` / `ioctl(CRC32PL_IOC_CLEAR)` / `ioctl(CRC32PL_IOC_GET, &struct crc32pl_result)` / `read()`（文字）；module 參數 `chunk_kb` | ⑥ `iowrite32` / `ioread32` CRC32 IP 暫存器與 DMA 暫存器；`dma_alloc_coherent`；`request_irq`（GIC 62）；`wait_event` | `sw/linux/driver/crc32_pl.c`、`crc32_pl_ioctl.h` |
| **⑤ LED + SW GPIO driver** | `/dev/crc32_gpio`：`read()` 阻塞到有按鈕，回傳 `"btn=N count=M"`；`write("0" 熄滅 / "1" 恆亮 / "2" 閃爍)` | ⑨ AXI GPIO 暫存器（`GPIO_DATA` 0x00、`GPIO_TRI` 0x04、`GIER` 0x11C、`IP_ISR` 0x120、`IP_IER` 0x128）；GIC 61 中斷；kernel timer（閃爍） | `sw/linux/ps_shared/crc32-gpio-ctrl.c` |
| **⑥ CRC32 soft IP** | AXI4-Lite 暫存器：`CTRL` 0x00、`STATUS` 0x04、`CRC_RESULT` 0x08、`BYTE_CNT` 0x0C、`BEAT_CNT` 0x10、`CYCLE_CNT` 0x14、`ID` 0x18；AXI DMA：`DMACR` 0x00、`DMASR` 0x04、`SA` 0x18、`LENGTH` 0x28；`irq` | 硬體：AXI4-Stream（`tdata` / `tkeep` / `tlast` / `tvalid` / `tready`）、DMA 經 HP0 讀 DDR | `hw/rtl/crc32_axis_top.v`、`crc32_core.v`；0x43C0_0000、0x4040_0000 |
| **⑦ USB host（hard IP）** | EHCI 暫存器組（0xE000_2000）、GIC 53 | ULPI → USB3320 PHY → 隨身碟 | PS7 USB0，MIO 28..39 |
| **⑧ Ethernet（hard IP）** | GEM 暫存器組（0xE000_B000）、GIC 54 | RGMII → 88E1510 PHY → 網路線 | PS7 GEM0，MIO 16..27、MDIO 52..53 |
| **⑨ LED + SW GPIO（AXI）** | AXI GPIO 暫存器（按鈕 0x4120_0000、LED 0x4121_0000）、`ip2intc_irpt` | FPGA 腳位：按鈕 N15 / P16 / R18、LED T22 | `axi_gpio_0`、`axi_gpio_1` |

**按下按鈕 1 時，API 怎麼一層一層往下呼叫：**
```
⑨ 按鈕腳位變化 → IP_ISR → irq (GIC 61)
   └→ ⑤ ISR 記下 btn=1 → wake_up → read(/dev/crc32_gpio) 回傳 "btn=1 count=N"
        └→ ①-a FSM 收到事件 → pl_crc32 流程
             ├→ ②-b open("/mnt/usb/test.txt") / flock / read()  → ③ /dev/sda1 → ⑦ EHCI → 隨身碟
             └→ ④ open("/dev/crc32pl") → ioctl(CLEAR)          → ⑥ CTRL.CLEAR = 1
                  → write(buf, n)                               → copy 到 DMA buf → ⑥ DMA SA / LENGTH
                  → ioctl(GET)  ← wait_event ← irq (GIC 62)     ← ⑥ TLAST → STATUS.DONE
                  ← struct crc32pl_result { crc = CRC_RESULT, hw_cycles = CYCLE_CNT, ... }
        └→ ①-a 比較基準值 → 狀態轉換 → write(/dev/crc32_gpio, "2")
   └→ ⑤ timer 切換 → ⑨ GPIO_DATA（LED 閃爍）
```
（Windows 經 ② Samba → ②-a eth0 → ⑧ GEM 寫入 `/mnt/usb/test.txt` 是另一條獨立的路徑，最後也落在 ②-b → ③ → ⑦。）

各 API 的詳細 inputs / outputs / parameters / method / use case 見 2.3 節與下面各小節。

#### `int pl_crc32_file(const char *path, uint32_t *crc)`（給 PS 狀態機）
| 項目 | 內容 |
|---|---|
| inputs | `path`：檔案路徑（例如 `/mnt/usb/xxx`） |
| outputs | `*crc`：CRC32；回傳 0 成功、-1 失敗（檔案或 `/dev/crc32pl` 開不了） |
| parameters | 每次讀檔 1 MB；driver 模組參數 `chunk_kb`（預設 1024） |
| method | ① 開檔與 `/dev/crc32pl` ② `ioctl(CLEAR)` ③ 每讀 1 MB 就 `write()` 給 driver（driver 用 DMA 送進 IP）④ `ioctl(GET)` 等最後一段完成並讀 CRC_RESULT |
| use case | 見下方 |

```c
#include "pl_crc32.h"
uint32_t crc;
if (pl_crc32_file("/mnt/usb/report.pdf", &crc) == 0 && crc != trusted_crc)
    state = ALARM;                       /* 檔案被改了 */
```

#### `int pl_crc32_buf(const void *buf, size_t len, uint32_t *crc)`
記憶體中的資料直接算：`pl_crc32_buf("123456789", 9, &crc)` → `crc = 0xCBF43926`。

#### `uint32_t sw_crc32(const void *buf, size_t len)`
PS 端軟體查表法（256 entries），作為比較基準。

#### `/dev/crc32pl`（driver）
| 操作 | 說明 |
|---|---|
| `open(O_RDWR)` | 同時只能一個；若帶 `O_TRUNC`（shell 的 `>`）會自動 CLEAR |
| `write(fd, buf, len)` | 任意長度、可呼叫多次；driver 切成 `chunk_kb` 一段用 DMA 傳 |
| `ioctl(CRC32PL_IOC_CLEAR)` | CRC 重設為初值、計數歸零 |
| `ioctl(CRC32PL_IOC_GET, &res)` | 等最後一段完成，回傳 `crc`、`bytes`、`beats`、`hw_cycles`、`transfers`、`total_bytes` |
| `read()` | 文字結果：`crc32=0xCBF43926 bytes=9 transfers=1 hw_cycles=3` |

Shell 用法：
```sh
cat /mnt/usb/file.bin > /dev/crc32pl
cat /dev/crc32pl
```

#### `crc32-guard-fsm-pl [gpio_dev] [file] [pl|sw|both]`（狀態機程式）
| 項目 | 內容 |
|---|---|
| inputs | `gpio_dev`：按鈕 / LED 裝置（預設 `/dev/crc32_gpio`）；`file`：要監控的檔案（預設 `/mnt/usb/test.txt`） |
| outputs | 終端機 log（`[EVENT]`、`[CRC32-PL]`、`[CRC32-PS]`、`[FSM]`）、LED 狀態、基準值檔案 |
| parameters | `pl`（預設，硬體計算）、`sw`（PS 軟體）、`both`（兩者都算並比對，展示用） |
| method | ① 開機以 "123456789" 自我測試 PL，失敗自動改用 `sw` ② 讀回基準值決定 INIT / SAFE ③ 阻塞讀取按鈕事件 ④ 依 3.6 節狀態機處理，按鈕 1 時呼叫 PL 計算 CRC ⑤ 寫入 LED 模式 |
| use case | `crc32-guard-fsm-pl /dev/crc32_gpio /mnt/usb/report.pdf both &` |

### 3.6 系統狀態機（FSM）
`crc32-guard-fsm-pl`（由 PS 組員的 `crc32-guard-fsm` 修改，狀態與按鈕定義相同）：

```mermaid
stateDiagram-v2
  [*] --> INIT: 沒有基準值
  [*] --> SAFE: 讀到已存的基準值
  INIT --> SAFE: 按鈕 1 / 計算 CRC 存為基準值
  SAFE --> SAFE: 按鈕 1 / CRC 與基準相同
  SAFE --> ALARM: 按鈕 1 / CRC 與基準不同
  ALARM --> ALARM: 按鈕 1 / 仍然不同
  ALARM --> SAFE: 按鈕 1 / 檔案已還原
  ALARM --> UNTRUSTED: 按鈕 2 / 解除警報，保留舊基準
  ALARM --> SAFE: 按鈕 3 / 目前 CRC 成為新基準
  UNTRUSTED --> SAFE: 按鈕 1 / CRC 與基準相同
  UNTRUSTED --> ALARM: 按鈕 1 / 仍然不同
```

| 狀態 | 意義 | LED（`/dev/crc32_gpio` 寫入值） |
|---|---|---|
| INIT | 尚未建立基準值 | 熄滅（0） |
| SAFE | 檔案與基準值一致 | 恆亮（1） |
| ALARM | 檔案被修改 | 閃爍（2，約 2 Hz） |
| UNTRUSTED | 警報已解除，但檔案仍不可信 | 熄滅（0） |

| 按鈕 | 名稱 | 作用 |
|---|---|---|
| 1 | Verify | 計算 CRC32（PL 硬體），INIT 時存成基準值，其他狀態與基準比對 |
| 2 | Ack / Mute | 只在 ALARM 有效：解除警報，保留舊基準 |
| 3 | Update / Trust | 只在 ALARM 有效：把目前 CRC 存成新基準 |

基準值存在 `/var/lib/crc32_guard/baseline.crc32`，程式重新啟動時讀回。

### 3.7 AOV 網路（Activity On Vertex）：一次驗證的活動與先後順序
FSM（3.6 節）描述「系統處在哪個狀態、按鈕造成什麼轉換」；AOV 描述「按下按鈕 1 之後，要做哪些**活動**、誰必須先做完、哪些可以**同時**做」。節點 = 活動，箭頭 = 先後關係（前一個做完，後一個才能開始）。以 3 MB 檔案（driver 每段 1 MB，共 3 段）為例：

```mermaid
flowchart LR
  B["A1 按鈕中斷<br/>PL GPIO → GIC"] --> E["A2 FSM 收到事件<br/>app"]
  E --> O["A3 開檔、開 /dev/crc32pl<br/>PS"]
  O --> CL["A4 CLEAR<br/>ioctl → IP"]
  O --> R1["R1 讀第 1 段<br/>USB → 記憶體"]
  R1 --> C1["C1 複製到 DMA buf A<br/>PS"]
  CL --> D1
  C1 --> D1["D1 DMA + CRC 第 1 段<br/>PL"]
  C1 --> R2["R2 讀第 2 段"]
  R2 --> C2["C2 複製到 DMA buf B"]
  C2 --> D2["D2 DMA + CRC 第 2 段"]
  D1 --> D2
  C2 --> R3["R3 讀第 3 段"]
  D1 --> C3
  R3 --> C3["C3 複製到 DMA buf A<br/>（等 D1 用完 A）"]
  C3 --> D3["D3 DMA + CRC 第 3 段"]
  D2 --> D3
  D3 --> G["A5 GET：等中斷、讀 CRC_RESULT"]
  G --> CMP["A6 與基準值比較<br/>app"]
  CMP --> T["A7 狀態轉換<br/>FSM"]
  T --> L["A8 寫 LED 模式<br/>PL GPIO"]
```

| 活動 | 誰做 | 前置活動 | 1 MB 一段的時間（實測推算） |
|---|---|---|---|
| A1~A4 | PL GPIO、app、driver | — | 合計約 0.1~0.4 ms（固定開銷） |
| R*i* 讀第 *i* 段 | PS（USB / 檔案系統） | C*i−1*（同一個使用者 buffer） | 冷讀取 ≈ 40 ms（USB 約 25 MB/s）；暖快取 ≈ 2.9 ms（由 50 MB 的 PS TotalTime − CalcTime 推算） |
| C*i* 複製到 DMA buffer | PS（driver `copy_from_user`） | R*i*，且 D*i−2* 已把同一塊 buffer 用完（ping-pong 只有 A、B 兩塊） | ≈ 1.6 ms（1 MB 檔案的「PL 送資料」6.84 ms − DMA 5.24 ms） |
| D*i* DMA + CRC | PL（axi_dma_0 + crc32_axis_0） | C*i*，且 D*i−1* 做完（IP 依序累積 CRC） | **5.243 ms**（262,144 clock ÷ 50 MHz） |
| A5 GET | driver | 最後一段 D | 等中斷 |
| A6~A8 | app、PL GPIO | A5 | < 0.1 ms |

**關鍵路徑（critical path）分析**：AOV 圖中，**D*i* 和 R*i+1*、C*i+1* 可以同時進行**（PL 在算第 *i* 段時，PS 已經在讀下一段）。所以總時間 ≈ 段數 × max(讀 + 複製, DMA)：
- **暖快取**：讀 + 複製 ≈ 2.9 + 1.6 = 4.5 ms < DMA 5.24 ms，關鍵路徑落在 **D（PL 運算）**，PL 一直有資料可算 → 50 MB 實測 271 ms ≈ 50 × 5.24 ms + 固定開銷，接近純硬體 262 ms（5.1-2 節）。
- **冷讀取**：讀 USB ≈ 40 ms ≫ DMA 5.24 ms，關鍵路徑落在 **R（USB 讀取）** → 50 MB 實測 2279 ms，大約是 50 × (40 + 1.6) ms；PL 大部分時間在等資料。要再加速，要改善的是 USB / 檔案系統，而不是 CRC IP。
- PS 版沒有這種重疊：讀完一段才能算下一段，所以總時間 = 讀 + 算，冷讀取 50 MB 為 2846 ms。

---

## 4. Verification

### 4.1 RTL 模擬（已完成，19/19 PASS）
| 測試 | 目的 | Bytes | 每段 | TVALID 空檔 | 期待（zlib） | RTL | 結果 |
|---|---|---|---|---|---|---|---|
| check_123456789 | 標準檢查值 | 9 | 9 | 0% | 0xCBF43926 | 0xCBF43926 | PASS |
| empty | 0 byte | 0 | – | – | 0x00000000 | 0x00000000 | PASS |
| len1 / 2 / 3 / 5 / 7 | 最後一拍只有 1~3 bytes（TKEEP） | 1~7 | 1 段 | 0% | zlib | 相同 | PASS |
| zeros_64 / ones_64 | 全 0、全 0xFF | 64 | 64 | 0% | 0x758D6336 / 0x0F6187BA | 相同 | PASS |
| text_hello | 文字 + 空檔 | 30 | 30 | 20% | 0x237D8B0C | 0x237D8B0C | PASS |
| rand_1KB_gap50 | 一半時間沒資料 | 1024 | 1024 | 50% | 0x45766BEA | 0x45766BEA | PASS |
| chunks_4K_x1K | 跨 4 次 DMA 累積 | 4096 | 1024 | 10% | 0xFF0E763C | 0xFF0E763C | PASS |
| chunks_odd_333 | 每段長度不是 4 的倍數 | 1000 | 333 | 25% | 0x6B0970D6 | 0x6B0970D6 | PASS |
| chunks_64K_x4K | 17 段、最後 1 byte | 65537 | 4096 | 30% | 0x8E26D96F | 0x8E26D96F | PASS |
| midclear | 先送垃圾資料再 CLEAR | 100 | 100 | 0% | 0xE9DBAD83 | 0xE9DBAD83 | PASS |

每段結束都檢查：中斷有拉起、W1C 後中斷消失、BYTE_CNT 正確。完整表：[`docs/sim_results.md`](docs/sim_results.md)。

另做 **mutation test**：把多項式改成 0xEDB88321 → 1/19 PASS；讓 IP 忽略 TKEEP[3] → 長度非 4 倍數的測試全部 FAIL。表示測試確實抓得到錯誤。

### 4.2 量測用檔案的期待值
`crc32bench -g /tmp` 產生的檔案內容固定（xorshift32），CRC 可先算好：

| 檔案 | 大小 | 期待 CRC32 | 來源 |
|---|---|---|---|
| `test_1KB.bin` | 1,024 B | **0x4AC297AA** | zlib、C 查表法、RTL 模擬（256 cycles）三者一致 |
| `test_1MB.bin` | 1,048,576 B | **0xE6568D53** | zlib、C 查表法、RTL 模擬（262,144 cycles）三者一致 |
| `test_50MB.bin` | 52,428,800 B | **0xDD92ABBE** | zlib、C 查表法一致 |

### 4.3 上板測試（期待 vs 量測）
| 測試 | 指令 | 期待 | 量測 |
|---|---|---|---|
| driver 載入 | `dmesg \| grep crc32pl` | `CRC32 PL ready: /dev/crc32pl, ... irq NN, chunk 1024 KB x2` | ✅ `CRC32 PL ready: /dev/crc32pl, crc 0x43c00000, irq 46, chunk 1024 KB x2` |
| 中斷 | `cat /proc/interrupts \| grep crc32pl` | GIC 62，每次 DMA 傳輸 +1 | ✅ `46: 171 GIC-0 62 Level crc32pl` |
| 檢查值 | `crc32bench -t` | SW、PL 都是 0xCBF43926 | ✅ SW、PL 都是 0xCBF43926 |
| 1KB | `crc32bench /tmp/test_1KB.bin` | 0x4AC297AA，Match ✅ | ✅ 0x4AC297AA |
| 1MB | 同上 | 0xE6568D53，Match ✅ | ✅ 0xE6568D53 |
| 50MB | 同上 | 0xDD92ABBE，Match ✅ | ✅ 0xDD92ABBE |
| Shell | `cat /mnt/usb/test_1MB.txt > /dev/crc32pl; cat /dev/crc32pl` | `crc32=0xE6568D53 bytes=1048576` | ✅ `crc32=0xE6568D53 bytes=1048576 transfers=256 hw_cycles=262146`（`cat` 每次 write 4 KB → 1 MB ÷ 4 KB = 256 次 DMA；1 MB ÷ 4 B = 262,144 cycles，實測只多 2 個 cycle） |
| USB host | 插隨身碟後 `dmesg` | `ci_hdrc ... EHCI Host Controller`、`sda: sda1` | ✅ `Found SMSC USB3320 ULPI transceiver`、`usb 1-1.2: new high-speed USB device`、`sda: sda1`（63.3 GB，vfat） |
| Ethernet | `udhcpc -i eth0` | `macb ... link up` | ✅ `macb e000b000.ethernet eth0: link up (1000/Full)`、`Lease of 192.168.50.87 obtained` |
| Samba | `pl_test.sh setup`；Windows `net use \\192.168.50.87\usb_share /user:sambauser 1234` | smbd 啟動、Windows 可讀寫 | ✅ smbd log：`sam authentication for user [sambauser] succeeded`、`connect to service usb_share`；Windows 可開啟 `pl_logs`、建立與修改 `test.txt` |
| USB 檔案 CRC | `pl_test.sh bench 5` | 三個檔案 PL = PS = 期待值 | ✅ 45 次全部正確（見 5.1-2） |

### 4.4 PL 版狀態機實測（crc32-guard-fsm-pl，2026-12-24）
`insmod crc32-gpio-ctrl.ko` 後執行 `crc32-guard-fsm-pl /dev/crc32_gpio /tmp/test.txt both &`，每次按鈕 1 都同時用 PL 與 PS 計算並比對：

| 狀態 → 動作 | 檔案 | 結果 | LED |
|---|---|---|---|
| 開機 | — | `PL CRC32 IP OK (self-test "123456789" = 0xCBF43926)`；讀回既有基準 → SAFE | 恆亮 |
| INIT → 按鈕 1 | 10 bytes | `INIT -> SAFE (Baseline established: 0xC80323C9)` | 恆亮 |
| SAFE → 按鈕 1 | 修改後 14 bytes | `SAFE -> ALARM (Mismatch! Calc=0x074D8FFC vs Base=0xFDACD76E)` | 閃爍 |
| ALARM → 按鈕 2 | — | `ALARM -> UNTRUSTED (Alarm muted, keep baseline 0xFDACD76E)` | 熄滅 |
| UNTRUSTED → 按鈕 1 | 還原為 `HELLO` | `UNTRUSTED -> SAFE (Match baseline 0xFDACD76E)` | 恆亮 |
| SAFE → 按鈕 1 | 修改後 10 bytes | `SAFE -> ALARM (Mismatch! Calc=0x87E5313B ...)` | 閃爍 |
| ALARM → 按鈕 3 | — | `ALARM -> SAFE (Updated baseline to 0xFDACD76E)` | 恆亮 |
| 非 ALARM 時按鈕 2 / 3 | — | `ignored in state ... (only active in ALARM)` | 不變 |

- 所有計算 `[CRC32] PL vs PS: MATCH`。
- 小檔案（6~14 bytes）PL CalcTime 約 0.02 ms、PS 約 0.002 ms（speed-up 0.07~0.14x）：固定開銷大於計算本身，與 5.1 節 1KB 的結果一致。
- 狀態轉換顯示原本的狀態（例如 `UNTRUSTED -> SAFE`），PS 版會顯示成 `SAFE -> SAFE`。

### 4.5 完整系統實測：Windows → Samba → USB → PL 狀態機（2026-12-31）
板子 `192.168.50.87`（之後改 MAC 為 192.168.50.88，見第 9 節），Windows（F223-PC33，192.168.50.112）以 `sambauser` 登入 `\\192.168.50.87\usb_share`，在隨身碟上編輯 `test.txt`；板子執行 `pl_test.sh fsm /mnt/usb/test.txt`（`crc32-guard-fsm-pl ... both`），每次按鈕 1 都由 PL 計算、PS 比對。log：`/mnt/usb/pl_logs/fsm_20261224_092238.log`。

| # | 狀態 → 動作 | 檔案（Windows 經 Samba 編輯） | PL CRC32 | 結果 | LED |
|---|---|---|---|---|---|
| 1 | INIT → 按鈕 1 | 11 bytes | 0x87E5865B | `INIT -> SAFE (Baseline established: 0x87E5865B)` | 恆亮 |
| 2 | SAFE → 按鈕 1 | 未修改，11 bytes | 0x87E5865B | `SAFE -> SAFE (Match baseline)` | 恆亮 |
| 3 | SAFE → 按鈕 2 / 3 | — | — | `ignored in state SAFE (only active in ALARM)` | 不變 |
| 4 | SAFE → 按鈕 1 | 修改為 13 bytes | 0xD8171308 | `SAFE -> ALARM (Mismatch! Calc=0xD8171308 vs Base=0x87E5865B)` | 閃爍 |
| 5 | ALARM → 按鈕 2 | — | — | `ALARM -> UNTRUSTED (Alarm muted, keep baseline 0x87E5865B)` | 熄滅 |
| 6 | UNTRUSTED → 按鈕 1 | 改回 11 bytes | 0x87E5865B | `UNTRUSTED -> SAFE (Match baseline 0x87E5865B)` | 恆亮 |
| 7 | SAFE → 按鈕 1 | 修改為 12 bytes | 0xE6EBD3F7 | `SAFE -> ALARM (Mismatch! Calc=0xE6EBD3F7 ...)` | 閃爍 |
| 8 | ALARM → 按鈕 3 | — | — | `ALARM -> SAFE (Updated baseline to 0xE6EBD3F7)` | 恆亮 |
| 9 | INIT 時按鈕 2 / 3 | — | — | `ignored in state INIT` | 不變 |

- 9 項全部符合 3.6 節 FSM 規格；每次計算 `[CRC32] PL vs PS: MATCH`，`[CRC32-PL] ... DMA=1`（每次驗證一次 DMA 傳輸）。
- 檔案只有 11~13 bytes：PL 只需 3~4 個 clock，`HwTime` 顯示 0.000 ms（約 0.00008 ms），CalcTime 約 0.02 ms 都是固定開銷，所以 speed-up 0.08~0.11x，與 5.1-2 節小檔案的結論一致。
- 這次測試同時驗證了 Breakdown 的全部元件：② Samba / ②-a eth（macb）/ ②-b file sys（vfat）、③ USB host、④ crc32pl.ko、⑤ crc32-gpio-ctrl.ko、⑥ CRC32 IP、⑦ USB0、⑧ GEM0、⑨ AXI GPIO。

---

## 5. PPA（Bonus）

### 5.1 Performance
**理論值**：IP 每 clock 4 bytes；HP0 32-bit 同時鐘頻率，所以瓶頸對齊在 4 B/clock：

| FCLK_CLK0 | IP 上限 | 50 MB 純硬體時間 |
|---|---|---|
| 100 MHz | 400 MB/s | ≈ 131 ms |
| 50 MHz | 200 MB/s | ≈ 262 ms |

**RTL 模擬**（256 KB、每段 64 KB）：TVALID 沒有空檔時 **4.000 B/clock**；20% 空檔時 3.207 B/clock，也就是 IP 本身不會拖慢，速度取決於 DMA / DDR 供資料的速度。

**實機量測**（2026-12-24，ego-xz7，FCLK_CLK0 = 50 MHz，`crc32bench -f 50`，1KB/1MB 各 10 次、50MB 3 次取平均）：

| 檔案 | SW 時間 | SW MB/s | SW CPU % | PL 時間（端到端） | PL MB/s | PL CPU % | PL 純硬體時間 | Speed-up | CRC32 | 一致 |
|---|---|---|---|---|---|---|---|---|---|---|
| 1KB | 0.015 ms | 70.0 | 98 | 0.028 ms | 37.0 | 75 | 0.005 ms | 0.53x | 0x4AC297AA | ✅ |
| 1MB | 15.813 ms | 66.3 | 100 | 6.666 ms | 157.3 | 21 | 5.243 ms | 2.37x | 0xE6568D53 | ✅ |
| 50MB | 790.166 ms | 66.4 | 100 | 265.506 ms | 197.5 | 28 | 262.144 ms | **2.98x** | 0xDD92ABBE | ✅ |

**分析：**
- **正確性**：三個檔案的 CRC 都等於 4.2 節的期待值，PL 與 PS 結果一致；`crc32bench -t` 的 PL 結果為 0xCBF43926。
- **IP 達到理論速度**：50MB 純硬體時間 262.144 ms = 52,428,800 B ÷ 4 B/clock ÷ 50 MHz，1MB 的 5.243 ms 也完全符合，表示 DMA 經 HP0 供資料的速度跟得上 IP，IP 每個 clock 都收到 4 bytes，沒有任何等待。
- **端到端接近硬體上限**：50MB 端到端 265.5 ms，只比純硬體多 1.3%（driver 的 ping-pong 讓複製與 DMA 同時進行），吞吐量 197.5 MB/s ≈ 理論 200 MB/s。
- **CPU 釋放**：SW 版 CPU 100%；PL 版 1MB / 50MB 只用 21% / 28%（只花在把資料複製到 DMA buffer），其餘時間 CPU 可做別的事。
- **小檔案的交叉點**：1KB 時 PL 反而較慢（0.53x），因為系統呼叫、啟動 DMA、等中斷的固定成本（約 0.02 ms）大於計算本身；1MB 起 PL 明顯較快。
- **中斷次數**：`/proc/interrupts` 中 crc32pl（GIC 62）共 171 次 = 自我測試 1 + 1KB 10 + 1MB 10 + 50MB 3×50 段，與 driver 每 1 MB 一次 DMA 傳輸的設計相符。
- **進一步加速**：IP 已是瓶頸（4 B/clock），把 FCLK_CLK0 提高到 100 MHz，理論可再快約 2 倍；5.3-2 節 WNS +11.081 ns 顯示時序有足夠餘裕。

- **SW**：PS Cortex-A9 跑 256-entry 查表法（同 `compute_crc32()`）。
- **PL 端到端**：包含 `copy_from_user` 到 DMA buffer、DMA、等中斷、讀結果。
- **PL 純硬體**：`hw_cycles / FCLK`，只算 IP 收資料的時間。
- **CPU %**：量測期間行程的 CPU 時間 / 經過時間。PL 版本等中斷時會睡眠，CPU 只花在複製資料；SW 版本 CPU 一直是 100%。
- 預期：1KB 時 PL 反而較慢（系統呼叫、啟動 DMA、中斷的固定成本 > 計算時間），檔案越大 PL 優勢越明顯。這個「交叉點」可以作為報告分析重點。

### 5.1-2 完整系統實測：USB 隨身碟 + Samba（`pl_test.sh bench 5`，2026-12-24）
檔案放在 USB 隨身碟（`/dev/sda1`，FAT32，經 ③ USB host driver + ⑦ USB0），用 `crc32-guard-fsm-pl --once` 量，每種情況 5 次取平均。冷讀取時 PL、PS **各自先清 page cache**，兩邊都真的從 USB 讀；暖快取時資料已在記憶體，同一次跑 PL + PS 並比對。

| 檔案 | 讀取 | PS CalcTime | PL HwTime | 運算加速 | PS TotalTime | PL TotalTime | Total 加速 | PS CPU | PL CPU | CRC32 | 正確 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 KB | 冷讀取 | 0.020 ms | 0.005 ms | 4.04x | 3.103 ms | 4.641 ms | 0.67x | 25% | 27% | 0x4AC297AA | ✅ |
| 1 KB | 暖快取 | 0.019 ms | 0.005 ms | 3.84x | 0.133 ms | 0.565 ms | 0.23x | 100% | 95% | 0x4AC297AA | ✅ |
| 1 MB | 冷讀取 | 16.508 ms | 5.243 ms | 3.15x | 62.710 ms | 53.704 ms | 1.17x | 39% | 19% | 0xE6568D53 | ✅ |
| 1 MB | 暖快取 | 16.679 ms | 5.243 ms | 3.18x | 21.543 ms | 12.671 ms | 1.70x | 100% | 59% | 0xE6568D53 | ✅ |
| 50 MB | 冷讀取 | 840.868 ms | 262.144 ms | 3.21x | 2846.218 ms | 2279.060 ms | 1.25x | 40% | 17% | 0xDD92ABBE | ✅ |
| 50 MB | 暖快取 | 824.849 ms | 262.144 ms | 3.15x | 970.320 ms | 271.150 ms | **3.58x** | 100% | 88% | 0xDD92ABBE | ✅ |

**分析：**
- **正確性**：30 次冷讀取 + 15 次暖快取，CRC 全部等於期待值，暖快取時 PL 與 PS 每次都 MATCH。
- **純運算加速約 3.2 倍**，和檔案大小、冷熱無關：PS 查表約 16.5 ms/MB（≈ 63 MB/s），PL 固定 4 B/clock × 50 MHz（200 MB/s），1KB 也是 3.8~4x，代表 IP 本身沒有額外開銷。
- **冷讀取時瓶頸是 USB**：50 MB 冷讀取 PL 總時間 2279 ms，扣掉硬體 262 ms，約 2.0 s 在讀 USB → **約 25 MB/s**（USB 2.0 隨身碟的典型速度）。PL 能和 USB 讀取重疊運算（ping-pong），所以只比讀檔多一點；PS 讀完一段還要再花 CPU 算，所以多出約 570 ms → 1.25x。
- **暖快取時看得出 PL 的完整效果**：50 MB 271 ms vs 970 ms，3.58x，接近 5.1 節的 197 MB/s。
- **小檔案 PL 比較慢**：1KB 的總時間被開 `/dev/crc32pl`、CLEAR、DMA、中斷這些固定成本（約 0.4 ms）主導。實際系統可以小檔案用 PS、大檔案用 PL。
- **CPU**：冷讀取時兩邊都在等 USB，CPU 都低；暖快取時 PL 的 CPU 仍有 59%~88%，因為 `read()` 與 `write()` 共要複製兩次資料（page cache → 使用者 buffer → DMA buffer）。5.4 節的 `mmap` 可省掉一次複製。
- **PL 送資料欄位（報告中另列）不是運算時間**：`write()` 把資料放進 DMA buffer 就返回，DMA 和下一段 `read()` 同時進行，所以 50 MB 只有約 110 ms，比 HwTime 還短。早期版本把它當成 CalcTime，算出 7.3x，是高估的。

**重現性**：12-31 再跑一次 `pl_test.sh all 5`（bench_20261224_090225），50 MB 運算加速 3.24x / 3.17x（冷 / 暖）、暖快取 Total 3.60x、冷讀取 Total 1.25x，與上表相差 1% 以內；CRC 全部正確。

**RAM 對照組**（第一次測時隨身碟沒被認到，檔案其實放在 RAM 的 `/mnt/usb`）：50 MB PS 830.9 ms vs PL 262.1 ms（3.17x），TotalTime 997 ms vs 272 ms（3.67x），和上表暖快取一致，可當作「沒有 USB 瓶頸」的上限。

### 5.2 Area
Vivado 2018.3 implementation 後 `report_utilization -hierarchical`（2026-12-31，xc7z020clg484-1）。加入 PL 前（只有 PS + 2 個 AXI GPIO）的基準為 621 LUT、822 FF、0 BRAM。

| Instance | 用途 | LUT | 其中 LUTRAM | FF | RAMB36 |
|---|---|---|---|---|---|
| **crc32_axis_0** | ⑥ CRC32 IP（本組設計） | **258** | 0 | **169** | 0 |
| axi_dma_0 | DMA（MM2S） | 491 | 0 | 738 | 1 |
| axi_smc | SmartConnect（DMA → HP0） | 605 | 80 | 822 | 0 |
| axi_gpio_0 | ⑨ 按鈕 | 65 | 0 | 99 | 0 |
| axi_gpio_1 | ⑨ LED | 33 | 0 | 36 | 0 |
| rst_ps7_0_50M | reset | 16 | 0 | 33 | 0 |
| processing_system7_0、xlconcat_0 | PS7（硬體）、中斷合併 | 0 | 0 | 0 | 0 |
| **整個設計** | | **2,040** | 80 | **2,557** | **1** |
| Zynq-7020 總量 | | 53,200 | 17,400 | 106,400 | 140 |
| **佔用率** | | **3.83%** | 0.46% | **2.40%** | **0.71%** |

**分析：**
- **CRC32 IP 很小**：258 LUT（0.48%）、169 FF（0.16%）、不用 BRAM / DSP。硬體不用查表：`crc32_core.v` 把每個 byte 的 8 次「右移 + 條件 XOR 0xEDB88320」、4 bytes 共 32 步展開成組合邏輯，合成後化簡成一組 XOR 網路，所以不需要 256 格的記憶體表。Yosys 預估 ≈319 LUT / 169 FF，FF 與實際完全相同（32-bit CRC 暫存器 + 計數器 + AXI-Lite 暫存器）。
- **搬資料的成本比算 CRC 大**：DMA + SmartConnect 共 1,096 LUT、1,560 FF、1 個 BRAM（DMA 的 FIFO），是 CRC IP 的 4 倍以上。加速器的面積大部分花在「把資料從 DDR 送進 PL」。
- **加入 PL 後的增量**：2,040 − 621 = **+1,419 LUT**、2,557 − 822 = **+1,735 FF**、+1 BRAM，仍只用了晶片不到 4%，剩下的空間足夠再放更寬（8 bytes/clock）的 CRC 核心或其他加速器。

### 5.3 Power
`report_power`（vectorless，Confidence Level：Low），Junction Temperature 44.3 °C。

| | 加入 PL 前 | 加入 PL 後 | 差異 |
|---|---|---|---|
| Total On-Chip Power | 1.663 W | **1.670 W** | **+0.007 W（+0.4%）** |
| Dynamic | 1.526 W | 1.533 W | +0.007 W |
| Device Static | 0.137 W | 0.138 W | +0.001 W |

- 功耗幾乎都來自 PS7（ARM、DDR 控制器），PL 加速器只多 **約 7 mW**。
- 以 50 MB 暖快取為例：PS 版 CPU 100% 算 970 ms，PL 版 271 ms 完成且 CPU 只用 88%（等中斷時可睡眠），用多 0.4% 的功耗換到 3.6 倍的速度，**每次驗證的能量明顯較低**。
- vectorless 估計沒有實際切換率，數字屬於估計值；要更準可用模擬產生的 SAIF 檔重新分析。

### 5.3-2 Timing
`report_timing_summary`，FCLK_CLK0 = 50 MHz（週期 20 ns）：

| | 加入 PL 前 | 加入 PL 後 |
|---|---|---|
| WNS（setup） | +13.483 ns | **+11.081 ns** |
| WHS（hold） | — | +0.041 ns |
| 失敗路徑 | 0 | **0**（共 7,303 個 endpoint） |

- 時序完全通過。最長路徑約 20 − 11.081 ≈ 8.9 ns，粗估可跑到約 110 MHz，所以 5.1 節提到的「FCLK 提高到 100 MHz、50 MB 純硬體時間減半到 ≈131 ms」是可行的（需重新 implementation 確認）。

### 5.4 改進方向
- driver 改用 `mmap` 讓程式直接把檔案讀進 DMA buffer，省掉一次 `copy_from_user`。
- DMA 開 Scatter-Gather，一次送多段，減少中斷次數。
- 64-bit HP + 8 bytes/clock 的 CRC 核心。

### 5.5 PS 與 PL 的差異
| | PS（軟體，`crc32-guard-fsm`） | PL（硬體，`crc32-guard-fsm-pl`） |
|---|---|---|
| 誰在算 | ARM Cortex-A9 | FPGA 上的 CRC32 IP（`crc32_axis_0`） |
| 怎麼算 | 256-entry 查表：每個 byte 讀取、XOR、查表、位移、XOR、迴圈，約 10 個 CPU clock / byte | 32 次位元運算展開成 XOR 電路，**1 clock 處理 4 bytes** |
| 時脈 | 約 667 MHz | 50 MHz |
| 實測速度 | 66 MB/s | **197.5 MB/s**（理論 200 MB/s） |
| 資料搬移 | CPU 逐 byte 讀 | **AXI DMA** 經 HP0 直接從 DDR 送進 IP |
| 完成通知 | 迴圈結束 | **中斷**（GIC 62） |
| CPU 佔用率（50 MB） | 100% | **28%** |
| 小檔案（1 KB） | **較快**（0.015 ms） | 較慢（0.028 ms），固定開銷 > 計算時間 |
| 彈性 | 改程式即可 | 改電路、重新產生 bitstream |
| 資源成本 | 不佔 FPGA | CRC32 IP ≈ 319 LUT、169 FF（Yosys 估計），另加 AXI DMA |

PL 時脈只有 CPU 的約 1/13，卻快了約 3 倍，原因是**平行化**：硬體 1 個 clock 完成 4 bytes，CPU 約需 40 個 clock。

**PL 的優勢**
1. **速度**：50 MB 從 790 ms 降到 266 ms（2.98x），IP 已達理論極限；FCLK 提高到 100 MHz 理論上可再快約 2 倍。
2. **釋放 CPU**：板子同時要跑 Samba、網路、按鈕監控；CRC 交給硬體後 CPU 有 70% 以上的時間可以服務其他工作，驗證大檔案時檔案分享不會變慢。
3. **延遲穩定**：硬體每 clock 固定 4 bytes，不受 CPU 負載影響（50 MB 純硬體時間正好 262.144 ms）。
4. **省電潛力**：CPU 等待時睡眠，專用電路完成相同工作。

**PL 的限制**：小檔案沒有優勢（可設門檻：小檔案用 PS、大檔案用 PL）；剩下的 CPU 佔用主要是把資料複製到 DMA buffer，改用 `mmap` 可再降低。

### 5.6 CPU 佔用率怎麼算
`crc32bench.c` 在計算前後讀兩種時鐘：

```
CPU 佔用率 = 程式用掉的 CPU 時間（CLOCK_PROCESS_CPUTIME_ID）÷ 經過時間（CLOCK_MONOTONIC）× 100%
```

| 時鐘 | 量的是 |
|---|---|
| `CLOCK_MONOTONIC` | 經過的時間（像碼表） |
| `CLOCK_PROCESS_CPUTIME_ID` | CPU 實際為這個程式工作的時間（user + kernel），**睡眠等待不算** |

以 50 MB 為例：

| | 經過時間 | CPU 時間 | CPU 佔用率 |
|---|---|---|---|
| PS 軟體 | 790 ms | ≈ 790 ms | **100%**（一直在跑查表迴圈） |
| PL 硬體 | 265.5 ms | ≈ 74 ms | **28%** |

PL 版的 CPU 只做兩件事：把資料 `copy_from_user` 到 DMA buffer、寫暫存器啟動 DMA；接著 driver 呼叫 `wait_for_completion` **讓程式睡眠**，由 CRC32 IP 計算，算完以中斷喚醒。睡眠期間不計入 CPU 時間，所以 28% 幾乎都是「搬資料」，不是「算 CRC」。

---

## 6. Code

### 6.1 檔案結構
```
crc32-pl/
├── hw/
│   ├── rtl/crc32_axis_top.v     # AXI4-Stream + AXI4-Lite + irq（自製 IP 頂層）
│   ├── rtl/crc32_core.v         # 4 bytes/clock CRC32 組合邏輯
│   ├── tb/tb_crc32.v            # testbench（模擬 AXI DMA MM2S）
│   ├── tb/run_sim.py            # 自動回歸測試（對照 zlib.crc32）
│   └── vivado/
│       ├── package_ip.tcl       # 把 RTL 包成 IP：ego:user:crc32_axis:1.0 → ip_repo/
│       └── add_crc32_pl.tcl     # 在 SAMBA_CRC32_PL 的 BD 加入 DMA + CRC IP 並接線
├── ip_repo/crc32_axis_1.0/      # （執行 package_ip.tcl 後產生）
├── sw/linux/
│   ├── driver/crc32_pl.c, crc32_pl_ioctl.h   # ④ CRC32 driver（kernel module）
│   ├── app/crc32-guard-fsm-pl.c # ①-a PL 版狀態機（由 PS 版修改）
│   ├── app/crc32bench.c, pl_crc32.h          # ①-b 量測程式、PS / PL CRC 函式庫
│   ├── app/pl_test.sh           # 板端測試腳本（net / setup / drivers / gen / bench / report / fsm）
│   ├── ps_shared/crc32-gpio-ctrl.c  # ⑤ PS 組員的按鈕 / LED driver（未修改，PS / PL 共用）
│   ├── ps_shared/crc32-guard-fsm.c  # PS 組員原本的狀態機（對照用，未修改）
│   └── petalinux/system-user.dtsi, crc32-nodes.dtsi, crc32-gpio-nodes.dtsi, usb-host.dtsi
├── scripts/add_to_petalinux.sh  # driver + app + device tree 加進 PetaLinux 並 build
└── docs/
    ├── sim_results.md            # RTL 模擬結果
    ├── img/block_design.png      # Vivado Block Design 截圖
    ├── PL_Test.md / PL_Test.docx # 測試流程與分析邏輯
    └── CRC32_PL_工作紀錄.pdf      # 工作紀錄
```

### 6.2 C 程式一覽
| 檔案 | 行數 | 在哪裡執行 | Breakdown | 作者 | 主要函式 / 內容 |
|---|---|---|---|---|---|
| `sw/linux/driver/crc32_pl.c` | 376 | Linux kernel（`crc32pl.ko`） | ④ | 本組 PL | `crc32pl_probe`（對應 DT、`dma_alloc_coherent` 兩塊 buffer、`request_irq`）、`crc32pl_write`（ping-pong 送 DMA）、`crc32pl_start`（寫 DMA `SA` / `LENGTH`）、`crc32pl_isr`（W1C、`complete`）、`crc32pl_wait`、`crc32pl_get`、`crc32pl_ioctl`、`crc32pl_read` |
| `sw/linux/driver/crc32_pl_ioctl.h` | 66 | kernel / user 共用 | ④ | 本組 PL | `CRC32PL_IOC_CLEAR`、`CRC32PL_IOC_GET`、`struct crc32pl_result` |
| `sw/linux/app/crc32-guard-fsm-pl.c` | 516 | user space | ①-a | 本組 PL（由 PS 版修改） | `main`（按鈕事件迴圈、FSM）、`compute_file_crc32_pl`、`compute_file_crc32_sw`、`compute_file_crc32`（pl / sw / both）、`cpu_ms_now`、`set_led_mode`、`save_baseline` / `load_baseline`、`--once` 量測模式 |
| `sw/linux/app/pl_crc32.h` | 115 | user space（header-only） | ①-b | 本組 PL | `sw_crc32_init`、`sw_crc32_update`、`sw_crc32`、`pl_crc32_buf`、`pl_crc32_file` |
| `sw/linux/app/crc32bench.c` | 176 | user space | ①-b | 本組 PL | `-t` 自我測試、`-g` 產生測試檔（xorshift32）、`-f` FCLK、`-n` 次數；PS / PL 時間、MB/s、CPU% |
| `sw/linux/ps_shared/crc32-gpio-ctrl.c` | 401 | Linux kernel（`crc32-gpio-ctrl.ko`） | ⑤ | PS 組員 | 按鈕 ISR（讀 `IP_ISR`、W1C、`wake_up`）、`c32_gpio_read`（`"btn=N count=M"`）、`c32_gpio_write`（LED 0 / 1 / 2）、`blink_timer_fn` |
| `sw/linux/ps_shared/crc32-guard-fsm.c` | 318 | user space | ①-a（PS 版） | PS 組員 | `compute_file_crc32_timed`（查表法 + 計時）、FSM；PL 版以此為基礎 |

共約 2,000 行 C；另有 Verilog（`hw/rtl`）、Tcl（`hw/vivado`）、shell（`pl_test.sh`、`add_to_petalinux.sh`）。

### 6.3 重點程式碼

#### ① PS 查表法（`pl_crc32.h`，①-b 對照組）
256 格表，一次處理 1 byte；與 PS 組員 `compute_crc32()` 相同。
```c
static uint32_t sw_crc32_table[256];

static inline void sw_crc32_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : (c >> 1);
		sw_crc32_table[i] = c;
	}
}

static inline uint32_t sw_crc32_update(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	if (!sw_crc32_table[1])
		sw_crc32_init();
	while (len--)
		crc = sw_crc32_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return crc;            /* 結果 = crc ^ 0xFFFFFFFF */
}
```

#### ② app 把檔案交給 PL（`crc32-guard-fsm-pl.c`，①-a → ④）
```c
int crc_fd = open("/dev/crc32pl", O_RDWR);
ioctl(crc_fd, CRC32PL_IOC_CLEAR);                 /* CRC 回到 0xFFFFFFFF */

for (;;) {
    ssize_t n = read(fd, io_buf, IO_BUF_SIZE);    /* 從 USB 檔案讀 1 MB */
    if (n == 0) break;
    for (ssize_t off = 0; off < n; ) {            /* 送給硬體，DMA 由 driver 處理 */
        ssize_t w = write(crc_fd, io_buf + off, (size_t)(n - off));
        off += w;
    }
}

struct crc32pl_result res;
ioctl(crc_fd, CRC32PL_IOC_GET, &res);             /* 等最後一段 DMA 完成，讀 CRC_RESULT */
rep->crc   = res.crc;
rep->hw_ms = res.hw_cycles / PL_CLK_MHZ / 1000.0; /* CYCLE_CNT ÷ 50 MHz */
```

#### ③ driver：ping-pong 送 DMA（`crc32_pl.c`，④ → ⑥）
複製下一段到另一塊 buffer 時，上一段的 DMA 還在跑（3.7 節 AOV 的重疊）。
```c
static ssize_t crc32pl_write(struct file *f, const char __user *ubuf, size_t len, loff_t *off)
{
	...
	while (done < len) {
		size_t n = min(len - done, d->chunk);         /* 每段 chunk_kb（預設 1 MB） */
		void *b = d->buf[d->cur];

		if (copy_from_user(b, ubuf + done, n))        /* 上一段 DMA 進行中，同時複製這一段 */
			{ ret = -EFAULT; break; }
		ret = crc32pl_wait(d);                        /* 等上一段完成（中斷） */
		if (ret)
			break;
		crc32pl_start(d, d->buf_phys[d->cur], n);     /* 啟動這一段 */
		d->cur ^= 1;                                  /* 換另一塊 buffer */
		d->total += n;
		d->transfers++;
		done += n;
	}
	...
}

static void crc32pl_start(struct crc32pl_dev *d, dma_addr_t phys, size_t len)
{
	reinit_completion(&d->done);
	d->pending = true;
	wmb();                                        /* 資料寫進記憶體後才啟動 DMA */
	dma_wr(d, DMA_MM2S_SA, (u32)phys);            /* 來源實體位址 */
	dma_wr(d, DMA_MM2S_LENGTH, (u32)len);         /* 寫入長度 = 開始傳輸 */
}
```

#### ④ driver：中斷與取結果（`crc32_pl.c`，⑥ → ④）
```c
static irqreturn_t crc32pl_isr(int irq, void *data)
{
	struct crc32pl_dev *d = data;

	if (!(crc_rd(d, CRC_REG_STATUS) & CRC_ST_DONE))
		return IRQ_NONE;
	crc_wr(d, CRC_REG_STATUS, CRC_ST_DONE);       /* W1C：清 DONE，irq 拉低 */
	complete(&d->done);                           /* 叫醒 crc32pl_wait() */
	return IRQ_HANDLED;
}

static int crc32pl_get(struct crc32pl_dev *d, struct crc32pl_result *r)
{
	int ret;

	mutex_lock(&d->lock);
	ret = crc32pl_wait(d);                        /* 等最後一段 */
	r->crc         = crc_rd(d, CRC_REG_RESULT);   /* 0x08 */
	r->bytes       = crc_rd(d, CRC_REG_BYTES);    /* 0x0C */
	r->beats       = crc_rd(d, CRC_REG_BEATS);    /* 0x10 */
	r->hw_cycles   = crc_rd(d, CRC_REG_CYCLES);   /* 0x14 */
	r->transfers   = d->transfers;
	r->total_bytes = d->total;
	mutex_unlock(&d->lock);
	return ret;
}
```

#### ⑤ 狀態機：按鈕事件（`crc32-guard-fsm-pl.c`，⑤ → ①-a）
```c
for (;;) {
    char line[64];
    ssize_t r = read(dev_fd, line, sizeof(line) - 1);   /* 阻塞到有按鈕："btn=1 count=3" */
    line[r] = '\0';
    sscanf(line, "btn=%d count=%u", &btn, &cnt);

    if (btn == 1) {                                     /* 驗證 */
        compute_file_crc32(file_path, &engine, &latest_crc);   /* PL（或 PS / both） */
        if (state == STATE_INIT || !has_baseline) {
            baseline_crc = latest_crc;  save_baseline(baseline_crc);
            state = STATE_SAFE;  set_led_mode(dev_fd, LED_ON);
        } else if (latest_crc == baseline_crc) {
            state = STATE_SAFE;  set_led_mode(dev_fd, LED_ON);
        } else {
            state = STATE_ALARM; set_led_mode(dev_fd, LED_BLINK);
        }
    } else if (btn == 2 && state == STATE_ALARM) {      /* 解除警報，保留舊基準 */
        state = STATE_UNTRUSTED; set_led_mode(dev_fd, LED_OFF);
    } else if (btn == 3 && state == STATE_ALARM) {      /* 信任修改，更新基準 */
        baseline_crc = latest_crc;  save_baseline(baseline_crc);
        state = STATE_SAFE;  set_led_mode(dev_fd, LED_ON);
    }                                                   /* 其他狀態下按鈕 2 / 3 忽略 */
}
```

#### ⑥ 按鈕中斷（`crc32-gpio-ctrl.c`，PS 組員，⑨ → ⑤）
```c
isr = ioread32(d->btn_base + XGPIO_IPISR_OFF);           /* 0x120：哪個 channel 中斷 */
if (!(isr & XGPIO_CH1_IRQ_MASK))
    return IRQ_NONE;
btn_raw = ioread32(d->btn_base + XGPIO_DATA_OFF);        /* 0x00：按鈕狀態 */
iowrite32(isr & XGPIO_CH1_IRQ_MASK, d->btn_base + XGPIO_IPISR_OFF);   /* W1C */

btn_num = decode_button_press(btn_raw);
d->last_btn = btn_num;  d->event_count++;  d->event_ready = 1;
wake_up_interruptible(&d->wq);                           /* 叫醒 c32_gpio_read() */
```

#### ⑦ CPU 佔用率（`crc32-guard-fsm-pl.c`，5.6 節）
```c
static double cpu_ms_now(void)                  /* 這個行程用掉的 CPU 時間（睡眠不算） */
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
/* CPU% = (cpu_ms_now() − c0) ÷ 經過時間（CLOCK_MONOTONIC） × 100 */
```

完整程式碼在 `sw/linux/` 目錄。

---

## 7. 建置與執行步驟

### 7.1 RTL 模擬
```bash
sudo apt install iverilog
cd hw/tb && python3 run_sim.py          # 約 20 秒，19 項
```

### 7.2 把 CRC32 包成 IP（一次就好）
CRC32 RTL 以 Vivado IP Packager 包成正式 IP：**`ego:user:crc32_axis:1.0`**（IP Catalog → User Repository → UserIP →「CRC32 AXI4-Stream Accelerator」）。

在虛擬機（`tim@tim-VirtualBox:~$`）：
```bash
source ~/Xilinx/Vivado/2018.3/settings64.sh
cd ~/crc32-pl
vivado -mode batch -source hw/vivado/package_ip.tcl
ls ip_repo/crc32_axis_1.0          # component.xml、src/、xgui/
```
最後應印出 `bus interfaces: s_axi (aximm, slave)、s_axis (axis, slave)、aclk、aresetn、irq` 與 `IP packaged to ...`。

<details><summary>用 GUI 手動包（腳本失敗時）</summary>

1. Tools → Create and Package New IP → **Package a specified directory** → 選 `hw/rtl`。
2. Identification：Vendor `ego`、Library `user`、Name `crc32_axis`、Version `1.0`。
3. Ports and Interfaces：確認有 `s_axi`（AXI4-Lite slave）、`s_axis`（AXI4-Stream slave）、`aclk`、`aresetn`、`irq`（interrupt，LEVEL_HIGH）。
4. Addressing and Memory：`s_axi` 有 memory map。
5. Review and Package → Package IP，存到 `ip_repo/crc32_axis_1.0`。
</details>

### 7.3 Vivado（SAMBA_CRC32_PL）
1. 開啟 `SAMBA_CRC32_PL` → Open Block Design。
2. Tcl Console：`source <repo>/hw/vivado/add_crc32_pl.tcl`
   - 自動把 `ip_repo` 加進 IP Repository，放入 **`crc32_axis_0`**（ego:user:crc32_axis:1.0）與 `axi_dma_0`（只開 MM2S）
   - 開 HP0（32-bit），接 GP0 / HP0 / AXI4-Stream
   - `crc32_axis_0/irq` → `xlconcat_0/In1`
   - 若還沒執行 7.2，會改用 RTL module reference（cell 名稱和接線相同）
3. 確認 Address Editor、`validate_bd_design` 沒有錯誤。
4. Generate Bitstream → Export Hardware（include bitstream）。
5. 記錄 Utilization、Power（5.2、5.3 節）。

### 7.4 PetaLinux
```bash
mkdir -p ~/hw_crc32 && rm -f ~/hw_crc32/*.hdf
cp ~/Final_SAMBA_CRC32_PL/Final_SAMBA_CRC32_PL.sdk/design_1_wrapper.hdf ~/hw_crc32/
cd ~/crc32-pl
./scripts/add_to_petalinux.sh <PetaLinux 專案路徑> ~/hw_crc32
```
- 專案路徑**不存在**時會自動建立新的 PetaLinux 專案（例：`~/crc32_pl_linux`），適合先單獨驗證 PL。
- 給 **PS 組員的專案**時，會保留他原本的 driver、app、Samba 與 device tree，只追加 PL 的部分。

腳本會：匯入 hdf → 建立 `crc32pl` 模組、`crc32bench`、`crc32-guard-fsm-pl`（已存在則略過）→ 專案裡沒有按鈕 / LED driver 時加入 PS 組員的 `crc32-gpio-ctrl`（`sw/linux/ps_shared/`）→ 在 `system-user.dtsi` **末尾追加**缺少的節點（`crc32,btns-gpio`、`crc32,status-led`、DMA、CRC32、USB0 host）→ build → 打包 BOOT.BIN。加 `WITH_SAMBA=1` 會把 Samba 與 dosfstools 放進 rootfs：

```bash
WITH_SAMBA=1 ./scripts/add_to_petalinux.sh ~/crc32_pl_linux ~/hw_crc32
```

### 7.5 上板
```sh
dmesg | grep crc32pl
crc32bench -t
crc32bench -g /tmp
crc32bench -f 50 /tmp/test_1KB.bin /tmp/test_1MB.bin /tmp/test_50MB.bin
cat /proc/interrupts | grep crc32pl
crc32-guard-fsm-pl /dev/crc32_gpio /mnt/usb/test.txt both
```
`-f` 填 Vivado 裡 FCLK_CLK0 的實際頻率（MHz）；`Final_SAMBA_CRC32_PL` 是 **50 MHz**。若 `dmesg` 顯示 `cannot allocate ... DMA buffers`，載入時改小：`insmod crc32pl.ko chunk_kb=256`，或在 bootargs 加 `cma=64M`。

### 7.6 板端測試腳本 `pl_test.sh`（對應 PS_Test 流程）
完整流程與分析邏輯：[`docs/PL_Test.md`](docs/PL_Test.md)（Word 版：`docs/PL_Test.docx`）。

```sh
pl_test.sh setup      # 掛載 USB 到 /mnt/usb、設定並啟動 Samba
pl_test.sh drivers    # 載入 driver、硬體自我測試
pl_test.sh gen        # 在 /mnt/usb 產生 test_1KB.txt / test_1MB.txt / test_50MB.txt
pl_test.sh bench 5    # 冷讀取 / 暖快取 × 5 次，PS 與 PL 都量，自動產生比較表
pl_test.sh fsm        # 清除基準值，執行狀態機（按鈕測試）並存 log
```
log 與報告在 `/mnt/usb/pl_logs/`，電腦可經 Samba 直接開啟。`crc32-guard-fsm-pl --once <檔案> both` 可不按按鈕直接量一次，每筆輸出都含 CPU 佔用率。

### 7.7 PL 版狀態機 `crc32-guard-fsm-pl`
PS 組員的 `crc32-gpio-ctrl.ko`（按鈕、LED）**不用改**；`crc32-guard-fsm.c` 改成 [`sw/linux/app/crc32-guard-fsm-pl.c`](sw/linux/app/crc32-guard-fsm-pl.c)：

| 項目 | PS 版 | PL 版 |
|---|---|---|
| 狀態機（INIT / SAFE / ALARM / UNTRUSTED）、按鈕 1/2/3、LED、基準值檔案 | — | **完全相同** |
| CRC32 計算 | app 內 256-entry 查表法 | 檔案資料 `write()` 給 `/dev/crc32pl` → AXI DMA → CRC32 IP → `ioctl(GET)` 讀 CRC_RESULT |
| 讀檔區塊 | 64 KB | 1 MB（減少系統呼叫與 DMA 啟動次數） |
| 開機檢查 | — | 用 `"123456789"` 自我測試 IP（應為 0xCBF43926），失敗自動改用 PS 軟體版 |
| Log | `[CRC32] ... CalcTime ... CRC=` | `[CRC32-PL] ... CalcTime ... HwTime ... DMA=傳輸次數 ... CRC=` |

用法：
```sh
crc32-guard-fsm-pl                                   # 預設 /dev/crc32_gpio、/mnt/usb/test.txt、PL 計算
crc32-guard-fsm-pl /dev/crc32_gpio /mnt/usb/test.txt both   # PL 與 PS 都算，印出是否一致與加速倍數（展示用）
crc32-guard-fsm-pl /dev/crc32_gpio /mnt/usb/test.txt sw     # 只用 PS 軟體（對照組）
```
需要的 driver：`crc32-gpio-ctrl.ko`（`/dev/crc32_gpio`）、`crc32pl.ko`（`/dev/crc32pl`）。

app 不直接存取 IP 的實體位址，因為 AXI DMA 需要「實體位址連續」的 buffer 和中斷，這兩件事只有 kernel driver 做得到；`crc32pl.ko` 負責操作 CRC32 IP（`crc32_axis_0`）與 AXI DMA 的暫存器，app 只用 `write()` / `ioctl()`。

另外也修正 PS 版的一個顯示問題：比對成功時原本印 `%s -> SAFE` 用的是「已經改成 SAFE 之後」的狀態，所以從 UNTRUSTED 回來也會印成 `SAFE -> SAFE`；PL 版改成印出原本的狀態（例如 `UNTRUSTED -> SAFE`）。

**模擬測試**：在開發機上以假裝置（按鈕事件從 FIFO 送入、`/dev/crc32pl` 以 zlib 模擬 driver 行為）跑過兩段展示流程（建立基準 → 修改 → ALARM → 按鈕 2 → 還原 → SAFE；修改 → ALARM → 按鈕 3 覆寫基準 → SAFE），狀態轉換與 CRC 皆正確；50 MB 檔案 `both` 模式 PL / PS 結果一致；拿掉 `/dev/crc32pl` 時會自動退回 PS 軟體版。實機時間請以上板量測為準。

若想在別的程式直接呼叫，也可以用 `pl_crc32.h` 的 `pl_crc32_file(path, &crc)`。

---

## 8. AI 使用紀錄（Bonus）
| 項目 | AI 協助 | 人工確認 |
|---|---|---|
| 架構 | 依 PL 交接文件規劃 AXI DMA + AXI4-Stream IP、暫存器表、中斷 | 組員討論 |
| RTL / testbench | 產生 Verilog 與 testbench、回歸腳本 | 19 項模擬 + mutation test |
| Driver / app | `crc32_pl.c`（直接操作 AXI DMA、ping-pong）、`crc32bench`、`pl_crc32.h` | 上板量測 |
| 文件 | README 架構、Mermaid 圖 | 組員校對 |

對話連結：`TODO`

---

## 9. 遇到的問題與解決方法
| 問題 | 原因 | 解法 |
|---|---|---|
| 檔案長度不是 4 的倍數 | 最後一個 stream beat 只有 1~3 bytes 有效 | 依 TKEEP 逐 byte 決定是否處理；模擬測試 1/2/3/5/7 bytes 與每段 333 bytes |
| 50 MB 無法一次放進 DMA buffer | 連續實體記憶體（CMA）有限、DMA 長度暫存器 23 bit | driver 每 1 MB 一段，IP 跨段累積 CRC，只在 CLEAR 時重設 |
| kernel 的 xilinx_dma driver 會搶走 axi_dma_0 | PetaLinux 預設開啟 dmaengine driver | `system-user.dtsi` 把 axi_dma_0 的 compatible 改成 `ego,axi-dma-raw` |
| 插隨身碟沒有 `/dev/sda`，dmesg 沒有 `ci_hdrc` | 自動產生的 device tree 只有 `status = "okay"`，沒有 `dr_mode` 與 USB PHY，控制器停在 OTG / device 端 | `sw/linux/petalinux/usb-host.dtsi`：加 `usb_phy0`（`ulpi-phy`、view-port 0x170、drv-vbus）與 `&usb0 { dr_mode = "host"; usb-phy = <&usb_phy0>; }`；重新 build 後出現 `Found SMSC USB3320 ULPI transceiver` |
| 量測結果冷讀取 = 暖快取 | 隨身碟沒掛上，`/mnt/usb` 只是 RAM 裡的資料夾 | `pl_test.sh` 加 `need_usb`：沒掛載就停止（`ALLOW_RAM=1` 才允許） |
| 冷讀取 PL 比 PS 慢很多（0.43x） | `--once both` 先跑 PL，PL 把檔案從 USB 讀進 page cache，PS 接著讀的是記憶體 | 冷讀取改成 PL、PS 分開跑，每次前都 `drop_caches` |
| 50 MB「CalcTime 加速 7.3x」 | PL 的 `write()` 放進 DMA buffer 就返回，運算和下一段 `read()` 重疊，CalcTime 比硬體時間還短 | 改用 PS CalcTime ÷ PL HwTime（約 3.2x），`write()` 時間另列為「PL 送資料」 |
| Windows 11 登入 Samba 時好時壞（錯誤 86 / 1326，開檔時跳密碼視窗） | 原 smb.conf 用 `map to guest = Bad User`：Windows 11 常先拿本機帳號試，被當成訪客，而 Win11 封鎖訪客；另外重設密碼後舊的 smbd 沒被停掉（init 腳本 `stop` 顯示 `kill: No such process`） | smb.conf 改為 `map to guest = Never`、`server min protocol = SMB2`、`server signing = auto`、`netbios name = CRC32PL`、關閉印表機；`killall smbd` 後再啟動並等 5 秒（`pl_test.sh setup` 已改）。這些讓設定較適合 Win11，但**時好時壞的根本原因是 MAC 重複**，見下一列與 9.1 節。log 中的 `Failed to fetch domain sid for WORKGROUP` 為單機模式的正常訊息，與此無關 |
| 檔案不存在後，狀態機一直只用 PS | `compute_file_crc32()` 把「開檔失敗」當成 PL 故障，永久切到 PS | PL 函式開檔失敗回傳 -2，不切換；PL 真的失敗時只有那一次改用 PS |
| Samba 登入時好時壞，log 出現別台電腦（F223-PC12）的登入 | **實驗室多塊板子 MAC 相同**：PetaLinux 預設 MAC 都是 `00:0a:35:00:1e:53`（開機訊息 `IPv6 duplicate address ... detected!`），路由器發給它們同一個 IP（192.168.50.87），Windows 的連線有時送到別人的板子 | 換成自訂 MAC：`ifconfig eth0 hw ether 02:12:34:56:78:9a` 後 `udhcpc`，拿到新 IP 192.168.50.88，之後登入穩定成功。`pl_test.sh net`（setup / all 會先執行）自動處理，可用 `BOARD_MAC=02:xx:...` 指定 |
| 學校網路拿不到 IP | 學校為固定 IP，未登記的裝置 DHCP 拿不到位址 | 改在家用路由器下測（DHCP 192.168.50.x）；或板子與電腦直連，雙方手動設 192.168.10.x |
| rootfs 裡沒有 Samba | PetaLinux 2018.3 rootfs 選單沒有 samba，`user-rootfsconfig` 也不會被讀 | `petalinuxbsp.conf` 加 `IMAGE_INSTALL_append = " samba dosfstools"`（`WITH_SAMBA=1`） |

### 9.1 案例：Samba 登入時好時壞 → 實驗室多塊板子 MAC 位址相同（2026-12-31）

**現象**
- Windows 11 用 `net use \\192.168.50.87\usb_share /user:sambauser 1234` 連板子，同一組帳號密碼有時「命令已經成功完成」，有時「系統錯誤 86：指定的網路密碼錯誤」或「1326：使用者名稱或密碼不正確」，大約 4 次成功 1 次。
- 連上之後，用檔案總管開檔也會突然跳出密碼視窗。

**排查過程**

| 步驟 | 做法 | 結果 | 結論 |
|---|---|---|---|
| 1 | 板子上 `pdbedit -L`、`id sambauser` | 帳號存在 | 不是帳號不存在 |
| 2 | 重設密碼 `smbpasswd -a`、重啟 smbd | 仍然時好時壞 | 不是密碼設錯 |
| 3 | 改 smb.conf（`map to guest = Never`、SMB2、signing） | 仍然時好時壞 | 不是設定問題 |
| 4 | 前景除錯：`smbd -F -S -d 3 > /tmp/smb.log 2>&1 &` | 成功那次：`Got user=[sambauser] domain=[] workstation=[F223-PC33] ... succeeded` | 板子本身能正常驗證 |
| 5 | 同一個 log 中出現 **不是自己的電腦** | `Got user=[sambauser] domain=[F223-PC12] workstation=[F223-PC12]` → `NTLMv2 password check failed` → `NT_STATUS_WRONG_PASSWORD` | 有別台電腦在連「我的」板子 |
| 6 | 自己的電腦 `net use` 失敗時，看板子 log | `grep -c "Got user" /tmp/smb.log` = **0**，完全沒有紀錄 | 失敗的那次**根本沒送到我的板子**，是別台機器回的「密碼錯誤」 |
| 7 | 回頭看開機訊息 | `IPv6: eth0: IPv6 duplicate address fe80::20a:35ff:fe00:1e53 detected!` | 網路上有另一台裝置使用**同一個 MAC** |

**根本原因**
- PetaLinux 2018.3 預設每塊 Zynq 板的 Ethernet MAC 都是 **`00:0a:35:00:1e:53`**（Xilinx 預設值）。
- 實驗室有多塊板子接在同一台路由器，路由器依 MAC 發 IP，所以它們都拿到 **192.168.50.87**。
- Windows 連 192.168.50.87 時，封包有時送到我的板子（成功），有時送到同學的板子（那台沒有 `sambauser` 或密碼不同 → 86 / 1326）；同學的電腦（F223-PC12）也會連到我的板子。

```
               ┌──────────── 路由器 192.168.50.1 ────────────┐
               │  依 MAC 發 IP：00:0a:35:00:1e:53 → .87       │
   F223-PC33 ──┤                                              ├── 我的板子    MAC 00:0a:35:00:1e:53 → .87
   F223-PC12 ──┤                                              ├── 同學的板子  MAC 00:0a:35:00:1e:53 → .87
               └──────────────────────────────────────────────┘
               兩塊板子同一個 IP，連線隨機送到其中一塊
```

**解決方式**
```sh
ifconfig eth0 down
ifconfig eth0 hw ether 02:12:34:56:78:9a     # 02: 開頭 = 自訂（locally administered）位址，不會和廠商網卡衝突
ifconfig eth0 up
udhcpc -i eth0                               # 拿到新 IP：192.168.50.88
```
- 之後 Windows 改連 `\\192.168.50.88\usb_share`，板子 log 只剩自己的電腦：`Got user=[sambauser] domain=[] workstation=[F223-PC33]` → `succeeded`。
- 已寫進 `pl_test.sh net`，`pl_test.sh setup` / `all` 會先執行；多塊板子用 `BOARD_MAC=02:12:34:56:78:01 pl_test.sh setup` 各自指定不同 MAC。
- 用腳本在開機後修改，而不是改 device tree：U-Boot 開機時會用自己的 `ethaddr`（預設同一個值）覆蓋 device tree 的 `local-mac-address`。要永久修改，可在 `petalinux-config` → Subsystem AUTO Hardware Settings → Ethernet Settings 設定 MAC，重新 build。

**學到的事**
- 「同樣的輸入時好時壞」常常不是程式或設定的問題，而是**請求送到了不同的地方**。
- 判斷方法：在伺服器端開除錯 log，比對「客戶端失敗的那一次」伺服器有沒有收到。沒收到 → 問題在網路路徑（IP / MAC 衝突、路由），不在伺服器。
- 開機訊息的 `duplicate address detected` 就是 MAC / IP 衝突的直接證據，不能忽略。
- 實驗室多人使用同一套 PetaLinux 專案時，每塊板子都要設定不同的 MAC。


### 9.2 程式碼審查（2026-12-31）
逐一檢查 RTL、driver、app 後找到的問題。

**已修正（GitHub 上的版本）**

| # | 檔案 | 問題 | 會怎樣 | 修正 |
|---|---|---|---|---|
| B1 | `crc32_pl.c` | module 參數 `chunk_kb` 沒檢查範圍 | `insmod crc32pl.ko chunk_kb=0`：`write()` 每次送 0 bytes，**在 kernel 裡無限迴圈**並一直佔著 mutex；`chunk_kb` > 8191：超過 DMA LENGTH 暫存器的 23 bit，長度被截斷，CRC 算錯 | probe 時檢查 1..8191，超出範圍改回 1024 並印警告 |
| B2 | `crc32bench.c` | `-f` 預設 100 MHz，但本專案 FCLK_CLK0 = 50 MHz | 忘了加 `-f 50` 時，「PL hw-only time」只有實際的一半 | 預設改為 50 |
| B3 | `crc32-guard-fsm-pl.c` | 目標檔案不存在時，當成「PL 故障」，之後永久改用 PS | 狀態機之後都不再用 PL（12-31 實測遇到） | 開檔 / `flock` 失敗回傳 -2，不切換；PL 真的失敗時只有那一次改用 PS |

**已知限制（沒有影響目前的測試，報告中說明）**

| # | 位置 | 說明 | 為什麼目前沒問題 / 改進方式 |
|---|---|---|---|
| L1 | `crc32_axis_top.v` AXI4-Lite 寫入 | 要求 AWVALID 與 WVALID **同時**為 1 才接受寫入；AXI 規格允許兩者分開到達 | PS GP0 經 interconnect 送出時兩者同時到達，實測 CLEAR / W1C 都正常。改進：分別鎖存 AW 與 W |
| L2 | `crc32_axis_top.v` | 忽略 `WSTRB`、只支援 32-bit 寫入 | driver 都用 `iowrite32` |
| L3 | `crc32_pl.c` `crc32pl_start()` | 等 DMA idle 最多 100 µs，逾時仍會啟動下一段 | 上一段已收到 TLAST 中斷，DMA 幾乎立即 idle；改進：逾時回傳錯誤 |
| L4 | 狀態機按鈕 3 | 「信任修改」用的是**上一次按鈕 1 算出的 CRC**，不是按下按鈕 3 當下的檔案 | 與 PS 組員的原始設計相同；若 ALARM 後檔案又被改，下次按鈕 1 會再進 ALARM。改進：按鈕 3 時重新計算 |
| L5 | `crc32-gpio-ctrl.c`（PS 組員） | 沒有按鈕防彈跳，事件只用一個旗標保存，連續快速按鍵只會讀到最後一次 | log 中 `irq count` 偶爾跳號（如 4 → 6）即為此現象；對狀態機無害。改進：加 20 ms 防彈跳或事件佇列 |
| L6 | `CYCLE_CNT`、`BYTE_CNT` | 32 bit，超過 4 GB 或約 86 秒（50 MHz）會溢位 | 本專案最大 50 MB；`total_bytes` 在 driver 用 64 bit 另外計算 |
