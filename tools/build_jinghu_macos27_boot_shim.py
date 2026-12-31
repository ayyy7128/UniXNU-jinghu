#!/usr/bin/env python3
"""
Build 16 KiB-paged arm64e macOS 27.3 owner apfs_boot_util boot shim, pack into
NGPUADD2 addon (jinghu-boot-shims.bin), and build the 4-module TrustCache bundle
(26C5035r Static + SystemOS + AppOS + apfs_boot_util CDHash) 100% on Linux.
"""
import hashlib
import json
import os
import struct
import subprocess
from pathlib import Path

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
SIGN_PAGE_SIZE = 1 << SIGN_PAGE_SHIFT  # 16384 bytes (native macOS 27.3 16K pages)

SHIM_ASM = r"""// SPDX-License-Identifier: MIT
// Freestanding arm64e macOS 27.3 apfs_boot_util owner shim (zero dyld/libc deps).
// Satisfies launchd mount-phase-1/2 on read-only VerifiedRoot OS container.
.section __TEXT,__text,regular,pure_instructions
.balign 4
.global _start
_start:
    // write(2, msg, msg_len) -> Darwin BSD SYS_write = 4
    mov     x0, #2
    adrp    x1, Lmsg@PAGE
    add     x1, x1, Lmsg@PAGEOFF
    mov     x2, #(Lmsg_end - Lmsg)
    mov     x16, #4
    svc     #0x80
    // exit(0) -> Darwin BSD SYS_exit = 1
    mov     x0, #0
    mov     x16, #1
    svc     #0x80
1:
    wfe
    b       1b

.section __TEXT,__cstring,cstring_literals
Lmsg:
    .ascii "apfs_boot_util (owner/jinghu): Data mounted by kernel; RO root container ok\n"
Lmsg_end:
"""


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def sign_macho_16k_adhoc(raw_bytes: bytes, ident: str) -> tuple[bytes, bytes]:
    buf = bytearray(raw_bytes)
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from("<8I", buf, 0)
    assert magic == MH_MAGIC_64 and cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFFFFFF) == CPU_SUBTYPE_ARM64E
    assert filetype == MH_EXECUTE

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

    assert text_seg is not None
    if old_sig_off is not None and old_sig_off < len(buf):
        del buf[old_sig_off:]

    if linkedit_idx is None:
        max_vm_end = 0
        for cmd, payload in cmds:
            if cmd == LC_SEGMENT_64:
                vmaddr, vmsize = struct.unpack_from("<2Q", payload, 24)
                max_vm_end = max(max_vm_end, align_up(vmaddr + vmsize, SIGN_PAGE_SIZE))
        le_fileoff = align_up(len(buf), SIGN_PAGE_SIZE)
        if len(buf) < le_fileoff:
            buf.extend(b"\0" * (le_fileoff - len(buf)))
        le_cmd = struct.pack(
            "<2I16s4Q4I", LC_SEGMENT_64, 72, b"__LINKEDIT".ljust(16, b"\0"),
            max_vm_end, SIGN_PAGE_SIZE, le_fileoff, 0, 1, 1, 0, 0,
        )
        linkedit_idx = len(cmds)
        cmds.append((LC_SEGMENT_64, le_cmd))

    if not any(cmd == LC_BUILD_VERSION for cmd, _ in cmds):
        cmds.append((LC_BUILD_VERSION, struct.pack("<6I", LC_BUILD_VERSION, 24, 1, 0x001B0000, 0x001B0000, 0)))

    sig_cmd_idx = len(cmds)
    cmds.append((LC_CODE_SIGNATURE, struct.pack("<4I", LC_CODE_SIGNATURE, 16, 0, 0)))

    new_sizeofcmds = sum(len(p) for _, p in cmds)
    assert 32 + new_sizeofcmds <= first_section_off, "Load commands overflow first section"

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

    # Self-verify every page hash
    for idx in range(n_code_slots):
        p0 = idx * SIGN_PAGE_SIZE
        p1 = min(p0 + SIGN_PAGE_SIZE, code_limit)
        assert hashlib.sha256(final_bytes[p0:p1]).digest() == cd_blob[hash_offset + idx * 32:hash_offset + (idx + 1) * 32]
    return final_bytes, cdhash


