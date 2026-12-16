#!/usr/bin/env python3
"""Pack a UniXNU cheeseburger payload.img with MSM8998PKG_UEFI.fd and DTB into an Android boot image.

Produces the P13LZ001 LZMA payload container expected by uefi-cheeseburger, wraps
gzip(MSM8998PKG_UEFI.fd) + Android-cheeseburger.dtb as the kernel, and invokes
uefi-cheeseburger/mkbootimg.py to emit a fastboot-bootable boot image.
"""
import argparse
import gzip
import hashlib
import json
import lzma
import struct
import subprocess
import sys
from pathlib import Path


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def main() -> int:
    root = Path(__file__).resolve().parents[2]
    out_base = root / 'UniXNU/out/cheeseburger/ipados-17.7.11-21H461/cheeseburger'

    parser = argparse.ArgumentParser(description='Pack cheeseburger boot.img from UniXNU payload.img')
    parser.add_argument('--payload', type=Path, default=out_base / 'payload/payload.img')
    parser.add_argument('--fd', type=Path, default=root / 'inputs/golden-p21-up1/uefi/MSM8998PKG_UEFI.fd')
    parser.add_argument('--dtb', type=Path, default=root / 'inputs/golden-p21-up1/uefi/Android-cheeseburger.dtb')
    parser.add_argument('--mkbootimg', type=Path, default=root / 'uefi-cheeseburger/mkbootimg.py')
    parser.add_argument('--output', type=Path, default=out_base / 'boot/boot-cheeseburger.img')
    args = parser.parse_args()

    for label, path in [('payload', args.payload), ('fd', args.fd), ('dtb', args.dtb), ('mkbootimg', args.mkbootimg)]:
        if not path.is_file():
            raise SystemExit(f'Missing {label}: {path}')

    out_dir = args.output.parent
    out_dir.mkdir(parents=True, exist_ok=True)

    raw_payload = args.payload.read_bytes()
    raw_sha = hashlib.sha256(raw_payload).digest()
    packed = lzma.compress(raw_payload, format=lzma.FORMAT_ALONE)
    container = struct.pack('<8sQQ32s', b'P13LZ001', len(packed), len(raw_payload), raw_sha) + packed
    container_path = out_dir / 'payload.container'
    container_path.write_bytes(container)

    # Verify container header round-trip
    magic, clen, dlen, sha = struct.unpack_from('<8sQQ32s', container)
    assert magic == b'P13LZ001' and len(container) == 56 + clen and dlen == len(raw_payload) and sha == raw_sha

    fd_bytes = args.fd.read_bytes()
    dtb_bytes = args.dtb.read_bytes()
    kernel_gz_dtb = out_dir / 'kernel.gz-dtb'
    kernel_gz_dtb.write_bytes(gzip.compress(fd_bytes, mtime=0) + dtb_bytes)

    cmd = [
        sys.executable,
        str(args.mkbootimg),
        '--kernel', str(kernel_gz_dtb),
        '--ramdisk', str(container_path),
        '--base', '0',
        '--kernel_offset', '0x8000',
        '--ramdisk_offset', '0x1000000',
        '--tags_offset', '0x100',
        '--pagesize', '4096',
        '--header_version', '0',
        '-o', str(args.output),
    ]
    subprocess.run(cmd, check=True)

    boot_bytes = args.output.read_bytes()
    assert boot_bytes[:8] == b'ANDROID!', 'Generated boot image missing ANDROID! magic'
    receipt = {
        'result': 'BOOTIMG_PACK_PASS',
        'image': str(args.output),
        'bytes': len(boot_bytes),
        'sha256': sha256_bytes(boot_bytes),
        'firmware_sha256': sha256_bytes(fd_bytes),
        'dtb_sha256': sha256_bytes(dtb_bytes),
        'payload_raw_bytes': len(raw_payload),
        'payload_raw_sha256': raw_sha.hex(),
        'payload_container_bytes': len(container),
        'payload_container_sha256': sha256_bytes(container),
        'hardware_tested': False,
    }
    receipt_path = out_dir / 'boot-cheeseburger.json'
    receipt_path.write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps(receipt, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
