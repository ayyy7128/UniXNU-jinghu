#!/usr/bin/env python3
r"""
Build Xiaomi Pad 7 Ultra (jinghu / XRING O1) Project Silicium UEFI v82 with macOS 27 DEFAULT AUTO-BOOT:
  - Source baseline : /home/ayyy/silicium_o1_release_v021 (NEVER modified!)
  - Isolated work   : /home/ayyy/silicium_jinghu_v82_macos
  - UniXNU sources  : /home/ayyy/jinghu_macos/UniXNU (UniXNUPkg + DarwinBootPkg)
  - Output image    : F:\WOA\jinghu_macos\out\Mu-jinghu-v82-macos.img (4,202,496 B)
  - Output FD       : F:\WOA\jinghu_macos\out\SILICIUM_UEFI-jinghu-v82-macos.fd (4,194,304 B)
  - Output EFIs     : F:\WOA\jinghu_macos\out\{UniXNU,DarwinBoot,BdsDxe,O1AcpiDxe}-jinghu-v82-macos.efi

Changes from v81:
  - Default selected boot item changed from [1] WINDOWS 11 ARM64 to [5] MACOS 27 (UNIXNU) (Selected = 4U).
  - Auto-boot countdown footer changed to "AUTO BOOT MACOS 27 IN %uS..." (5 seconds).
  - Auto-boot expiry launches UniXNU.efi with O1_SKIP_WIN_MACOS_MAG (0x4F314D41434F5331) + EfiBootManagerConnectAll().
  - Preserves 100% of multi-boot menu items: Windows 11, Android HyperOS, Android Recovery, Linux, macOS 27, Power Off.
"""
import base64
import hashlib
import subprocess
import sys
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8", errors="replace")

OUT_DIR = Path(r"F:\WOA\jinghu_macos\out")
OUT_DIR.mkdir(parents=True, exist_ok=True)