def main():
    unixnu = Path("/home/ayyy/jinghu_macos/UniXNU")
    ipsw = unixnu / "out/ipsw/26C5035r"
    out = Path("/home/ayyy/jinghu_macos/out/runtime")
    work = out / "boot-shims-work"
    bootshim_dir = work / "bootshim"
    bootshim_dir.mkdir(parents=True, exist_ok=True)

    clang = "/opt/unixnu-linux/llvm/bin/clang"
    ld64 = "/opt/unixnu-linux/CommandLineTools/usr/bin/ld"

    asm_path = work / "apfs_boot_util.S"
    obj_path = work / "apfs_boot_util.o"
    raw_exe = work / "apfs_boot_util.unsigned"
    signed_exe = bootshim_dir / "apfs_boot_util"

    asm_path.write_text(SHIM_ASM)
    subprocess.run([clang, "-target", "arm64e-apple-macos27.0", "-c", str(asm_path), "-o", str(obj_path)], check=True)
    subprocess.run([
        ld64, "-arch", "arm64e", "-static", "-e", "_start",
        "-segalign", "0x4000", "-pagezero_size", "0x100000000",
        "-platform_version", "macos", "27.0", "27.0",
        str(obj_path), "-o", str(raw_exe),
    ], check=True)

    signed_bytes, cdhash = sign_macho_16k_adhoc(raw_exe.read_bytes(), "org.unixnu.apfs_boot_util")
    signed_exe.write_bytes(signed_bytes)
    os.chmod(signed_exe, 0o755)
    print(f"Signed 16K apfs_boot_util ({len(signed_bytes)} B), CDHash={cdhash.hex()}")

    # Pack NGPUADD2 addon
    empty_addon = work / "empty.bin"
    empty_addon.write_bytes(b"NGPUADD2" + struct.pack("<IIQ", 0, 0, 24))
    addon_out = out / "jinghu-boot-shims.bin"
    subprocess.run([
        "python3", str(unixnu / "scripts/addon-add-dir.py"),
        str(empty_addon), str(addon_out), "bootshim", str(bootshim_dir),
    ], check=True)

    # Bundle 3 official 26C5035r IPSW trustcaches + append owner module with apfs_boot_util CDHash
    orig_bundle = out / "ipsw-26C5035r-trust.bundle"
    owner_bundle = out / "jinghu-owner-trust.bundle"
    subprocess.run([
        "python3", str(unixnu / "scripts/bundle-ipsw-trust.py"),
        str(orig_bundle),
        str(ipsw / "141-22233-021.dmg.aea.trustcache"),
        str(ipsw / "141-22145-021.dmg.aea.trustcache"),
        str(ipsw / "141-22106-021.dmg.trustcache"),
    ], check=True)
    subprocess.run([
        "python3", str(unixnu / "scripts/trust-append-module.py"),
        str(orig_bundle), str(owner_bundle), cdhash.hex(),
    ], check=True)

    (out / "boot-shim-report.json").write_text(json.dumps({
        "apfs_boot_util_bytes": len(signed_bytes),
        "apfs_boot_util_cdhash": cdhash.hex(),
        "addon_path": str(addon_out),
        "addon_bytes": addon_out.stat().st_size,
        "owner_trust_bundle": str(owner_bundle),
        "owner_trust_bundle_bytes": owner_bundle.stat().st_size,
        "owner_trust_bundle_sha256": hashlib.sha256(owner_bundle.read_bytes()).hexdigest(),
    }, indent=2) + "\n")
    print(f"PASS: addon={addon_out} ({addon_out.stat().st_size} B), trust={owner_bundle} ({owner_bundle.stat().st_size} B)")


if __name__ == "__main__":
    main()
