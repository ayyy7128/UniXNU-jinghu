#!/system/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Xiaomi Pad 7 Ultra (jinghu) / XRING O1 — 安卓端一键修复 unixnu.toml 黏连脚本
#
# 适用症状：
#   从 v1.0.1 ~ v1.0.6 在 macOS 内 OTA 升级后，重启卡在
#   "UniXNU Version 0.1.0 | built-in configuration" 菜单无法进 macOS。
#
# 用法（任选其一，需要 Root 权限）：
#   1. MT 管理器：点击本脚本 ->「执行」-> 勾选「Root 权限」
#   2. Termux / 安卓终端：su -c 'sh /sdcard/Download/fix_unixnu_toml_android.sh'
#   3. 电脑 ADB：adb push fix_unixnu_toml_android.sh /data/local/tmp/ && adb shell su -c 'sh /data/local/tmp/fix_unixnu_toml_android.sh'

set -u

# 1. 自动提权到 Root
if [ "$(id -u)" != "0" ]; then
    echo "[*] 当前非 Root，尝试自动提权..."
    if command -v su >/dev/null 2>&1; then
        exec su -c "sh \"$0\""
    else
        echo "[!] 错误：未检测到 su，请在 Root 环境下运行（例如 MT 管理器勾选 Root 执行）！"
        exit 1
    fi
fi

echo "=================================================="
echo "  UniXNU unixnu.toml 安卓端一键无损修复工具"
echo "=================================================="

