#!/usr/bin/env python3
"""Cross-compile, patch, 16K ad-hoc sign, and pack macOS 27.3 Bluetooth userland
(BlueTool, QcaBTType0.dylib, and Type-0 patched arm64e bluetoothd) for Xiaomi Pad 7 Ultra
(jinghu / XRING O1 / MT6639) on Linux/WSL2.

Produces and stages:
  - /home/ayyy/jinghu_macos/out/runtime/bt-work/sbin/BlueTool      (0755, 16K signed + entitlements)
  - /home/ayyy/jinghu_macos/out/runtime/bt-work/sbin/bluetoothd    (0755, 16K signed + stock entitlements/DER)
  - /home/ayyy/jinghu_macos/out/runtime/bt-work/lib/QcaBTType0.dylib (0755, 16K signed)
  - F:\\WOA\\jinghu_macos\\out\\esp_stage\\EFI\\UniXNU\\Payloads\\kernel.macho.gpuaddon
  - F:\\WOA\\jinghu_macos\\out\\esp_stage\\EFI\\UniXNU\\Payloads\\kernel.macho.trustcache
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import zlib

QBT = Path("/home/ayyy/jinghu_macos/QcaBluetooth")
UNIXNU = Path("/home/ayyy/jinghu_macos/UniXNU")
SDK = Path("/home/ayyy/jinghu_macos/out/sdk/MacOSX26.1.sdk")
CLANG = Path("/opt/unixnu-linux/llvm/bin/clang")
TBIN = Path("/opt/unixnu-linux/CommandLineTools/usr/bin")
LD64 = TBIN / "ld"
LIPO = TBIN / "lipo"
STRIP = TBIN / "strip"
OTOOL = TBIN / "otool"
NM_BIN = TBIN / "nm"
LLD = Path("/home/ayyy/llvm20/root/usr/bin/ld64.lld-20")

STOCK_BT = Path("/mnt/f/WOA/jinghu_macos/out/bluetoothd_26C5035r_stock")
RUNTIME_OUT = Path("/home/ayyy/jinghu_macos/out/runtime")
MALI_BUILD_OUT = Path("/home/ayyy/jinghu_macos/out/native-mali-metal-macos27")
ABSENTD_WORK = RUNTIME_OUT / "absentd-work"
ESP_PAYLOADS = Path("/mnt/f/WOA/jinghu_macos/out/esp_stage/EFI/UniXNU/Payloads")

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E = 2
MH_EXECUTE = 2
MH_DYLIB = 6
MH_BUNDLE = 8

LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D

CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xFADE7171
CSMAGIC_EMBEDDED_DER_ENTITLEMENTS = 0xFADE7172
CSSLOT_CODEDIRECTORY = 0
CSSLOT_ENTITLEMENTS = 5
CSSLOT_DER_ENTITLEMENTS = 7
CS_ADHOC = 0x00000002
CS_HASHTYPE_SHA256 = 2
CS_EXECSEG_MAIN_BINARY = 0x1
CS_VERSION_EXECSEG = 0x20400
SIGN_PAGE_SHIFT = 14
SIGN_PAGE_SIZE = 1 << SIGN_PAGE_SHIFT  # 16384

DATA_EXACT = {
    "__NSConcreteGlobalBlock",
    "__NSConcreteStackBlock",
    "___stack_chk_guard",
    "___stderrp",
    "___stdoutp",
    "__dispatch_main_q",
    "__xpc_type_connection",
    "__xpc_type_dictionary",
    "__mh_dylib_header",
}


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    print("+", " ".join(cmd), flush=True)
    p = subprocess.run(cmd, text=True, capture_output=True)
    if p.returncode != 0:
        if p.stdout:
            print(p.stdout, file=sys.stderr)
        if p.stderr:
            print(p.stderr, file=sys.stderr)
        raise SystemExit(p.returncode)
    return p


def load_tbd_symbols(tbd_path: Path, seen: set[str] | None = None, follow_reexports: bool = True):
    if seen is None:
        seen = set()
    if str(tbd_path) in seen or not tbd_path.is_file():
        return set(), None, "1.0.0", "1.0.0"
    seen.add(str(tbd_path))
    txt = tbd_path.read_text(errors="replace")
    m_in = re.search(r"install-name:\s*'?([^'\n]+)'?", txt)
    iname = m_in.group(1).strip() if m_in else None
    m_cv = re.search(r"current-version:\s*([0-9.]+)", txt)
    m_cp = re.search(r"compatibility-version:\s*([0-9.]+)", txt)
    cv = m_cv.group(1) if m_cv else "1.0.0"
    cp = m_cp.group(1) if m_cp else "1.0.0"
    if cp == "0":
        cp = "1.0.0"
    syms: set[str] = set()
    for m in re.finditer(r"symbols:\s*\[([^\]]+)\]", txt, re.S):
        for tok in re.findall(r"[^\s,\[\]'\"]+", m.group(1)):
            syms.add(tok)
    if follow_reexports:
        for m in re.finditer(r"reexported-libraries:(.*?)(?=\n[a-z-]+:|\n---|\Z)", txt, re.S):
            for libp in re.findall(r"'(/[^']+)'", m.group(1)):
                cand_tbd = (SDK / libp.lstrip("/")).with_suffix(".tbd")
                if cand_tbd.is_file():
                    sub_syms, _, _, _ = load_tbd_symbols(cand_tbd, seen, True)
                    syms |= sub_syms
    return syms, iname, cv, cp


def is_data_symbol(sym: str) -> bool:
    if sym in DATA_EXACT:
        return True
    return sym.startswith((
        "_kCF", "_kIO", "___CFConstantString", "_mach_task_self_",
        "__os_log_default", "___os_log_default", "_kAudio",
    ))


def build_stub_dylib(name: str, install_name: str, syms: list[str], cv: str, cp: str, out_dir: Path) -> Path:
    asm_lines = []
    text_syms = [s for s in sorted(syms) if not is_data_symbol(s)]
    data_syms = [s for s in sorted(syms) if is_data_symbol(s)]
    if text_syms:
        asm_lines.append(".text")
        asm_lines.append(".balign 4")
        for s in text_syms:
            asm_lines.append(f".globl {s}")
            asm_lines.append(f"{s}:")
            asm_lines.append("    ret")
    if data_syms:
        asm_lines.append(".data")
        asm_lines.append(".balign 8")
        for s in data_syms:
            asm_lines.append(f".globl {s}")
            asm_lines.append(f"{s}:")
            asm_lines.append("    .quad 0")
    asm_p = out_dir / f"{name}.S"
    obj_p = out_dir / f"{name}.o"
    dy_p = out_dir / f"libstub_{name}.dylib"
    asm_p.write_text("\n".join(asm_lines) + "\n")
    run([str(CLANG), "-target", "arm64e-apple-macos26.1", "-c", str(asm_p), "-o", str(obj_p)])
    run([
        str(LLD), "-arch", "arm64e", "-platform_version", "macos", "26.1", "26.1",
        "-dylib", "-install_name", install_name,
        "-current_version", cv, "-compatibility_version", cp,
        "-o", str(dy_p), str(obj_p),
    ])
    raw = bytearray(dy_p.read_bytes())
    struct.pack_into("<I", raw, 8, CPU_SUBTYPE_ARM64E)
    dy_p.write_bytes(raw)
    return dy_p


def extract_sig_slots(raw_bytes: bytes) -> tuple[str, int, dict[int, bytes]]:
    ncmds = struct.unpack_from("<I", raw_bytes, 16)[0]
    off = 32
    ident = ""
    cd_flags = 0
    slots: dict[int, bytes] = {}
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<2I", raw_bytes, off)
        if cmd == LC_CODE_SIGNATURE:
            doff, dsz = struct.unpack_from("<2I", raw_bytes, off + 8)
            sb = raw_bytes[doff:doff + dsz]
            magic, _, count = struct.unpack_from(">3I", sb, 0)
            assert magic == CSMAGIC_EMBEDDED_SIGNATURE
            for i in range(count):
                stype, soff = struct.unpack_from(">2I", sb, 12 + i * 8)
                bm, bl = struct.unpack_from(">2I", sb, soff)
                blob = sb[soff:soff + bl]
                if stype == CSSLOT_CODEDIRECTORY:
                    _, cd_flags, _, ioff = struct.unpack_from(">4I", blob, 8)
                    ident = blob[ioff:].split(b"\0", 1)[0].decode("ascii")
                else:
                    slots[stype] = blob
            break
        off += sz
    return ident, cd_flags, slots


def make_xml_entitlement_blob(ent_dict: dict) -> bytes:
    xml = plistlib.dumps(ent_dict, fmt=plistlib.FMT_XML)
    return struct.pack(">2I", CSMAGIC_EMBEDDED_ENTITLEMENTS, 8 + len(xml)) + xml


def sign_macho_16k_adhoc(
    raw_bytes: bytes,
    ident: str,
    extra_slots: dict[int, bytes] | None = None,
    extra_flags: int = 0,
) -> tuple[bytes, bytes]:
    buf = bytearray(raw_bytes)
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from("<8I", buf, 0)
    assert magic == MH_MAGIC_64 and cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFFFFFF) == CPU_SUBTYPE_ARM64E
    assert filetype in (MH_EXECUTE, MH_DYLIB, MH_BUNDLE), f"Unexpected Mach-O filetype {filetype}"

    cmds = []
    off = 32
    text_seg = None
    linkedit_idx = None
    first_section_off = len(buf)
    old_sig_off = None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", buf, off)
        payload = bytes(buf[off:off + cmdsize])
        if cmd == LC_SEGMENT_64:
            segname = payload[8:24].split(b"\0", 1)[0].decode("ascii", errors="replace")
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4Q", payload, 24)
            nsects = struct.unpack_from("<I", payload, 64)[0]
            if segname == "__TEXT":
                text_seg = (vmaddr, vmsize, fileoff, filesize)
                for s in range(nsects):
                    sec_off = struct.unpack_from("<I", payload, 72 + s * 80 + 48)[0]
                    if sec_off and sec_off < first_section_off:
                        first_section_off = sec_off
            elif segname == "__LINKEDIT":
                linkedit_idx = len(cmds)
        elif cmd == LC_CODE_SIGNATURE:
            old_sig_off, _ = struct.unpack_from("<2I", payload, 8)
            off += cmdsize
            continue
        cmds.append((cmd, payload))
        off += cmdsize

    assert text_seg is not None and linkedit_idx is not None
    if old_sig_off is not None and old_sig_off < len(buf):
        del buf[old_sig_off:]

    sig_cmd_idx = len(cmds)
    cmds.append((LC_CODE_SIGNATURE, struct.pack("<4I", LC_CODE_SIGNATURE, 16, 0, 0)))

    new_sizeofcmds = sum(len(p) for _, p in cmds)
    assert 32 + new_sizeofcmds <= first_section_off, (
        f"Load commands ({32 + new_sizeofcmds}) overflow first section ({first_section_off})"
    )

    code_limit = align_up(len(buf), 16)
    if len(buf) < code_limit:
        buf.extend(b"\0" * (code_limit - len(buf)))

    extra_slots = extra_slots or {}
    ordered_extra = [(st, extra_slots[st]) for st in sorted(extra_slots.keys())]
    n_special = max((st for st, _ in ordered_extra), default=0)

    ident_bytes = ident.encode("ascii") + b"\0"
    cd_header_len = 88
    ident_offset = cd_header_len
    special_start = align_up(ident_offset + len(ident_bytes), 16)
    hash_offset = special_start + n_special * 32
    n_code_slots = (code_limit + SIGN_PAGE_SIZE - 1) // SIGN_PAGE_SIZE
    cd_length = hash_offset + n_code_slots * 32

    blob_count = 1 + len(ordered_extra)
    sb_header_len = 12 + blob_count * 8
    cur_off = sb_header_len
    slot_entries = [(CSSLOT_CODEDIRECTORY, cur_off)]
    cur_off += cd_length
    for st, blob in ordered_extra:
        slot_entries.append((st, cur_off))
        cur_off += len(blob)
    superblob_len = cur_off

    le_raw = bytearray(cmds[linkedit_idx][1])
    le_vmaddr, _, le_fileoff, _ = struct.unpack_from("<4Q", le_raw, 24)
    new_le_filesize = (code_limit + superblob_len) - le_fileoff
    new_le_vmsize = align_up(new_le_filesize, SIGN_PAGE_SIZE)
    struct.pack_into("<4Q", le_raw, 24, le_vmaddr, new_le_vmsize, le_fileoff, new_le_filesize)
    cmds[linkedit_idx] = (LC_SEGMENT_64, bytes(le_raw))
    cmds[sig_cmd_idx] = (LC_CODE_SIGNATURE, struct.pack("<4I", LC_CODE_SIGNATURE, 16, code_limit, superblob_len))

    struct.pack_into("<8I", buf, 0, magic, cputype, cpusubtype, filetype, len(cmds), new_sizeofcmds, flags, reserved)
    cursor = 32
    for _, payload in cmds:
        buf[cursor:cursor + len(payload)] = payload
        cursor += len(payload)
    if cursor < 32 + sizeofcmds:
        buf[cursor:32 + sizeofcmds] = b"\0" * (32 + sizeofcmds - cursor)

    # Special slot hashes: slot -n_special .. -1 stored immediately before hash_offset
    special_hashes = bytearray()
    for slot_num in range(n_special, 0, -1):
        if slot_num in extra_slots:
            special_hashes.extend(hashlib.sha256(extra_slots[slot_num]).digest())
        else:
            special_hashes.extend(b"\0" * 32)

    page_hashes = bytearray()
    for page_off in range(0, code_limit, SIGN_PAGE_SIZE):
        chunk = bytes(buf[page_off:min(page_off + SIGN_PAGE_SIZE, code_limit)])
        page_hashes.extend(hashlib.sha256(chunk).digest())

    text_fileoff, text_filesize = text_seg[2], text_seg[3]
    execseg_flags = CS_EXECSEG_MAIN_BINARY if filetype == MH_EXECUTE else 0
    cd_header = struct.pack(
        ">9I4B4IQ3Q",
        CSMAGIC_CODEDIRECTORY, cd_length, CS_VERSION_EXECSEG, CS_ADHOC | extra_flags,
        hash_offset, ident_offset, n_special, n_code_slots, code_limit,
        32, CS_HASHTYPE_SHA256, 0, SIGN_PAGE_SHIFT, 0, 0, 0, 0, 0,
        text_fileoff, text_filesize, execseg_flags,
    )
    pad_len = special_start - (ident_offset + len(ident_bytes))
    cd_blob = cd_header + ident_bytes + (b"\0" * pad_len) + bytes(special_hashes) + bytes(page_hashes)
    assert len(cd_blob) == cd_length

    sb = bytearray(struct.pack(">3I", CSMAGIC_EMBEDDED_SIGNATURE, superblob_len, blob_count))
    for st, soff in slot_entries:
        sb.extend(struct.pack(">2I", st, soff))
    sb.extend(cd_blob)
    for _, blob in ordered_extra:
        sb.extend(blob)
    assert len(sb) == superblob_len

    final_bytes = bytes(buf) + bytes(sb)
    cdhash = hashlib.sha256(cd_blob).digest()[:20]
    for idx in range(n_code_slots):
        p0 = idx * SIGN_PAGE_SIZE
        p1 = min(p0 + SIGN_PAGE_SIZE, code_limit)
        assert hashlib.sha256(final_bytes[p0:p1]).digest() == cd_blob[hash_offset + idx * 32:hash_offset + (idx + 1) * 32]
    return final_bytes, cdhash


def list_addon_entries(path: Path) -> list[tuple[str, int, int]]:
    data = path.read_bytes()
    assert data[:8] == b"NGPUADD2"
    count = struct.unpack_from("<I", data, 8)[0]
    at, out = 24, []
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        name = data[at:at + plen - 1].decode()
        at += (plen + 7) & ~7
        body = zlib.decompress(data[at:at + packed])
        assert len(body) == size
        at += (packed + 7) & ~7
        out.append((name, mode, size))
    return out


def link_with_libsystem(obj: Path, out_bin: Path, stub_dir: Path, is_dylib: bool, install_name: str | None = None):
    undef = {
        line.strip()
        for line in run([str(NM_BIN), "-u", str(obj)]).stdout.splitlines()
        if line.strip() and line.strip() not in ("___dso_handle", "__mh_dylib_header", "__mh_execute_header")
    }
    print(f"Undefined symbols in {obj.name}:", sorted(undef))
    avail, iname, cv, cp = load_tbd_symbols(SDK / "usr/lib/libSystem.B.tbd")
    # Include private Mach service listener symbol present in libSystem/libxpc at runtime
    avail.add("_xpc_connection_create_mach_service")
    matched = sorted(undef & avail)
    missing = sorted(undef - avail)
    assert not missing, f"Unresolved symbols in {obj.name}: {missing}"
    stub = build_stub_dylib(obj.stem + "_sys", iname or "/usr/lib/libSystem.B.dylib", matched, cv, cp, stub_dir)
    cmd = [
        str(LD64), "-arch", "arm64e", "-platform_version", "macos", "26.1", "26.1",
        "-dead_strip", "-no_adhoc_codesign",
    ]
    if is_dylib:
        assert install_name is not None
        cmd += ["-dylib", "-install_name", install_name]
    cmd += ["-o", str(out_bin), str(obj), str(stub)]
    run(cmd)
    run([str(STRIP), "-x", str(out_bin)])


def main() -> int:
    sys.path.insert(0, str(QBT / "tools"))
    import native_macos27 as nm27

    work = RUNTIME_OUT / "bt-work"
    sbin_dir = work / "sbin"
    lib_dir = work / "lib"
    stub_dir = work / "stubs"
    for d in (sbin_dir, lib_dir, stub_dir):
        d.mkdir(parents=True, exist_ok=True)

    # 1. Build & 16K sign BlueTool
    bt_obj = work / "BlueTool.o"
    bt_raw = work / "BlueTool.unsigned"
    bt_signed = sbin_dir / "BlueTool"
    run([
        str(CLANG), "-target", "arm64e-apple-macos26.1", "-isysroot", str(SDK),
        "-O2", "-Wall", "-Wextra", "-Werror", "-fblocks", "-fstack-protector-strong",
        "-c", str(QBT / "userland/BlueTool.c"), "-o", str(bt_obj),
    ])
    link_with_libsystem(bt_obj, bt_raw, stub_dir, is_dylib=False)
    bt_ent = make_xml_entitlement_blob({"com.apple.private.security.no-container": True})
    bt_bytes, bt_cdhash = sign_macho_16k_adhoc(
        bt_raw.read_bytes(), "org.unixnu.bluetooth.BlueTool",
        extra_slots={CSSLOT_ENTITLEMENTS: bt_ent},
    )
    bt_signed.write_bytes(bt_bytes)
    os.chmod(bt_signed, 0o755)
    print(f"[OK] BlueTool ({len(bt_bytes)} B) CDHash={bt_cdhash.hex()}")

    # 2. Build & 16K sign QcaBTType0.dylib
    layout_h = work / "qbt_macos27_layout.h"
    layout_h.write_text(nm27.layout_header())
    t0_obj = work / "Type0.o"
    t0_raw = work / "QcaBTType0.dylib.unsigned"
    t0_signed = lib_dir / "QcaBTType0.dylib"
    run([
        str(CLANG), "-target", "arm64e-apple-macos26.1", "-isysroot", str(SDK),
        "-O2", "-Wall", "-Wextra", "-Werror", "-fvisibility=hidden", "-fstack-protector-strong",
        "-I", str(work), '-DQBT_LAYOUT_HEADER="qbt_macos27_layout.h"',
        "-c", str(QBT / "userland/Type0.c"), "-o", str(t0_obj),
    ])
    link_with_libsystem(t0_obj, t0_raw, stub_dir, is_dylib=True, install_name=nm27.NATIVE_DYLIB.decode())
    t0_bytes, t0_cdhash = sign_macho_16k_adhoc(t0_raw.read_bytes(), "org.unixnu.bluetooth.Type0")
    t0_signed.write_bytes(t0_bytes)
    os.chmod(t0_signed, 0o755)
    print(f"[OK] QcaBTType0.dylib ({len(t0_bytes)} B) CDHash={t0_cdhash.hex()}")

    # 3. Thin, patch, and 16K sign macOS 27.3 bluetoothd (preserving original identifier & XML+DER entitlements)
    assert STOCK_BT.is_file(), f"Missing stock bluetoothd: {STOCK_BT}"
    thin_bt = work / "bluetoothd.arm64e"
    run([str(LIPO), str(STOCK_BT), "-thin", "arm64e", "-output", str(thin_bt)])
    thin_sha = hashlib.sha256(thin_bt.read_bytes()).hexdigest()
    assert thin_sha == nm27.ORIGINAL_SHA256, f"Stock bluetoothd arm64e SHA mismatch: {thin_sha}"
    orig_ident, orig_flags, orig_slots = extract_sig_slots(thin_bt.read_bytes())
    assert orig_ident == "com.apple.bluetoothd", f"Unexpected ident: {orig_ident}"
    assert CSSLOT_ENTITLEMENTS in orig_slots and CSSLOT_DER_ENTITLEMENTS in orig_slots
    keep_slots = {
        CSSLOT_ENTITLEMENTS: orig_slots[CSSLOT_ENTITLEMENTS],
        CSSLOT_DER_ENTITLEMENTS: orig_slots[CSSLOT_DER_ENTITLEMENTS],
    }

    img = nm27.NativeImage(thin_bt)
    patched = img.vendor_routing().volatile_root_keys().h4_shutdown().capability_adapter()
    # Keep non-adhoc flags from stock (e.g. 0x0) + CS_ADHOC
    btd_bytes, btd_cdhash = sign_macho_16k_adhoc(
        bytes(patched.data), orig_ident, extra_slots=keep_slots, extra_flags=orig_flags,
    )
    btd_signed = sbin_dir / "bluetoothd"
    btd_signed.write_bytes(btd_bytes)
    os.chmod(btd_signed, 0o755)
    assert btd_bytes.count(nm27.NATIVE_DYLIB + b"\0") == 1
    print(f"[OK] bluetoothd ({len(btd_bytes)} B) ident={orig_ident} CDHash={btd_cdhash.hex()}")

    # 3b. Build & 16K sign CoreAudio AudioServerPlugIn (Library/Audio/Plug-Ins/HAL/ShengAudio.driver)
    sheng_root = Path("/home/ayyy/jinghu_macos/UniXNU-sheng")
    hal_lib_root = work / "Library"
    hal_bundle = hal_lib_root / "Audio/Plug-Ins/HAL/ShengAudio.driver"
    hal_contents = hal_bundle / "Contents"
    hal_macos = hal_contents / "MacOS"
    if hal_bundle.exists():
        shutil.rmtree(hal_bundle)
    hal_macos.mkdir(parents=True, exist_ok=True)
    hal_obj = work / "ShengAudioPlugIn.o"
    hal_raw = work / "ShengAudio.unsigned"
    hal_signed = hal_macos / "ShengAudio"
    run([
        str(CLANG), "-target", "arm64e-apple-macos26.1", "-isysroot", str(SDK),
        "-I", str(sheng_root / "package"),
        "-I", str(sheng_root / "hal"),
        "-O2", "-g0", "-Wall", "-Wextra", "-Wno-unused-function",
        "-fvisibility=hidden", "-fstack-protector-strong",
        "-c", str(sheng_root / "hal/ShengAudioPlugIn.c"), "-o", str(hal_obj),
    ])
    hal_undef = {
        line.strip()
        for line in run([str(NM_BIN), "-u", str(hal_obj)]).stdout.splitlines()
        if line.strip() and line.strip() not in ("___dso_handle", "__mh_bundle_header", "__mh_dylib_header")
    }
    print(f"Undefined symbols in ShengAudioPlugIn.o ({len(hal_undef)}):", sorted(hal_undef))
    hal_stubs: list[Path] = []
    remaining = set(hal_undef)
    for fw_name, tbd_rel in (
        ("hal_sys", "usr/lib/libSystem.B.tbd"),
        ("hal_cf",  "System/Library/Frameworks/CoreFoundation.framework/CoreFoundation.tbd"),
        ("hal_io",  "System/Library/Frameworks/IOKit.framework/IOKit.tbd"),
    ):
        avail, iname, cv, cp = load_tbd_symbols(SDK / tbd_rel)
        if fw_name == "hal_sys":
            avail.add("__os_log_default")
            avail.add("__os_log_error_impl")
        matched = sorted(remaining & avail)
        if matched:
            hal_stubs.append(build_stub_dylib(fw_name, iname or f"/{tbd_rel}", matched, cv, cp, stub_dir))
            remaining -= set(matched)
    assert not remaining, f"Unresolved symbols in ShengAudioPlugIn.o: {sorted(remaining)}"
    run([
        str(LD64), "-arch", "arm64e", "-platform_version", "macos", "26.1", "26.1",
        "-bundle", "-no_adhoc_codesign", "-exported_symbol", "_ShengAudio_Create",
        "-o", str(hal_raw), str(hal_obj), *(str(s) for s in hal_stubs),
    ])
    run([str(STRIP), "-x", str(hal_raw)])
    hal_bytes, hal_cdhash = sign_macho_16k_adhoc(hal_raw.read_bytes(), "org.unixnu.sheng.audio")
    hal_signed.write_bytes(hal_bytes)
    os.chmod(hal_signed, 0o755)
    hal_info = plistlib.loads((sheng_root / "hal/Info.plist").read_bytes())
    hal_info["CFBundleSupportedPlatforms"] = ["MacOSX"]
    hal_info.pop("MinimumOSVersion", None)
    hal_info["LSMinimumSystemVersion"] = "26.1"
    (hal_contents / "Info.plist").write_bytes(plistlib.dumps(hal_info))
    os.chmod(hal_contents / "Info.plist", 0o644)
    print(f"[OK] ShengAudio.driver ({len(hal_bytes)} B) CDHash={hal_cdhash.hex()}")

    # 4. Pack sbin/, lib/, and Library/ into kernel.macho.gpuaddon (preserving bootshim/, GPUBundles/, bin/unixnu-absentd)
    base_addon = RUNTIME_OUT / "jinghu-macos27-gpu.addon"
    assert base_addon.is_file(), f"Missing {base_addon}"
    tmp_addon1 = work / "gpu.addon.step1"
    tmp_addon2 = work / "gpu.addon.step2"
    tmp_addon3 = work / "gpu.addon.step3"
    run(["python3", str(UNIXNU / "scripts/addon-add-dir.py"), str(base_addon), str(tmp_addon1), "sbin", str(sbin_dir)])
    run(["python3", str(UNIXNU / "scripts/addon-add-dir.py"), str(tmp_addon1), str(tmp_addon2), "lib", str(lib_dir)])
    run(["python3", str(UNIXNU / "scripts/addon-add-dir.py"), str(tmp_addon2), str(tmp_addon3), "Library", str(hal_lib_root)])
    shutil.copy2(tmp_addon3, base_addon)

    entries = list_addon_entries(base_addon)
    entry_names = {n for n, _, _ in entries}
    for req in (
        "bootshim/apfs_boot_util",
        "bin/unixnu-absentd",
        "sbin/BlueTool",
        "sbin/bluetoothd",
        "lib/QcaBTType0.dylib",
        "Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Contents/Info.plist",
        "Library/Audio/Plug-Ins/HAL/ShengAudio.driver/Contents/MacOS/ShengAudio",
        "GPUBundles/NativeMaliMetalV2.bundle/Contents/MacOS/NativeMaliMetalV2",
    ):
        assert req in entry_names, f"Missing addon entry {req}"

    # 5. Rebuild TrustCache with ALL 7 owner CDHashes
    mali_report = json.loads((MALI_BUILD_OUT / "mali-bundle-report.json").read_text())
    abs_report = json.loads((ABSENTD_WORK / "absentd-report.json").read_text())
    orig_bundle = RUNTIME_OUT / "ipsw-26C5035r-trust.bundle"
    owner_bundle = RUNTIME_OUT / "jinghu-owner-trust-gpu.bundle"
    cdhashes = [
        mali_report["apfs_boot_util_cdhash"],
        mali_report["mali_cdhash"],
        abs_report["absentd_cdhash"],
        bt_cdhash.hex(),
        t0_cdhash.hex(),
        btd_cdhash.hex(),
        hal_cdhash.hex(),
    ]
    run(["python3", str(UNIXNU / "scripts/trust-append-module.py"), str(orig_bundle), str(owner_bundle), *cdhashes])

    # 6. Stage to ESP staging directory
    ESP_PAYLOADS.mkdir(parents=True, exist_ok=True)
    staged_addon = ESP_PAYLOADS / "kernel.macho.gpuaddon"
    staged_trust = ESP_PAYLOADS / "kernel.macho.trustcache"
    shutil.copy2(base_addon, staged_addon)
    shutil.copy2(owner_bundle, staged_trust)

    addon_sha = hashlib.sha256(staged_addon.read_bytes()).hexdigest()
    trust_sha = hashlib.sha256(staged_trust.read_bytes()).hexdigest()
    print("\n=== PASS: macOS 27.3 Bluetooth userland + gpuaddon + trustcache staged ===")
    print(f"  kernel.macho.gpuaddon   : {staged_addon.stat().st_size:,} B  sha256={addon_sha}")
    print(f"  kernel.macho.trustcache : {staged_trust.stat().st_size:,} B  sha256={trust_sha}")
    for n, m, s in entries:
        print(f"  {oct(m)}  {s:10d}  {n}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
