#!/usr/bin/env python3
"""
Build SHNGROOT v2 image for Xiaomi Pad 7 Ultra (jinghu, macOS 27.3 / 26C5035r).

Layout (placed at offset 0 of /dev/block/sdc83 "linux", 88.96 GiB, zero GPT modification):
  0x000000: 4096-byte SHNGROOT v2 manifest (SHA-256 at [4064..4096)), padded to 1 MiB
  0x100000: Window "OS"             (block_size=512,  flags=1, 1 MiB aligned)
  ...     : Window "SystemOS"       (block_size=512,  flags=1, 1 MiB aligned)
  ...     : Window "App"            (block_size=512,  flags=1, 1 MiB aligned)
  ...     : Object "OS.vroot"       (block_size=4096, flags=3, 1 MiB aligned) -> full signed manifest.bin
  ...     : Object "SystemOS.vroot" (block_size=4096, flags=3, 1 MiB aligned) -> full signed manifest.bin
  ...     : Object "App.vroot"      (block_size=4096, flags=3, 1 MiB aligned) -> full signed manifest.bin

Matches upstream UniXNU/scripts/unixnu/userdata.py SHNGROOT v2 wire format byte-for-byte.
"""
import argparse
import hashlib
import json
import struct
from pathlib import Path

MIB = 1 << 20
CHUNK = 8 * MIB
SDC83_BYTES = (129089279 - 105767680 + 1) * 4096  # 95,525,273,600 B (88.96 GiB)


def align_mib(n: int) -> int:
    return (n + MIB - 1) // MIB * MIB


def stream_copy_and_hash(src: Path, dst_fh, offset: int) -> tuple[int, bytes]:
    dst_fh.seek(offset)
    h = hashlib.sha256()
    total = 0
    with src.open("rb") as sf:
        while True:
            buf = sf.read(CHUNK)
            if not buf:
                break
            h.update(buf)
            dst_fh.write(buf)
            total += len(buf)
    return total, h.digest()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--os", type=Path, required=True)
    ap.add_argument("--sysos", type=Path, required=True)
    ap.add_argument("--app", type=Path, required=True)
    ap.add_argument("--os-vroot", type=Path, required=True)
    ap.add_argument("--sys-vroot", type=Path, required=True)
    ap.add_argument("--app-vroot", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--report", type=Path, required=True)
    ap.add_argument("--data-gib", type=int, default=64)
    args = ap.parse_args()

    items = [
        ("OS", args.os, 512, 1),
        ("SystemOS", args.sysos, 512, 1),
        ("App", args.app, 512, 1),
        ("OS.vroot", args.os_vroot, 4096, 3),
        ("SystemOS.vroot", args.sys_vroot, 4096, 3),
        ("App.vroot", args.app_vroot, 4096, 3),
    ]
    for name, path, _, _ in items:
        if not path.is_file():
            raise SystemExit(f"Missing input {name}: {path}")

    cursor = MIB
    layout = []
    for name, path, blk_sz, flags in items:
        sz = path.stat().st_size
        layout.append((name, path, cursor, sz, blk_sz, flags))
        cursor += align_mib(sz)

    total_bytes = cursor
    guard_and_reserve = (4 * MIB) + (1 << 30)  # 4 MiB SHNGDATA guard + 1 GiB log reserve
    data_bytes = args.data_gib * (1 << 30)
    needed_bytes = total_bytes + guard_and_reserve + data_bytes
    if needed_bytes > SDC83_BYTES:
        raise SystemExit(
            f"Layout {needed_bytes / (1<<30):.2f} GiB exceeds sdc83 {SDC83_BYTES / (1<<30):.2f} GiB"
        )

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.report.parent.mkdir(parents=True, exist_ok=True)

    entries_json = []
    manifest = bytearray(4096)
    struct.pack_into("<8sIIIQQ", manifest, 0, b"SHNGROOT", 2, len(layout), 4096, total_bytes, 0)

    with args.out.open("wb") as fh:
        fh.truncate(total_bytes)
        for idx, (name, path, offset, sz, blk_sz, flags) in enumerate(layout):
            print(f"[SHNGROOT] writing {name:14s} @ 0x{offset:010x} ({sz / MIB:8.2f} MiB) ...", flush=True)
            copied, digest = stream_copy_and_hash(path, fh, offset)
            assert copied == sz
            name_b = name.encode("ascii")
            assert len(name_b) <= 31
            entry_off = 48 + idx * 96
            struct.pack_into(
                "<32sQQII8s32s",
                manifest,
                entry_off,
                name_b.ljust(32, b"\0"),
                offset,
                sz,
                blk_sz,
                flags,
                b"\0" * 8,
                digest,
            )
            entries_json.append({
                "name": name,
                "offset": offset,
                "lba_offset": offset // 4096,
                "size": sz,
                "block_size": blk_sz,
                "flags": flags,
                "sha256": digest.hex(),
            })

        hdr_sha = hashlib.sha256(bytes(manifest[:4064])).digest()
        manifest[4064:4096] = hdr_sha
        full_hdr_sha = hashlib.sha256(bytes(manifest)).hexdigest()

        fh.seek(0)
        fh.write(manifest)
        fh.flush()

    report = {
        "format": "SHNGROOT v2",
        "device": "jinghu",
        "target_partition": "/dev/block/sdc83 (linux)",
        "partition_bytes": SDC83_BYTES,
        "image_path": str(args.out),
        "image_bytes": total_bytes,
        "image_lbas": total_bytes // 4096,
        "data_gib": args.data_gib,
        "free_slack_mib": (SDC83_BYTES - needed_bytes) // MIB,
        "header_body_sha256": hdr_sha.hex(),
        "header_4k_sha256": full_hdr_sha,
        "entries": entries_json,
    }
    args.report.write_text(json.dumps(report, indent=2) + "\n")
    print(
        f"PASS: SHNGROOT v2 image={total_bytes / (1<<30):.2f} GiB ({total_bytes} B), "
        f"6 entries (OS/SystemOS/App + 3 .vroot), free_slack={report['free_slack_mib']} MiB, "
        f"hdr4k_sha256={full_hdr_sha[:16]}..."
    )


if __name__ == "__main__":
    main()