# 2. 定位 ESP 分区
ESP_DEV=""
for cand in \
    /dev/block/by-name/esp \
    /dev/block/bootdevice/by-name/esp \
    /dev/block/platform/*/by-name/esp; do
    if [ -e "$cand" ]; then
        ESP_DEV="$cand"
        break
    fi
done

if [ -z "$ESP_DEV" ]; then
    echo "[!] 错误：未找到 esp 分区（/dev/block/by-name/esp 不存在）！"
    exit 1
fi
echo "[1/5] 已定位 ESP 分区：$ESP_DEV"

# 3. 挂载 ESP 到临时目录（退出时自动同步并卸载）
MNT="/data/local/tmp/fix_unixnu_esp_$$"
TMP_DIR="/data/local/tmp/fix_unixnu_work_$$"
MOUNTED=0

cleanup() {
    sync 2>/dev/null || true
    if [ "$MOUNTED" = "1" ]; then
        umount "$MNT" 2>/dev/null || umount -l "$MNT" 2>/dev/null || true
    fi
    rmdir "$MNT" 2>/dev/null || true
    rm -rf "$TMP_DIR" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

mkdir -p "$MNT" "$TMP_DIR" || {
    echo "[!] 错误：无法创建临时目录 $MNT"
    exit 1
}

if mount -t vfat -o rw "$ESP_DEV" "$MNT" 2>/dev/null || mount -o rw "$ESP_DEV" "$MNT" 2>/dev/null; then
    MOUNTED=1
    echo "[2/5] 已挂载 ESP -> $MNT"
else
    echo "[!] 错误：挂载 ESP 分区失败（请确认 KernelSU/Magisk 已授权 Root 且无其他程序独占占用）！"
    exit 1
fi

# 4. 查找 unixnu.toml
TOML=""
for rel in \
    "EFI/UniXNU/unixnu.toml" \
    "efi/unixnu/unixnu.toml" \
    "EFI/UNIXNU/unixnu.toml"; do
    if [ -f "$MNT/$rel" ]; then
        TOML="$MNT/$rel"
        break
    fi
done

if [ -z "$TOML" ]; then
    TOML="$(find "$MNT" -maxdepth 4 -iname unixnu.toml 2>/dev/null | head -n 1)"
fi

if [ -z "$TOML" ] || [ ! -f "$TOML" ]; then
    echo "[!] 错误：ESP 分区内未找到 unixnu.toml！"
    exit 1
fi
echo "[3/5] 已找到配置文件：$TOML"

# 校验是否为合法 UniXNU 配置
if ! grep -q '^first_lba' "$TOML" || ! grep -q '^last_lba' "$TOML"; then
    echo "[!] 安全拦截：unixnu.toml 缺少 [storage] LBA 信息，拒绝修改！"
    exit 1
fi

# 备份原文件（临时回滚用 + 额外存一份到 /sdcard/Download 方便排查）
BAK_TMP="$TMP_DIR/unixnu.toml.orig"
cp -f "$TOML" "$BAK_TMP" || {
    echo "[!] 错误：备份原文件失败！"
    exit 1
}
if [ -d /sdcard/Download ]; then
    cp -f "$TOML" "/sdcard/Download/unixnu.toml.bak.$(date +%Y%m%d_%H%M%S)" 2>/dev/null || true
fi

# 5. 检测问题并执行无损修复
HAS_GLUE=0
HAS_CR=0
if grep -q '."\[\[entry\]\]' "$BAK_TMP" || grep -q '[^[:space:]]\[\[entry\]\]' "$BAK_TMP"; then
    HAS_GLUE=1
fi
if tr -cd '\r' < "$BAK_TMP" | wc -c | grep -qv '^[[:space:]]*0$'; then
    HAS_CR=1
fi

if [ "$HAS_GLUE" = "0" ] && [ "$HAS_CR" = "0" ]; then
    echo "[4/5] 检测结果：unixnu.toml 未发现 [[entry]] 黏连或 CRLF 换行问题，无需修改。"
    echo "      以下为当前 [[entry]] 条目："
    grep -n -E '^\[\[entry\]\]|^id[[:space:]]*=|^title[[:space:]]*=' "$TOML"
    echo "=================================================="
    echo "  无需改动，已安全卸载 ESP。"
    echo "=================================================="
    exit 0
fi

echo "[4/5] 检测到异常（黏连=${HAS_GLUE}, CRLF=${HAS_CR}），正在无损修复..."

FIXED="$TMP_DIR/unixnu.toml.fixed"
# 去掉可能残留的 CR，再把任意非行首黏连的 [[entry]] 拆回独立新行
tr -d '\r' < "$BAK_TMP" | sed 's/\([^[:space:]]\)\[\[entry\]\]/\1\
[[entry]]/g' > "$FIXED"

# 写前强校验
if [ ! -s "$FIXED" ]; then
    echo "[!] 校验失败：修复结果为空，已中止且未改动 ESP！"
    exit 1
fi
if ! grep -q '^first_lba' "$FIXED" || ! grep -q '^last_lba' "$FIXED" || ! grep -q '^id[[:space:]]*=[[:space:]]*"xnu"' "$FIXED"; then
    echo "[!] 校验失败：修复后缺少关键字段，已中止且未改动 ESP！"
    exit 1
fi
if grep -q '[^[:space:]]\[\[entry\]\]' "$FIXED"; then
    echo "[!] 校验失败：仍存在未拆开的 [[entry]] 黏连，已中止且未改动 ESP！"
    exit 1
fi

# 写回 ESP 并回读核验
if ! cp -f "$FIXED" "$TOML"; then
    cp -f "$BAK_TMP" "$TOML" 2>/dev/null || true
    echo "[!] 写入 ESP 失败，已自动回滚原文件！"
    exit 1
fi
sync

if ! cmp -s "$FIXED" "$TOML" 2>/dev/null; then
    # 某些精简环境没有 cmp 时用 grep 兜底校验
    if grep -q '[^[:space:]]\[\[entry\]\]' "$TOML" || ! grep -q '^first_lba' "$TOML"; then
        cp -f "$BAK_TMP" "$TOML" 2>/dev/null || true
        sync
        echo "[!] 回读校验失败，已自动回滚原文件！"
        exit 1
    fi
fi

echo "[5/5] 修复并回读校验通过！当前引导条目："
grep -n -E '^\[\[entry\]\]|^id[[:space:]]*=|^title[[:space:]]*=' "$TOML"
echo "=================================================="
echo "  ✓ 修复成功！原文件已备份至 /sdcard/Download/"
echo "  现在直接重启切回 macOS 即可进入最新版本！"
echo "=================================================="
exit 0
