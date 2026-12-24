#!/bin/bash
# 把 CRC32 PL driver（crc32pl）、量測程式（crc32bench）、PL 版狀態機（crc32-guard-fsm-pl）、device tree 加進 PetaLinux 專案並 build
# 用法：在本 repo 根目錄執行
#   ./scripts/add_to_petalinux.sh [PetaLinux 專案路徑] [新 hdf 所在目錄]
#   例：./scripts/add_to_petalinux.sh ~/crc32_pl_linux ~/hw_crc32   （專案不存在會自動建立）
set -e

REPO=$(cd "$(dirname "$0")/.." && pwd)
PROJ=${1:?請指定 PetaLinux 專案路徑}
HDF_DIR=${2:-}

# settings.sh 會把第 1 個參數當成安裝路徑，source 前先清空本腳本的參數
set --
source ~/petalinux/2018.3/settings.sh

# 專案不存在就建立新的（需要同時給 hdf 目錄）
if [ ! -d "$PROJ/project-spec" ]; then
    [ -n "$HDF_DIR" ] || { echo "新專案需要指定 hdf 目錄"; exit 1; }
    echo "== 建立新的 PetaLinux 專案：$PROJ =="
    mkdir -p "$(dirname "$PROJ")"
    (cd "$(dirname "$PROJ")" && petalinux-create -t project --template zynq -n "$(basename "$PROJ")")
fi
cd "$PROJ"

# 選用：WITH_SAMBA=1 會把 samba、dosfstools 加進 rootfs
#   寫進 user-rootfsconfig（註冊套件）與 rootfs_config（勾選），
#   接下來的 petalinux-config --oldconfig 會一起套用
if [ "${WITH_SAMBA:-0}" = "1" ]; then
    echo "== 加入 samba / dosfstools 到 rootfs =="
    UR=project-spec/meta-user/conf/user-rootfsconfig
    RC=project-spec/configs/rootfs_config
    touch "$UR"
    for pkg in samba dosfstools; do
        grep -qx "CONFIG_$pkg" "$UR" || echo "CONFIG_$pkg" >> "$UR"
        sed -i "/^# CONFIG_$pkg is not set/d" "$RC"
        grep -q "^CONFIG_$pkg=y" "$RC" || echo "CONFIG_$pkg=y" >> "$RC"
    done
    [ -n "$HDF_DIR" ] || petalinux-config --oldconfig
fi

if [ -n "$HDF_DIR" ]; then
    echo "== 匯入硬體描述：$HDF_DIR =="
    petalinux-config --get-hw-description="$HDF_DIR" --oldconfig
fi

MOD=project-spec/meta-user/recipes-modules/crc32pl
APP=project-spec/meta-user/recipes-apps/crc32bench
FSM=project-spec/meta-user/recipes-apps/crc32-guard-fsm-pl
GPIO=project-spec/meta-user/recipes-modules/crc32-gpio-ctrl
[ -d "$MOD" ] || petalinux-create -t modules --name crc32pl --enable
[ -d "$APP" ] || petalinux-create -t apps --template c --name crc32bench --enable
[ -d "$FSM" ] || petalinux-create -t apps --template c --name crc32-guard-fsm-pl --enable
# PS 組員的按鈕 / LED driver（專案裡還沒有才加；PS 組員的專案已經有就不動）
if [ ! -d "$GPIO" ] && ! ls project-spec/meta-user/recipes-modules | grep -qi "gpio"; then
    petalinux-create -t modules --name crc32-gpio-ctrl --enable
    cp "$REPO/sw/linux/ps_shared/crc32-gpio-ctrl.c" "$GPIO/files/crc32-gpio-ctrl.c"
fi

echo "== 複製原始碼 =="
cp "$REPO/sw/linux/driver/crc32_pl.c"       "$MOD/files/crc32pl.c"
cp "$REPO/sw/linux/driver/crc32_pl_ioctl.h" "$MOD/files/"
cp "$REPO/sw/linux/app/crc32bench.c"        "$APP/files/"
cp "$REPO/sw/linux/app/pl_crc32.h"          "$APP/files/"
cp "$REPO/sw/linux/driver/crc32_pl_ioctl.h" "$APP/files/"
cp "$REPO/sw/linux/app/crc32-guard-fsm-pl.c"  "$FSM/files/"
cp "$REPO/sw/linux/app/pl_test.sh"            "$FSM/files/"
if ! grep -q pl_test.sh "$FSM/crc32-guard-fsm-pl.bb"; then
    cat >> "$FSM/crc32-guard-fsm-pl.bb" <<'BB'
SRC_URI += "file://pl_test.sh"
do_install_append() {
    install -m 0755 ${WORKDIR}/pl_test.sh ${D}${bindir}/pl_test.sh
}
BB
fi
cp "$REPO/sw/linux/driver/crc32_pl_ioctl.h" "$FSM/files/"
grep -q crc32_pl_ioctl.h "$FSM/crc32-guard-fsm-pl.bb" || echo 'SRC_URI += "file://crc32_pl_ioctl.h"' >> "$FSM/crc32-guard-fsm-pl.bb"
grep -q crc32_pl_ioctl.h "$MOD/crc32pl.bb"    || echo 'SRC_URI += "file://crc32_pl_ioctl.h"' >> "$MOD/crc32pl.bb"
grep -q pl_crc32.h       "$APP/crc32bench.bb" || echo 'SRC_URI += "file://pl_crc32.h file://crc32_pl_ioctl.h"' >> "$APP/crc32bench.bb"

DTSI=project-spec/meta-user/recipes-bsp/device-tree/files/system-user.dtsi
if ! grep -q "crc32,btns-gpio" "$DTSI"; then
    echo "== 在 system-user.dtsi 加入按鈕 / LED 節點 =="
    cat "$REPO/sw/linux/petalinux/crc32-gpio-nodes.dtsi" >> "$DTSI"
fi
if ! grep -q "ego,crc32-axis" "$DTSI"; then
    echo "== 在 system-user.dtsi 末尾加入 CRC32 / DMA 節點（保留原有內容）=="
    cat "$REPO/sw/linux/petalinux/crc32-nodes.dtsi" >> "$DTSI"
fi

if [ "${WITH_SAMBA:-0}" = "1" ]; then
    grep -E "^CONFIG_(samba|dosfstools)=y" project-spec/configs/rootfs_config || \
        { echo "!! samba 沒有被勾選：請執行 petalinux-config -c rootfs → user packages 手動勾選"; exit 1; }
fi

echo "== petalinux-build =="
petalinux-build
petalinux-package --boot --fsbl images/linux/zynq_fsbl.elf --fpga images/linux/system.bit --u-boot --force

echo "== 自動產生的節點 =="
grep -B1 -A9 -E "crc32_axis_0|axi_dma_0:" components/plnx_workspace/device-tree/device-tree/pl.dtsi || \
    echo "!! pl.dtsi 找不到 crc32_axis_0，請改用 system-user.dtsi 裡註解掉的完整節點"
echo "== rootfs 內容檢查 =="
tar tzf images/linux/rootfs.tar.gz | grep -E "crc32pl.ko|bin/crc32bench|bin/crc32-guard-fsm-pl|bin/pl_test.sh|bin/smbd|sbin/smbd" || echo "!! rootfs 裡找不到 crc32pl.ko 或 crc32bench"
echo "完成：把 images/linux/BOOT.BIN、image.ub 複製到 SD 卡"
