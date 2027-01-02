#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Xiaomi Pad 7 Ultra (jinghu) macOS 27.3 v1.0.8+ — 一键无损补全储存空间脚本
#
# 原理：
#   v1.0.8+ 内核开机时已自动将 SHNGDATA 零迁移无损扩容至整块 linux 分区（扣除前 20 GiB 系统槽）。
#   本脚本仅在线将上层 APFS 容器拉满至底层虚拟盘全部容量，零丢数据、无需重启。
#
# 用法（在 macOS 终端中运行）：
#   bash expand_macos_storage.sh
#   （或者直接把本文件拖进终端窗口，在前面加上 "bash " 回车即可）

set -u

echo "============================================================"
echo "  Xiaomi Pad 7 Ultra (jinghu) macOS v1.0.8+ 一键补全储存空间"
echo "============================================================"

# 0. 确认运行在 macOS
if [ "$(uname -s)" != "Darwin" ]; then
    echo "[!] 错误：本脚本请在平板的 macOS 终端内运行，不要在安卓/Windows 下运行！"
    exit 1
fi

# 1. 自动识别 /System/Volumes/Data 所属的 APFS 容器与底层物理盘
echo "[1/4] 正在检测 /System/Volumes/Data 对应的 APFS 容器与底层磁盘..."

DATA_MOUNT="/System/Volumes/Data"
if [ ! -d "$DATA_MOUNT" ]; then
    DATA_MOUNT="/"
fi

INFO_DATA="$(diskutil info "$DATA_MOUNT" 2>/dev/null || true)"
CONTAINER_DISK="$(printf '%s\n' "$INFO_DATA" | awk -F': *' '/Part of Whole/{print $2; exit}' | tr -d '[:space:]')"
if [ -z "$CONTAINER_DISK" ]; then
    echo "[!] 错误：未能自动识别 $DATA_MOUNT 所属的 APFS 容器！"
    echo "    请手动运行 diskutil list 查看后反馈。"
    exit 1
fi

APFS_INFO="$(diskutil apfs list "$CONTAINER_DISK" 2>/dev/null || true)"
PHYS_STORE="$(printf '%s\n' "$APFS_INFO" | awk '/APFS Physical Store Disk:/{print $NF; exit}' | tr -d '[:space:]')"
if [ -z "$PHYS_STORE" ]; then
    # 兼容其他 diskutil 输出格式
    PHYS_STORE="$(printf '%s\n' "$INFO_DATA" | awk -F': *' '/APFS Physical Store/{print $2; exit}' | tr -d '[:space:]')"
fi

PHYS_WHOLE=""
if [ -n "$PHYS_STORE" ]; then
    PHYS_WHOLE="$(diskutil info "$PHYS_STORE" 2>/dev/null | awk -F': *' '/Part of Whole/{print $2; exit}' | tr -d '[:space:]')"
fi

FORCE=0
if [ "${1:-}" = "--force" ] || [ "${1:-}" = "-f" ]; then
    FORCE=1
fi

extract_bytes() {
    # 从 "Disk Size: 212.6 GB (212550549504 Bytes) ..." 提取括号里的字节数
    printf '%s\n' "$1" | awk -F'[()]' '/(Disk Size|Container Total Space|Total Size):/{
        for (i=2; i<=NF; i+=2) {
            if ($i ~ /Bytes/) {
                gsub(/[^0-9]/, "", $i);
                print $i;
                exit;
            }
        }
    }'
}

extract_cont_total_bytes() {
    # 仅匹配 APFS 卷/容器真实的 Container Total Space（避免误读整盘合成后的 Disk Size）
    printf '%s\n' "$1" | awk -F'[()]' '/Container Total Space:/{
        for (i=2; i<=NF; i+=2) {
            if ($i ~ /Bytes/) {
                gsub(/[^0-9]/, "", $i);
                print $i;
                exit;
            }
        }
    }'
}

extract_apfs_ceiling_bytes() {
    # 从 diskutil apfs list 的 "Size (Capacity Ceiling): 68719476736 B (68.7 GB)" 提取字节数
    printf '%s\n' "$1" | awk '/Capacity Ceiling/{
        for (i=1; i<=NF; i++) {
            if ($i ~ /^[0-9]+$/ && $(i+1) == "B") {
                print $i;
                exit;
            }
        }
    }'
}

get_df_bytes() {
    df -k "$1" 2>/dev/null | awk 'NR==2 && $2 ~ /^[0-9]+$/ { printf "%.0f\n", $2 * 1024.0 }'
}

INFO_CONT="$(diskutil info "$CONTAINER_DISK" 2>/dev/null || true)"
VOL_CONT_BYTES="$(extract_cont_total_bytes "$INFO_DATA")"
APFS_CEIL_BYTES="$(extract_apfs_ceiling_bytes "$APFS_INFO")"
DF_BYTES="$(get_df_bytes "$DATA_MOUNT")"

# 优先取真实 APFS 挂载容量与容器上限的最小值，绝不被 diskutil info 合成容器的 "Disk Size" 误导
CONT_BYTES=""
for cand in "$DF_BYTES" "$VOL_CONT_BYTES" "$APFS_CEIL_BYTES"; do
    if [ -n "$cand" ] && [ "$cand" -gt 0 ] 2>/dev/null; then
        if [ -z "$CONT_BYTES" ] || [ "$cand" -lt "$CONT_BYTES" ]; then
            CONT_BYTES="$cand"
        fi
    fi
