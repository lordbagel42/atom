#!/usr/bin/env python3
"""Generate the MCUboot the installer image carries, and MCUboot's public key.

Writes C initializers: the MCUboot binary padded to whole words, after
checking it is linked at 0xF4000 and fits 48 KB, and the uncompressed P-256
public key of the signing key MCUboot was built with.
"""

import argparse
import struct
import sys

from cryptography.hazmat.primitives import serialization

BOOT_START = 0xF4000
BOOT_END = 0x100000
RAM = (0x20000000, 0x20040000)


def fail(message):
    sys.exit(f"mcuboot_install_gen: {message}")


def initializer(data):
    return ",\n".join(
        ", ".join(f"0x{b:02x}" for b in data[i : i + 16]) for i in range(0, len(data), 16)
    ) + "\n"


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("mcuboot_bin")
parser.add_argument("key_pem")
parser.add_argument("blob_out")
parser.add_argument("pubkey_out")
args = parser.parse_args()

blob = bytearray(open(args.mcuboot_bin, "rb").read())
sp, reset = struct.unpack_from("<II", blob, 0)
if not RAM[0] < sp <= RAM[1] or not BOOT_START <= reset < BOOT_END:
    fail(f"{args.mcuboot_bin} is not MCUboot linked at {BOOT_START:#x} (sp {sp:#x}, reset {reset:#x})")
blob += b"\xff" * (-len(blob) % 4)
if len(blob) > BOOT_END - BOOT_START:
    fail(f"MCUboot is {len(blob)} bytes, more than {BOOT_END - BOOT_START}")

key = serialization.load_pem_private_key(open(args.key_pem, "rb").read(), password=None)
point = key.public_key().public_bytes(
    serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint
)
if len(point) != 65:
    fail(f"{args.key_pem} is not a P-256 key")

open(args.blob_out, "w").write(initializer(blob))
open(args.pubkey_out, "w").write(initializer(point))
print(f"mcuboot_install_gen: {len(blob)} bytes of MCUboot")