WSL_BUILD_SCRIPT = r"""#!/usr/bin/env bash
set -euo pipefail

SRC_TREE="/home/ayyy/silicium_o1_release_v021"
WORK="/home/ayyy/silicium_jinghu_v82_macos"
UNIXNU="/home/ayyy/jinghu_macos/UniXNU"
OUT="/mnt/f/WOA/jinghu_macos/out"

if [ ! -d "$SRC_TREE/Mu_Basecore" ]; then
  echo "FATAL: Missing baseline WSL tree $SRC_TREE" >&2
  exit 1
fi
if [ ! -f "$UNIXNU/package/UniXNUPkg/Application/UniXNU/UniXNU.inf" ] || \
   [ ! -f "$UNIXNU/drivers/DarwinBoot/DarwinBootPkg/Driver/DarwinBoot.inf" ]; then
  echo "FATAL: Missing UniXNUPkg or DarwinBootPkg under $UNIXNU" >&2
  exit 1
fi

echo "[1/5] Preparing isolated WSL build tree $WORK from $SRC_TREE..."
rm -rf "$WORK"
mkdir -p "$WORK"
rsync -a --exclude='Build/' --exclude='.git/' "$SRC_TREE/" "$WORK/"

echo "[2/5] Patching O1Pkg + jinghuPkg for UniXNU + DarwinBoot + macOS 27 DEFAULT AUTO-BOOT..."
python3 - <<'PY'
from pathlib import Path

root = Path('/home/ayyy/silicium_jinghu_v82_macos')

# 1. O1Pkg.dec: add gUniXNUAppFileGuid (matches UniXNU.inf FILE_GUID)
dec = root / 'Silicon/Xring/O1Pkg/O1Pkg.dec'
txt = dec.read_text(encoding='utf-8')
unixnu_guid = '  gUniXNUAppFileGuid             = { 0x9B665204, 0xA133, 0x47A2, { 0x93, 0x96, 0x9E, 0x2B, 0x37, 0x0A, 0x4E, 0x25 } }\n'
if 'gUniXNUAppFileGuid' not in txt:
    anchor = '  gO1LinuxBootFileGuid           = { 0x8B2E4D19, 0x5C73, 0x4A91, { 0xB6, 0x04, 0x3F, 0x9A, 0x2E, 0x1C, 0x7D, 0x02 } }\n'
    assert anchor in txt, 'O1Pkg.dec gO1LinuxBootFileGuid anchor missing'
    txt = txt.replace(anchor, anchor + unixnu_guid, 1)
    dec.write_text(txt, encoding='utf-8')
    print('[OK] O1Pkg.dec')

# 2. O1MultiBootMenuLib.inf: add gUniXNUAppFileGuid
minf = root / 'Silicon/Xring/O1Pkg/Library/O1MultiBootMenuLib/O1MultiBootMenuLib.inf'
txt = minf.read_text(encoding='utf-8')
if 'gUniXNUAppFileGuid' not in txt:
    anchor = '  gO1LinuxBootFileGuid\n'
    assert anchor in txt, 'O1MultiBootMenuLib.inf anchor missing'
    txt = txt.replace(anchor, anchor + '  gUniXNUAppFileGuid\n', 1)
    minf.write_text(txt, encoding='utf-8')
    print('[OK] O1MultiBootMenuLib.inf')

# 3. O1MultiBootMenuLib.c: 6-item menu with [5] MACOS 27 (UNIXNU) as DEFAULT AUTO-BOOT + O1MACOS1 EBS guard
mc = root / 'Silicon/Xring/O1Pkg/Library/O1MultiBootMenuLib/O1MultiBootMenuLib.c'
txt = mc.read_text(encoding='utf-8')
if 'gUniXNUAppFileGuid' not in txt:
    assert 'extern EFI_GUID gO1LinuxBootFileGuid;\n' in txt
    txt = txt.replace(
        'extern EFI_GUID gO1LinuxBootFileGuid;\n',
        'extern EFI_GUID gO1LinuxBootFileGuid;\nextern EFI_GUID gUniXNUAppFileGuid;\n',
        1,
    )
    assert '#define MENU_ITEM_COUNT        5U\n' in txt
    txt = txt.replace('#define MENU_ITEM_COUNT        5U\n', '#define MENU_ITEM_COUNT        6U\n', 1)
    assert '#define O1_ANDROID_MODE_ADDR   0x100480018ULL\n' in txt
    txt = txt.replace(
        '#define O1_ANDROID_MODE_ADDR   0x100480018ULL\n',
        '#define O1_ANDROID_MODE_ADDR   0x100480018ULL\n'
        '#define O1_SKIP_WIN_EBS_ADDR   0x100480010ULL\n'
        '#define O1_SKIP_WIN_MACOS_MAG  0x4F314D41434F5331ULL\n',
        1,
    )
    old_items = '''  STATIC CONST CHAR8  *Items[MENU_ITEM_COUNT] = {
    "1. WINDOWS 11 ARM64 (ESP)",
    "2. ANDROID HYPEROS (AUTO SLOT)",
    "3. ANDROID RECOVERY",
    "4. LINUX",
    "5. POWER OFF"
  };'''
    new_items = '''  STATIC CONST CHAR8  *Items[MENU_ITEM_COUNT] = {
    "1. WINDOWS 11 ARM64 (ESP)",
    "2. ANDROID HYPEROS (AUTO SLOT)",
    "3. ANDROID RECOVERY",
    "4. LINUX",
    "5. MACOS 27 (UNIXNU)",
    "6. POWER OFF"
  };'''
    assert old_items in txt, 'O1MultiBootMenuLib.c Items anchor missing'
    txt = txt.replace(old_items, new_items, 1)

    old_geom = '''  ItemsTop  = (CardH * 21U) / 100U;
  FootOff   = CardH - (CardH * 10U) / 100U;
  ItemH     = (CardH * 11U) / 100U;
  if (ItemH < 8U * Scale + 20U) {
    ItemH = 8U * Scale + 20U;
  }
  ItemGap   = (CardH * 2U) / 100U;'''
    new_geom = '''  ItemsTop  = (CardH * 19U) / 100U;
  FootOff   = CardH - (CardH * 9U) / 100U;
  ItemH     = (CardH * 9U) / 100U;
  if (ItemH < 8U * Scale + 16U) {
    ItemH = 8U * Scale + 16U;
  }
  ItemGap   = (CardH * 15U) / 1000U;'''
    assert old_geom in txt, 'O1MultiBootMenuLib.c geometry anchor missing'
    txt = txt.replace(old_geom, new_geom, 1)

    old_footer = '    AsciiSPrint (Line, sizeof (Line), "AUTO BOOT WINDOWS 11 IN %uS...", (UINT32)RemainSec);'
    new_footer = '    AsciiSPrint (Line, sizeof (Line), "AUTO BOOT MACOS 27 IN %uS...", (UINT32)RemainSec);'
    assert old_footer in txt, 'O1MultiBootMenuLib.c footer anchor missing'
    txt = txt.replace(old_footer, new_footer, 1)

    old_selected_init = '  UINTN                         Selected     = 0U;'
    new_selected_init = '  UINTN                         Selected     = 4U;'
    assert old_selected_init in txt, 'O1MultiBootMenuLib.c Selected init anchor missing'
    txt = txt.replace(old_selected_init, new_selected_init, 1)

    assert "if ((Key.UnicodeChar >= L'1') && (Key.UnicodeChar <= L'5'))" in txt
    txt = txt.replace(
        "if ((Key.UnicodeChar >= L'1') && (Key.UnicodeChar <= L'5'))",
        "if ((Key.UnicodeChar >= L'1') && (Key.UnicodeChar <= L'6'))",
        1,
    )

    old_sel4 = '''        } else if (Selected == 4) {
          DrawMenuScreen (Gop, Selected, FALSE, 0, "SHUTTING DOWN...");'''
    new_sel45 = '''        } else if (Selected == 4) {
          DrawMenuScreen (Gop, Selected, FALSE, 0, "LOADING MACOS 27 (UNIXNU)...");
          FeedWatchdog ();
          gBS->Stall (150000);
          *(volatile UINT64 *)(UINTN)O1_SKIP_WIN_EBS_ADDR = O1_SKIP_WIN_MACOS_MAG;
          /* Connect O1UfsDxe -> DiskIoDxe -> PartitionDxe -> FatDxe so ESP SimpleFileSystem is mounted */
          EfiBootManagerConnectAll ();
          FeedWatchdog ();
          (VOID)LaunchFvApplication (&gUniXNUAppFileGuid);
          /* Returned from UniXNU: restore normal Windows EBS path */
          *(volatile UINT64 *)(UINTN)O1_SKIP_WIN_EBS_ADDR = 0ULL;
          AutoActive = FALSE;
          ClearedBg  = FALSE;
          NeedRedraw = TRUE;
          continue;
        } else if (Selected == 5) {
          DrawMenuScreen (Gop, Selected, FALSE, 0, "SHUTTING DOWN...");'''
    assert old_sel4 in txt, 'O1MultiBootMenuLib.c Selected==4 anchor missing'
    txt = txt.replace(old_sel4, new_sel45, 1)

    old_timeout = '''      } else {
        /* Countdown expired -> default boot Windows 11 */
        DrawMenuScreen (Gop, 0, FALSE, 0, "BOOTING WINDOWS 11 ARM64...");
        gBS->Stall (150000);
        FillRect (Gop, 0, 0, Gop->Mode->Info->HorizontalResolution, Gop->Mode->Info->VerticalResolution, MakeRgb (0, 0, 0));
        (VOID)DisplayBootGraphic (BG_SYSTEM_LOGO);
        return;
      }'''
    new_timeout = '''      } else {
        /* Countdown expired -> default boot macOS 27 (UniXNU) */
        DrawMenuScreen (Gop, 4, FALSE, 0, "LOADING MACOS 27 (UNIXNU)...");
        FeedWatchdog ();
        gBS->Stall (150000);
        *(volatile UINT64 *)(UINTN)O1_SKIP_WIN_EBS_ADDR = O1_SKIP_WIN_MACOS_MAG;
        EfiBootManagerConnectAll ();
        FeedWatchdog ();
        (VOID)LaunchFvApplication (&gUniXNUAppFileGuid);
        /* Returned from UniXNU: restore normal Windows EBS path and stay in menu */
        *(volatile UINT64 *)(UINTN)O1_SKIP_WIN_EBS_ADDR = 0ULL;
        AutoActive = FALSE;
        ClearedBg  = FALSE;
        NeedRedraw = TRUE;
        continue;
      }'''
    assert old_timeout in txt, 'O1MultiBootMenuLib.c timeout anchor missing'
    txt = txt.replace(old_timeout, new_timeout, 1)

    mc.write_text(txt, encoding='utf-8')
    print('[OK] O1MultiBootMenuLib.c (6 items + MACOS 27 DEFAULT AUTO-BOOT)')

# 4. O1AcpiDxe.c: treat both O1ANDROI and O1MACOS1 as skip-Windows-EBS
acpi = root / 'Silicon/Xring/O1Pkg/Drivers/O1AcpiDxe/O1AcpiDxe.c'
txt = acpi.read_text(encoding='utf-8')
old_a1 = '  if (*(volatile UINT64 *)(UINTN)0x100480010ULL == 0x4F31414E44524F49ULL) {'
new_a1 = '  if (*(volatile UINT64 *)(UINTN)0x100480010ULL == 0x4F31414E44524F49ULL || *(volatile UINT64 *)(UINTN)0x100480010ULL == 0x4F314D41434F5331ULL) {'
cnt = txt.count(old_a1)
assert cnt == 2, f'Expected 2 O1AcpiDxe magic checks, got {cnt}'
txt = txt.replace(old_a1, new_a1)
acpi.write_text(txt, encoding='utf-8')
print('[OK] O1AcpiDxe.c (O1ANDROI | O1MACOS1 skip Windows EBS & ReadyToBoot)')

# 5. O1UfsDxe.c: skip WindowsControllerHandoff for both O1ANDROI and O1MACOS1
ufs = root / 'Silicon/Xring/O1Pkg/Drivers/O1UfsDxe/O1UfsDxe.c'
txt = ufs.read_text(encoding='utf-8')
old_u1 = '  if (*(volatile UINT64 *)(UINTN)0x100480010ULL != 0x4F31414E44524F49ULL) {'
new_u1 = '  if (*(volatile UINT64 *)(UINTN)0x100480010ULL != 0x4F31414E44524F49ULL && *(volatile UINT64 *)(UINTN)0x100480010ULL != 0x4F314D41434F5331ULL) {'
assert old_u1 in txt, 'O1UfsDxe.c magic check missing'
txt = txt.replace(old_u1, new_u1, 1)
ufs.write_text(txt, encoding='utf-8')
print('[OK] O1UfsDxe.c (preserve ABL UFS state for O1MACOS1)')

# 6. jinghu.dsc: add UniXNULib + DarwinBoot.inf + UniXNU.inf
dsc = root / 'Platforms/Xiaomi/jinghuPkg/jinghu.dsc'
txt = dsc.read_text(encoding='utf-8')
if 'UniXNULib' not in txt:
    anchor = '  PlatformBootOptionsLib|O1Pkg/Library/O1BootOptionsLib/O1BootOptionsLib.inf\n'
    assert anchor in txt, 'jinghu.dsc LibraryClasses anchor missing'
    txt = txt.replace(
        anchor,
        anchor + '  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf\n',
        1,
    )
if 'DarwinBoot.inf' not in txt:
    anchor = '  O1Pkg/Applications/O1LinuxBoot/O1LinuxBoot.inf'
    assert anchor in txt, 'jinghu.dsc Components anchor missing'
    txt = txt.replace(
        anchor,
        anchor + '\n  DarwinBootPkg/Driver/DarwinBoot.inf\n  UniXNUPkg/Application/UniXNU/UniXNU.inf',
        1,
    )
dsc.write_text(txt, encoding='utf-8')
print('[OK] jinghu.dsc')

# 7. Include/Extra.inc: embed DarwinBoot.inf (UEFI_DRIVER) + UniXNU.inf (UEFI_APPLICATION)
extra = root / 'Platforms/Xiaomi/jinghuPkg/Include/Extra.inc'
txt = extra.read_text(encoding='utf-8')
if 'DarwinBoot.inf' not in txt:
    anchor = '  INF MdeModulePkg/Universal/SetupBrowserDxe/SetupBrowserDxe.inf\n'
    assert anchor in txt, 'Extra.inc drivers anchor missing'
    txt = txt.replace(
        anchor,
        anchor + '  INF DarwinBootPkg/Driver/DarwinBoot.inf\n',
        1,
    )
if 'UniXNU.inf' not in txt:
    anchor = '  INF O1Pkg/Applications/O1LinuxBoot/O1LinuxBoot.inf\n'
    assert anchor in txt, 'Extra.inc apps anchor missing'
    txt = txt.replace(
        anchor,
        anchor + '  INF UniXNUPkg/Application/UniXNU/UniXNU.inf\n',
        1,
    )
extra.write_text(txt, encoding='utf-8')
print('[OK] Include/Extra.inc')
PY

echo "[3/5] Building jinghuPkg UEFI v82-macos with CLANGDWARF..."
cd "$WORK"
export WORKSPACE="$WORK"
export EDK_TOOLS_PATH="$WORKSPACE/Mu_Basecore/BaseTools"
export PACKAGES_PATH="$WORKSPACE:$WORKSPACE/Mu_Basecore:$WORKSPACE/Silicon/Xring:$WORKSPACE/Silicon/Silicium:$WORKSPACE/Common/Mu:$WORKSPACE/Common/Mu_OEM_Sample:$WORKSPACE/Platforms:$WORKSPACE/Platforms/Xiaomi:$UNIXNU/package:$UNIXNU/drivers/DarwinBoot"
export PATH="$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/c/bin:$PATH"
export PYTHON_COMMAND=python3
export CLANG_BIN=/usr/bin/
export CLANG_HOST_BIN=/usr/bin/

build -p Platforms/Xiaomi/jinghuPkg/jinghu.dsc -a AARCH64 -t CLANGDWARF -b DEBUG \
  -D ENABLE_SECUREBOOT=0 -D FD_BASE=0x100000000 -D FD_SIZE=0x400000 -D FD_BLOCKS=0x400 \
  2>&1 | tee /tmp/jinghu_build_v82_macos.log | tail -60

echo "[4/5] Packing Mu-jinghu-v82-macos.img..."
FD="$WORK/Build/jinghuPkg/DEBUG_CLANGDWARF/FV/SILICIUM_UEFI.fd"
UNI_EFI="$WORK/Build/jinghuPkg/DEBUG_CLANGDWARF/AARCH64/UniXNU.efi"
DB_EFI="$WORK/Build/jinghuPkg/DEBUG_CLANGDWARF/AARCH64/DarwinBoot.efi"
BDS_EFI="$WORK/Build/jinghuPkg/DEBUG_CLANGDWARF/AARCH64/BdsDxe.efi"
ACPI_EFI="$WORK/Build/jinghuPkg/DEBUG_CLANGDWARF/AARCH64/O1AcpiDxe.efi"
KERNEL="/tmp/jinghu_v82_macos_kernel"
IMG="/tmp/Mu-jinghu-v82-macos.img"

for f in "$FD" "$UNI_EFI" "$DB_EFI" "$BDS_EFI" "$ACPI_EFI"; do
  test -f "$f"
done

cat BootShim/BootShim.bin "$FD" > "$KERNEL"
python3 Resources/Scripts/mkbootimg.py --kernel "$KERNEL" -o "$IMG" --header_version 4
python3 - "$KERNEL" "$IMG" <<'PY'
import os, sys
kernel, image = sys.argv[1], sys.argv[2]
ks = os.path.getsize(kernel)
size = 4096 + ((ks + 4095) // 4096) * 4096
with open(image, "r+b") as f:
    f.truncate(size)
print(f"kernel={ks} image={os.path.getsize(image)} target={size}")
PY

echo "[5/5] Copying artifacts to $OUT..."
mkdir -p "$OUT"
cp -f "$IMG" "$OUT/Mu-jinghu-v82-macos.img"
cp -f "$FD" "$OUT/SILICIUM_UEFI-jinghu-v82-macos.fd"
cp -f "$UNI_EFI" "$OUT/UniXNU-jinghu-v82-macos.efi"
cp -f "$DB_EFI" "$OUT/DarwinBoot-jinghu-v82-macos.efi"
cp -f "$BDS_EFI" "$OUT/BdsDxe-jinghu-v82-macos.efi"
cp -f "$ACPI_EFI" "$OUT/O1AcpiDxe-jinghu-v82-macos.efi"
sha256sum "$OUT/Mu-jinghu-v82-macos.img" "$OUT/SILICIUM_UEFI-jinghu-v82-macos.fd" \
          "$OUT/UniXNU-jinghu-v82-macos.efi" "$OUT/DarwinBoot-jinghu-v82-macos.efi"
"""


