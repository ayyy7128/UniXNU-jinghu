#!/usr/bin/env python3
"""Cross-compile, link, 16K ad-hoc sign, and pack /private/var/ngpu/bin/unixnu-absentd
(UniXNU/scripts/absent-service/absentd.c) for macOS 27.3 (arm64e-apple-macos26.1) on Linux/WSL2.

Updates:
  - /home/ayyy/jinghu_macos/out/runtime/absentd-work/bin/unixnu-absentd (arm64e MH_EXECUTE, 16 KiB signed)
  - /home/ayyy/jinghu_macos/out/runtime/jinghu-macos27-gpu.addon (+ bin/unixnu-absentd 0755)
  - /home/ayyy/jinghu_macos/out/runtime/jinghu-owner-trust-gpu.bundle (3 IPSW modules + owner module w/ 3 CDHashes)
  - /mnt/f/WOA/jinghu_macos/out/esp_stage/EFI/UniXNU/Payloads/kernel.macho.gpuaddon
  - /mnt/f/WOA/jinghu_macos/out/esp_stage/EFI/UniXNU/Payloads/kernel.macho.trustcache
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import zlib

UNIXNU = Path("/home/ayyy/jinghu_macos/UniXNU")
ABSENTD_SRC = UNIXNU / "scripts/absent-service/absentd.c"
SDK = Path("/home/ayyy/jinghu_macos/out/sdk/MacOSX26.1.sdk")
CLANG = Path("/opt/unixnu-linux/llvm/bin/clang")
TBIN = Path("/opt/unixnu-linux/CommandLineTools/usr/bin")
LD64 = TBIN / "ld"
LLD = Path("/home/ayyy/llvm20/root/usr/bin/ld64.lld-20")
STRIP = TBIN / "strip"
OTOOL = TBIN / "otool"
NM_BIN = TBIN / "nm"

RUNTIME_OUT = Path("/home/ayyy/jinghu_macos/out/runtime")
MALI_BUILD_OUT = Path("/home/ayyy/jinghu_macos/out/native-mali-metal-macos27")
ESP_PAYLOADS = Path("/mnt/f/WOA/jinghu_macos/out/esp_stage/EFI/UniXNU/Payloads")

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E = 2
MH_EXECUTE = 2

LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D
LC_BUILD_VERSION = 0x32

CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSSLOT_CODEDIRECTORY = 0
CS_ADHOC = 0x00000002
CS_HASHTYPE_SHA256 = 2
CS_EXECSEG_MAIN_BINARY = 0x1
CS_VERSION_EXECSEG = 0x20400
SIGN_PAGE_SHIFT = 14
SIGN_PAGE_SIZE = 1 << SIGN_PAGE_SHIFT  # 16384 bytes

DATA_EXACT = {
    "__NSConcreteGlobalBlock",
    "__NSConcreteStackBlock",
    "___CFConstantStringClassReference",
    "___stack_chk_guard",
    "___stderrp",
    "___stdoutp",
    "__dispatch_main_q",
    "__xpc_type_connection",
    "_kCFAllocatorDefault",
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
    for m in re.finditer(r"objc-classes:\s*\[([^\]]+)\]", txt, re.S):
        for tok in re.findall(r"[^\s,\[\]'\"]+", m.group(1)):
            syms.add(f"_OBJC_CLASS_$_{tok}")
            syms.add(f"_OBJC_METACLASS_$_{tok}")
    for m in re.finditer(r"symbols:\s*\[([^\]]+)\]", txt, re.S):
        for tok in re.findall(r"[^\s,\[\]'\"]+", m.group(1)):
            syms.add(tok)
    if follow_reexports:
        for m in re.finditer(r"reexported-libraries:(.*?)(?=\n[a-z-]+:|\n---|\Z)", txt, re.S):
            for libp in re.findall(r"'(/[^']+)'", m.group(1)):
                cand_tbd = (SDK / libp.lstrip("/")).with_suffix(".tbd")
                if not cand_tbd.is_file() and ".framework/" in libp:
                    fw_root = libp.split(".framework/")[0] + ".framework"
                    cand_tbd = SDK / fw_root.lstrip("/") / f"{Path(fw_root).stem}.tbd"
                if cand_tbd.is_file():
                    sub_syms, _, _, _ = load_tbd_symbols(cand_tbd, seen, True)
                    syms |= sub_syms
    return syms, iname, cv, cp


def build_stub_dylib(name: str, install_name: str, syms: list[str], cv: str, cp: str, out_dir: Path) -> Path:
    asm_lines = []
    text_syms = [s for s in sorted(syms) if s not in DATA_EXACT]
    data_syms = [s for s in sorted(syms) if s in DATA_EXACT]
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


def sign_macho_exec_16k_adhoc(raw_bytes: bytes, ident: str) -> tuple[bytes, bytes]:
    buf = bytearray(raw_bytes)
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from("<8I", buf, 0)
    assert magic == MH_MAGIC_64 and cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFFFFFF) == CPU_SUBTYPE_ARM64E
    assert filetype == MH_EXECUTE, f"Expected MH_EXECUTE (2), got {filetype}"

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

    ident_bytes = ident.encode("ascii") + b"\0"
    cd_header_len = 88
    ident_offset = cd_header_len
    hash_offset = align_up(ident_offset + len(ident_bytes), 16)
    n_code_slots = (code_limit + SIGN_PAGE_SIZE - 1) // SIGN_PAGE_SIZE
    cd_length = hash_offset + n_code_slots * 32
    superblob_len = 12 + 8 + cd_length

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

    page_hashes = bytearray()
    for page_off in range(0, code_limit, SIGN_PAGE_SIZE):
        chunk = bytes(buf[page_off:min(page_off + SIGN_PAGE_SIZE, code_limit)])
        page_hashes.extend(hashlib.sha256(chunk).digest())

    text_fileoff, text_filesize = text_seg[2], text_seg[3]
    cd_header = struct.pack(
        ">9I4B4IQ3Q",
        CSMAGIC_CODEDIRECTORY, cd_length, CS_VERSION_EXECSEG, CS_ADHOC,
        hash_offset, ident_offset, 0, n_code_slots, code_limit,
        32, CS_HASHTYPE_SHA256, 0, SIGN_PAGE_SHIFT, 0, 0, 0, 0, 0,
        text_fileoff, text_filesize, CS_EXECSEG_MAIN_BINARY,
    )
    cd_blob = cd_header + ident_bytes + b"\0" * (hash_offset - (ident_offset + len(ident_bytes))) + bytes(page_hashes)
    superblob = struct.pack(">5I", CSMAGIC_EMBEDDED_SIGNATURE, superblob_len, 1, CSSLOT_CODEDIRECTORY, 20) + cd_blob
    final_bytes = bytes(buf) + superblob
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


def main() -> int:
    work = RUNTIME_OUT / "absentd-work"
    bin_dir = work / "bin"
    stub_dir = work / "stubs"
    bin_dir.mkdir(parents=True, exist_ok=True)
    stub_dir.mkdir(parents=True, exist_ok=True)

    obj = work / "absentd.o"
    unsigned_bin = work / "unixnu-absentd.unsigned"
    signed_bin = bin_dir / "unixnu-absentd"

    # 1. Compile absentd.c -> arm64e object
    run([
        str(CLANG), "-target", "arm64e-apple-macos26.1",
        "-isysroot", str(SDK),
        "-Os", "-Wall", "-Wextra", "-Werror", "-fblocks",
        "-c", str(ABSENTD_SRC), "-o", str(obj),
    ])

    # 2. Collect undefined symbols and synthesize minimal TBD stubs
    undef = {
        line.strip()
        for line in run([str(NM_BIN), "-u", str(obj)]).stdout.splitlines()
        if line.strip()
    }
    print("Undefined symbols in absentd.o:", sorted(undef))

    libs = [
        ("CoreFoundation", SDK / "System/Library/Frameworks/CoreFoundation.framework/CoreFoundation.tbd",
         "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation"),
        ("libSystem.B", SDK / "usr/lib/libSystem.B.tbd", "/usr/lib/libSystem.B.dylib"),
    ]
    remaining = set(undef)
    stub_dylibs = []
    for name, tbd, fallback_in in libs:
        avail, iname, cv, cp = load_tbd_symbols(tbd)
        matched = sorted(remaining & avail)
        print(f"  {name}: matched {len(matched)} symbols ({matched})")
        if matched:
            stub_dylibs.append(build_stub_dylib(name, iname or fallback_in, matched, cv, cp, stub_dir))
            remaining -= set(matched)
    assert not remaining, f"Unresolved symbols in absentd.o: {sorted(remaining)}"

    # 3. Link MH_EXECUTE arm64e binary with Apple ld64
    run([
        str(LD64), "-arch", "arm64e", "-platform_version", "macos", "26.1", "26.1",
        "-dead_strip", "-no_adhoc_codesign",
        "-o", str(unsigned_bin), str(obj),
        *[str(d) for d in stub_dylibs],
    ])
    run([str(STRIP), "-x", str(unsigned_bin)])

    # 4. 16 KiB ad-hoc Mach-O code signature (CS_EXECSEG_MAIN_BINARY)
    signed_bytes, absentd_cdhash = sign_macho_exec_16k_adhoc(
        unsigned_bin.read_bytes(), "org.unixnu.absentd"
    )
    signed_bin.write_bytes(signed_bytes)
    os.chmod(signed_bin, 0o755)

    hdr_out = run([str(OTOOL), "-hv", str(signed_bin)]).stdout
    dylibs_out = run([str(OTOOL), "-L", str(signed_bin)]).stdout
    assert "EXECUTE" in hdr_out and "ARM64" in hdr_out and " E " in hdr_out, hdr_out

    # 5. Merge bin/unixnu-absentd into kernel.macho.gpuaddon (preserving bootshim + GPUBundles)
    base_addon = RUNTIME_OUT / "jinghu-macos27-gpu.addon"
    assert base_addon.is_file(), f"Missing {base_addon}"
    new_addon = work / "jinghu-macos27-gpu.addon.new"
    run([
        "python3", str(UNIXNU / "scripts/addon-add-dir.py"),
        str(base_addon), str(new_addon),
        "bin", str(bin_dir),
    ])
    shutil.copy2(new_addon, base_addon)

    entries = list_addon_entries(base_addon)
    entry_map = {n: (m, s) for n, m, s in entries}
    assert "bin/unixnu-absentd" in entry_map and entry_map["bin/unixnu-absentd"][0] == 0o755, entry_map
    assert "bootshim/apfs_boot_util" in entry_map, entry_map
    assert "GPUBundles/NativeMaliMetalV2.bundle/Contents/MacOS/NativeMaliMetalV2" in entry_map, entry_map

    # 6. Rebuild 4-module TrustCache with ALL 3 owner CDHashes
    mali_report = json.loads((MALI_BUILD_OUT / "mali-bundle-report.json").read_text())
    apfs_cdhash = mali_report["apfs_boot_util_cdhash"]
    mali_cdhash = mali_report["mali_cdhash"]
    orig_bundle = RUNTIME_OUT / "ipsw-26C5035r-trust.bundle"
    owner_bundle = RUNTIME_OUT / "jinghu-owner-trust-gpu.bundle"
    run([
        "python3", str(UNIXNU / "scripts/trust-append-module.py"),
        str(orig_bundle), str(owner_bundle),
        apfs_cdhash, mali_cdhash, absentd_cdhash.hex(),
    ])

    # 7. Stage to ESP staging directory
    ESP_PAYLOADS.mkdir(parents=True, exist_ok=True)
    staged_addon = ESP_PAYLOADS / "kernel.macho.gpuaddon"
    staged_trust = ESP_PAYLOADS / "kernel.macho.trustcache"
    shutil.copy2(base_addon, staged_addon)
    shutil.copy2(owner_bundle, staged_trust)

    addon_sha = hashlib.sha256(staged_addon.read_bytes()).hexdigest()
    trust_sha = hashlib.sha256(staged_trust.read_bytes()).hexdigest()
    report = {
        "absentd_bytes": len(signed_bytes),
        "absentd_cdhash": absentd_cdhash.hex(),
        "apfs_boot_util_cdhash": apfs_cdhash,
        "mali_cdhash": mali_cdhash,
        "addon_entries": [{"name": n, "mode": oct(m), "bytes": s} for n, m, s in entries],
        "gpuaddon_bytes": staged_addon.stat().st_size,
        "gpuaddon_sha256": addon_sha,
        "trustcache_bytes": staged_trust.stat().st_size,
        "trustcache_sha256": trust_sha,
    }
    (work / "absentd-report.json").write_text(json.dumps(report, indent=2) + "\n")

    print("\n=== PASS: unixnu-absentd + gpuaddon + trustcache staged ===")
    print(f"  unixnu-absentd          : {len(signed_bytes):,} B  CDHash={absentd_cdhash.hex()}")
    print(f"  kernel.macho.gpuaddon   : {staged_addon.stat().st_size:,} B  sha256={addon_sha}")
    print(f"  kernel.macho.trustcache : {staged_trust.stat().st_size:,} B  sha256={trust_sha}")
    print("Addon entries:")
    for n, m, s in entries:
        print(f"  {oct(m)}  {s:10d}  {n}")
    print("Header:\n" + hdr_out.strip())
    print("Dylibs:\n" + dylibs_out.strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
