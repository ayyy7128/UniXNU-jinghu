#!/usr/bin/env python3
import hashlib
import struct
import sys
from pathlib import Path

sys.path.insert(0, "/home/ayyy/jinghu_macos/UniXNU/scripts")
from unixnu.cli import parser as make_parser, Context
from unixnu.devicetree import compile_hardware, generate

args = make_parser().parse_args([
    "build", "payload", "-D", "/home/ayyy/jinghu_macos/UniXNU-jinghu", "--os", "macos-27"
])
ctx = Context(args)
dtb = compile_hardware(ctx)

out = Path("/mnt/f/WOA/jinghu_macos/out/esp_stage/EFI/UniXNU/Payloads/kernel.macho.adt")
old_adt = out.read_bytes()
idx = old_adt.find(b"unique-chip-id\0")
assert idx != -1, "unique-chip-id not found in old ADT"
prop_len = struct.unpack_from("<I", old_adt, idx + 32)[0]
seed_bytes = old_adt[idx + 36 : idx + 36 + prop_len]
seed_hex = f"{int.from_bytes(seed_bytes, 'little'):016x}"
print(f"Preserved unique-chip-id: 0x{seed_hex} (bytes={seed_bytes.hex()})")

adt = generate(dtb, ctx.board, unique_chip_id=seed_hex, data=True, trust=True, addon=True, root_policies=False)
idx2 = adt.find(b"unique-chip-id\0")
assert idx2 != -1 and adt[idx2 + 36 : idx2 + 36 + prop_len] == seed_bytes, "unique-chip-id byte mismatch!"
for tok in (b"Mac17,11", b"asmb\0", b"bluetooth\0", b"mediatek,mt6639-bt", b"transport-encoding\0", b"transport-speed\0"):
    assert tok in adt, f"Missing {tok!r} in ADT!"
out.write_bytes(adt)
print(f"PASS: generated {out} ({len(adt)} B) sha256={hashlib.sha256(adt).hexdigest()}")