done
if [ -z "$CONT_BYTES" ]; then
    CONT_BYTES="$(extract_bytes "$INFO_CONT")"
fi

WHOLE_BYTES=""
if [ -n "$PHYS_WHOLE" ]; then
    INFO_WHOLE="$(diskutil info "$PHYS_WHOLE" 2>/dev/null || true)"
    WHOLE_BYTES="$(extract_bytes "$INFO_WHOLE")"
fi

to_gib() {
    awk -v b="$1" 'BEGIN { printf "%.2f GiB (%.1f GB)", b/1073741824.0, b/1000000000.0 }'
}

echo "  • 数据卷挂载点 ：${DATA_MOUNT}"
echo "  • APFS 容器盘符：/dev/${CONTAINER_DISK}"
[ -n "${PHYS_STORE}" ] && echo "  • 底层 APFS 分区：/dev/${PHYS_STORE}（所属整盘 /dev/${PHYS_WHOLE}）"
if [ -n "$CONT_BYTES" ]; then
    echo "  • 当前可用容器容量：$(to_gib "$CONT_BYTES")"
fi
if [ -n "$WHOLE_BYTES" ]; then
    echo "  • 底层磁盘总容量  ：$(to_gib "$WHOLE_BYTES")"
fi

# 2. 判断是否存在可补全的未分配空间
if [ "$FORCE" = "0" ] && [ -n "$CONT_BYTES" ] && [ -n "$WHOLE_BYTES" ]; then
    DELTA=$((WHOLE_BYTES - CONT_BYTES))
    # 预留 512 MiB 容差（GPT/分区对齐开销）
    if [ "$DELTA" -le 536870912 ]; then
        echo ""
        if [ "$WHOLE_BYTES" -le 70000000000 ]; then
            echo "[!] 检测到底层虚拟盘目前仍为约 64 GiB，暂时没有可补全的剩余空间。"
            echo "    常见原因有二："
            echo "    1) 尚未重启进入 v1.0.8+ 内核（请先确认已通过 JinghuStatus 更新并重启）；"
            echo "    2) 当初分给 macOS（linux 分区）的总容量 ≤ 85 GiB（前 20 GiB 固定为只读系统，"
            echo "       原本数据盘已占 64 GiB，剩余不足 1 GiB 故无可扩空间）。"
        else
            echo "✓ 你的 APFS 容器已经用满底层全部空间（$(to_gib "$CONT_BYTES")），无需重复扩容！"
            echo "  （若 df -h 显示仍小于底层磁盘容量，可加 --force 强制执行扩容）"
        fi
        echo ""
        echo "当前磁盘使用情况："
        df -h "$DATA_MOUNT"
        exit 0
    fi
    echo "  • 预计新增空间    ：+$(to_gib "$DELTA")"
fi

# 3. 提权并执行在线无损扩容
echo ""
echo "[2/4] 准备执行在线无损扩容（需要输入你的 macOS 开机登录密码，输入时不会显示字符）..."
if [ "$(id -u)" != "0" ]; then
    sudo -v || {
        echo "[!] 管理员密码验证失败，已取消操作。"
        exit 1
    }
    SUDO="sudo"
else
    SUDO=""
fi

echo ""
echo "扩容前状态："
df -h "$DATA_MOUNT"

BEFORE_DF="${DF_BYTES:-0}"
echo ""
echo "[3/4] 正在执行：$SUDO diskutil apfs resizeContainer $CONTAINER_DISK 0 ..."
RESIZE_OK=0
if $SUDO diskutil apfs resizeContainer "$CONTAINER_DISK" 0; then
    RESIZE_OK=1
fi

AFTER_DF="$(get_df_bytes "$DATA_MOUNT")"
if [ "$RESIZE_OK" = "0" ] || { [ -n "$AFTER_DF" ] && [ -n "$WHOLE_BYTES" ] && [ $((WHOLE_BYTES - AFTER_DF)) -gt 536870912 ] && [ "$AFTER_DF" -le "$BEFORE_DF" ]; }; then
    echo ""
    if [ -n "$PHYS_STORE" ] && [ "$PHYS_STORE" != "$CONTAINER_DISK" ]; then
        echo "[!] 正在尝试以底层 Physical Store (/dev/${PHYS_STORE}) 执行扩容..."
        if ! $SUDO diskutil apfs resizeContainer "$PHYS_STORE" 0; then
            echo "[!] 扩容未成功。请将上方完整报错截图反馈，并附带："
            echo "    diskutil list ${PHYS_WHOLE} && diskutil apfs list ${CONTAINER_DISK}"
            exit 1
        fi
    else
        echo "[!] 扩容未成功。请将上方完整报错截图反馈。"
        exit 1
    fi
fi

# 4. 扩容后核验
echo ""
echo "[4/4] 扩容完成！扩容后状态："
df -h "$DATA_MOUNT"

NEW_DF_BYTES="$(get_df_bytes "$DATA_MOUNT")"
if [ -n "$NEW_DF_BYTES" ]; then
    echo "  • 扩容后数据卷总容量：$(to_gib "$NEW_DF_BYTES")"
fi

echo "============================================================"
echo "  ✓ 储存空间补全成功！无需重启，数据 100% 完好保留。"
echo "============================================================"
exit 0
