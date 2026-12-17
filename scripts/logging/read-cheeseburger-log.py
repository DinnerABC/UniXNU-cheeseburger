#!/usr/bin/env python3
"""Read the pinned SHLOG001 persistent log window from root Recovery. Never writes phone storage.

Unified with official sheng logging (read-sheng-log.py --decode) + cheeseburger
heartbeat and effective-evidence analysis. Targets current sda18 (LogWindowConfig.h).
"""
from pathlib import Path
import argparse
import datetime
import hashlib
import json
import os
import runpy
import shutil
import subprocess
import sys

import heartbeat_record

R = Path(__file__).resolve().parents[2]
# Matches package/BoardRuntime/LogWindowConfig.h (live sda18 GPT on device 3b25cc7c)
DEFAULT_PARTITION = '/dev/block/sda18'
USERDATA_FIRST_LBA = 4558848
LOG_FIRST_LBA = 7180288
LOG_OFFSET_BLOCKS = LOG_FIRST_LBA - USERDATA_FIRST_LBA  # 2621440 (10 GiB)
LOG_BLOCKS = 8192                                       # 32 MiB
LOG_BYTES = LOG_BLOCKS * 4096


def find_adb():
    for candidate in ('/opt/homebrew/bin/adb', shutil.which('adb')):
        if candidate and Path(candidate).is_file():
            return str(candidate)
    raise SystemExit('Missing adb binary (expected /opt/homebrew/bin/adb)')


def find_sheng_decoder():
    candidates = [
        Path('/Volumes/Data/sheng-unixnu/UniXNU-sheng/scripts/read-sheng-log.py'),
        R.parent / 'upstream/UniXNU-sheng/scripts/read-sheng-log.py',
    ]
    for p in candidates:
        if p.is_file():
            return p
    raise SystemExit('Missing official read-sheng-log.py decoder')


def adb_shell(adb, serial, cmd):
    args = [adb] + (['-s', serial] if serial else []) + ['shell', cmd]
    r = subprocess.run(args, capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        raise SystemExit(f'adb shell failed ({cmd}): {r.stderr.strip()}')
    return r.stdout.strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-s', '--serial', default='', help='optional adb device serial')
    parser.add_argument('--partition', default=DEFAULT_PARTITION, help='userdata block device path')
    parser.add_argument('--out-root', type=Path, default=R / 'out/persistent-logs',
                        help='directory where timestamped log runs are stored')
    args = parser.parse_args()

    adb = find_adb()
    decoder = find_sheng_decoder()

    dev = adb_shell(adb, args.serial, 'getprop ro.product.device')
    if dev != 'cheeseburger':
        raise SystemExit(f'Unexpected device {dev!r}; expected cheeseburger')
    ud_link = adb_shell(adb, args.serial, 'readlink -f /dev/block/bootdevice/by-name/userdata')
    if ud_link != args.partition:
        raise SystemExit(f'userdata symlink is {ud_link!r}, expected {args.partition!r}')
    part_name = Path(args.partition).name
    start_512 = int(adb_shell(adb, args.serial, f'cat /sys/class/block/{part_name}/start'))
    if start_512 * 512 != USERDATA_FIRST_LBA * 4096:
        raise SystemExit(
            f'{part_name} start={start_512}*512 does not match LogWindowConfig.h ({USERDATA_FIRST_LBA}*4096)'
        )

    stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%SZ')
    out = args.out_root / stamp
    out.mkdir(parents=True, exist_ok=False, mode=0o755)

    dd_cmd = f'dd if={args.partition} bs=4096 skip={LOG_OFFSET_BLOCKS} count={LOG_BLOCKS} 2>/tmp/cb-read-log-stderr'
    cmd = [adb] + (['-s', args.serial] if args.serial else []) + ['exec-out', dd_cmd]
    result = subprocess.run(cmd, capture_output=True, timeout=120)
    raw = result.stdout
    (out / 'window.bin').write_bytes(raw)

    report = {
        'partition': args.partition,
        'userdata_first_lba': USERDATA_FIRST_LBA,
        'absolute_first_lba': LOG_FIRST_LBA,
        'offset_blocks': LOG_OFFSET_BLOCKS,
        'blocks': LOG_BLOCKS,
        'bytes': len(raw),
        'sha256': hashlib.sha256(raw).hexdigest(),
        'partition_reads_only': True,
        'read_returncode': result.returncode,
        'read_stderr': result.stderr.decode(errors='replace'),
    }

    analyzer = runpy.run_path(str(R / 'scripts/logging/analyze-cheeseburger-run.py'))
    try:
        if result.returncode or len(raw) != LOG_BYTES:
            raise ValueError(f'failed or truncated authorized window read (got {len(raw)} bytes, expected {LOG_BYTES})')
        header = analyzer['window_header'](raw)
        if header['first_lba'] != LOG_FIRST_LBA or header['window_blocks'] != LOG_BLOCKS:
            raise ValueError(
                f"committed header LBA/blocks ({header['first_lba']}/{header['window_blocks']}) "
                f"does not match pinned region ({LOG_FIRST_LBA}/{LOG_BLOCKS})"
            )
    except ValueError as error:
        report.update(result='NO_VALID_COMMITTED_LOG_HEADER', validation_error=str(error))
        (out / 'retrieval.json').write_text(json.dumps(report, indent=2) + '\n')
        effective = analyzer['analyze'](out)
        effective.update(effective=False, reason=str(error))
        analyzer['save_report'](out, effective)
        print(json.dumps(report, indent=2))
        print('Saved (no valid header):', out)
        return 2

    report.update(
        msg_blocks=header['msg_blocks'],
        slot_blocks=header['slot_blocks'],
        slot_count=header['slot_count'],
        slots_written=header['slots_written'],
        ring_overwritten=max(0, header['slots_written'] - header['slot_count']),
        result='BOUNDED_LOG_WINDOW_READ_PASS',
        boot_id=hex(header['boot_id']),
        uptime_s=header['uptime_s'],
        rounds=header['rounds'],
        write_errors=header['write_errors'],
        state=header['state'],
        tag=header['tag'],
    )
    free_first = header['slot_first'] + header['slot_blocks'] * header['slot_count']
    heartbeat = heartbeat_record.collect(raw, header['boot_id'], free_first, header['window_blocks'] - free_first)
    heartbeat['last'] = heartbeat['records'][-1] if heartbeat['records'] else None
    report['heartbeat'] = heartbeat

    decode = subprocess.run(
        [sys.executable, str(decoder), '--decode', str(out / 'window.bin'), '--out', str(out / 'decoded')]
    )
    report['decoder_returncode'] = decode.returncode
    (out / 'retrieval.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))
    print('Saved:', out)
    analyzer['save_report'](out, analyzer['analyze'](out))
    print('Additional analysis saved:', out / 'EFFECTIVE_EVIDENCE.md')
    return 0 if decode.returncode == 0 else 2


if __name__ == '__main__':
    raise SystemExit(main())