def main() -> None:
    b64 = base64.b64encode(WSL_BUILD_SCRIPT.replace("\r", "").encode("utf-8")).decode("ascii")
    p = subprocess.run(["wsl", "-d", "Ubuntu", "--", "bash", "-c", f"echo {b64} | base64 -d | bash"])
    if p.returncode != 0:
        raise SystemExit(p.returncode)

    img = OUT_DIR / "Mu-jinghu-v82-macos.img"
    fd = OUT_DIR / "SILICIUM_UEFI-jinghu-v82-macos.fd"
    uni = OUT_DIR / "UniXNU-jinghu-v82-macos.efi"
    db = OUT_DIR / "DarwinBoot-jinghu-v82-macos.efi"
    bds = OUT_DIR / "BdsDxe-jinghu-v82-macos.efi"

    assert img.is_file() and img.stat().st_size == 4202496, f"Bad img size: {img.stat().st_size if img.exists() else 'missing'}"
    assert fd.is_file() and fd.stat().st_size == 4194304, f"Bad fd size: {fd.stat().st_size if fd.exists() else 'missing'}"

    bds_bytes = bds.read_bytes()
    for tok in (
        b"5. MACOS 27 (UNIXNU)",
        b"LOADING MACOS 27 (UNIXNU)...",
        b"AUTO BOOT MACOS 27 IN %uS...",
        b"6. POWER OFF",
        b"1. WINDOWS 11 ARM64 (ESP)",
    ):
        assert tok in bds_bytes, f"Missing menu token {tok!r} in BdsDxe!"
    assert b"AUTO BOOT WINDOWS 11 IN %uS..." not in bds_bytes, "Stale Windows auto-boot string still in BdsDxe!"

    for f in (img, fd, uni, db, bds):
        sha = hashlib.sha256(f.read_bytes()).hexdigest()
        print(f"[VERIFIED] {f.name} ({f.stat().st_size} B) sha256={sha}")
    print("[VERIFIED] Mu-jinghu-v82-macos.img built with macOS 27 DEFAULT AUTO-BOOT!")


if __name__ == "__main__":
    main()
