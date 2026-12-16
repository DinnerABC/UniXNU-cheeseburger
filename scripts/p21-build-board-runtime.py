#!/usr/bin/env python3
"""Rebuild the board source closure against the official UniXNU kernel records."""
from pathlib import Path
import hashlib
import json
import os
import shutil
import subprocess
import sys

def resolve_device_root():
    for env_key in ('UNIXNU_DEVICE', 'P21_BOARD_ROOT'):
        val = os.environ.get(env_key)
        if val:
            return Path(val).resolve()
    entry = Path(__file__).resolve().parents[1]
    if (entry / 'board.toml').is_file():
        return entry
    kit_link = entry / 'kits/cheeseburger'
    if kit_link.exists():
        return kit_link.resolve().parent
    return entry

def resolve_tree_root(device_root):
    cwd = Path.cwd()
    if (cwd / 'build/xnu').exists() or (cwd / 'kits/VerifiedRoot').exists():
        return cwd
    env_tree = os.environ.get('UNIXNU_TREE')
    if env_tree:
        return Path(env_tree).resolve()
    return device_root.parent / 'UniXNU/out/cheeseburger/ipados-17.7.11-21H461/cheeseburger/tree'

def find_llvm_tool(name):
    for candidate in (f'/opt/homebrew/opt/llvm/bin/{name}', shutil.which(name)):
        if candidate and Path(candidate).is_file():
            return str(candidate)
    raise SystemExit(f'Missing required LLVM tool: {name}')

R = resolve_device_root()
T = resolve_tree_root(R)
B = T / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
S = R / 'package/BoardRuntime'
O = T / 'build/cheeseburger-runtime'
O.mkdir(parents=True, exist_ok=True)

U_VR = T / 'kits/VerifiedRoot'
if not U_VR.is_dir():
    U_VR = R.parent / 'UniXNU/kits/VerifiedRoot'

POLICIES = Path(os.environ.get('UNIXNU_POLICIES_DIR') or (R.parent / 'inputs/policies')).resolve()
LLVM_OBJCOPY = find_llvm_tool('llvm-objcopy')

ENV = dict(
    os.environ,
    DEVELOPER_DIR=os.environ.get('DEVELOPER_DIR', '/Applications/Xcode.app/Contents/Developer'),
    PATH='/opt/homebrew/opt/python@3.13/libexec/bin:/opt/homebrew/opt/llvm/bin:' + os.environ.get('PATH', ''),
    UNIXNU_DEVICE=str(R),
    UNIXNU_RUNTIME_BUILD_DIR=str(O),
)

records = {}
for lang, name in [
    ('c', 'osfmk/DEVELOPMENT/startup.o.json'),
    ('cpp', 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'),
    ('bsd', 'bsd/DEVELOPMENT/kern_exec.o.json'),
]:
    records[lang] = json.loads((B / name).read_text().strip().rstrip(','))

# Qualified original ABI declarations come from UniXNU's build/storage-abi.
abi = O / 'abi/IOKit/storage'
abi.mkdir(parents=True, exist_ok=True)
storage_headers_dir = T / 'build/storage-abi/include/IOKit/storage'
if not storage_headers_dir.is_dir():
    raise SystemExit(f'Missing prepared storage ABI headers: {storage_headers_dir} (ensure component:RamBlock runs before this script)')
for p in storage_headers_dir.glob('*.h'):
    shutil.copy2(p, abi / p.name)
shutil.copy2(T / 'build/storage-abi/include/TargetConditionals.h', O / 'abi/TargetConditionals.h')

def run(cmd, label, cwd=None):
    result = subprocess.run([str(v) for v in cmd], cwd=cwd, env=ENV, capture_output=True, text=True)
    p = O / (label + '.log')
    if p.exists() and p.read_text() != result.stdout + result.stderr:
        old = O / (label + '-previous-' + hashlib.sha256(p.read_bytes()).hexdigest()[:12] + '.log')
        shutil.copy2(p, old)
    p.write_text(result.stdout + result.stderr)
    if result.returncode:
        raise SystemExit(label + ':\n' + result.stdout[-1800:] + result.stderr[-3500:])

compiled = []
commands = []

def compile_unit(src, name=None, flags=(), late=False):
    src = Path(src)
    name = name or src.stem
    obj = O / (name + '.o')
    lang = 'cpp' if src.suffix == '.cpp' else 'c'
    rec = records['bsd' if src.stem in ['BootWatchdogPolicy', 'BootLog', 'verified_root', 'xnu_crypto'] else lang]
    args = rec['arguments']
    cmd = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == rec['file']:
            cmd.append(str(src))
        elif a == '-o':
            cmd += ['-o', str(obj)]
            i += 1
        elif a in ('-MF', '-MJ', '-MT'):
            i += 1
        elif a not in ('-MD', '-MMD', '-MP'):
            cmd.append(a)
        i += 1
    cmd += [
        '-I', str(S),
        '-I', str(S / 'sheng/Adreno740'),
        '-I', str(S / 'sheng/kits/ArmSmmu4K'),
        '-I', str(S / 'sheng/kits/AdrenoPM4'),
        '-I', str(O / 'abi'),
        '-I', str(T / '.cache/xnu-work/osfmk'),
        '-I', str(U_VR / 'include'),
        '-Wno-error',
        '-mgeneral-regs-only',
        *flags,
    ]
    run(cmd, name + '-compile', rec['directory'])
    try:
        rel_src = str(src.relative_to(R))
    except ValueError:
        rel_src = str(src)
    commands.append({
        'source': rel_src,
        'source_sha256': hashlib.sha256(src.read_bytes()).hexdigest(),
        'command': cmd,
        'cwd': rec['directory'],
        'object_sha256': hashlib.sha256(obj.read_bytes()).hexdigest(),
    })
    if late:
        transformed = O / (name + '.late.o')
        run(
            [LLVM_OBJCOPY, '--remove-section=__DATA,__mod_init_func',
             '--globalize-symbol=__GLOBAL__sub_I_' + src.name, obj, transformed],
            name + '-late',
        )
        obj = transformed
    compiled.append(obj)
    return obj

cpp = [
    'IOKitMatchTrace', 'NativeUfs', 'CheeseburgerPlatformPower', 'NativeRamBlock',
    'RamLateRegistration', 'MediaInventory', 'DataActivation', 'RootAuth', 'CacheAuth',
    'NativeLegacyDisplay', 'NativeGOPPresenter', 'LegacyDisplayProbe', 'HidInputProbe',
    'NativeHidInput', 'CheeseburgerButtons', 'CheeseburgerTouch', 'BoardBootArgs',
    'CheeseburgerUsb', 'CheeseburgerDispProbe', 'CheeseburgerGpuProbe', 'CheeseburgerGpuSmmu',
    'CheeseburgerGpuSmmu4K', 'CheeseburgerGpuCp', 'CheeseburgerGpuService',
    'CheeseburgerDpuScanout', 'CheeseburgerGpuAccelerator', 'CheeseburgerGpuPas',
    'CheeseburgerAutoReset', 'NativeKeyStoreEvents', 'KeyStoreProbe', 'KeyStoreFixture',
]
late = {
    'NativeUfs', 'CheeseburgerPlatformPower', 'NativeRamBlock', 'NativeLegacyDisplay',
    'NativeGOPPresenter', 'NativeHidInput', 'NativeKeyStoreEvents', 'CheeseburgerGpuService',
    'CheeseburgerGpuAccelerator',
}
for n in cpp:
    compile_unit(S / (n + '.cpp'), flags=['-DUNIXNU_HID_TOUCH_SOURCE=1'] if n == 'NativeHidInput' else [], late=n in late)

# Hardware-independent VM/BO/ring/submit layer (sheng/Adreno740) and ArmSmmu4K/AdrenoPM4 kits.
A740 = S / 'sheng/Adreno740'
KITS = S / 'sheng/kits'
A740I = ['-I', str(A740), '-I', str(KITS / 'ArmSmmu4K'), '-I', str(KITS / 'AdrenoPM4')]
for n in [
    'NativeAdrenoMemory', 'NativeAdrenoVm', 'NativeAdrenoSmmuContext', 'NativeAdrenoRing',
    'NativeAdrenoSubmit', 'NativeAdrenoSha256', 'NativeAdrenoTimer', 'NativeAdrenoCpu',
    'NativeAdrenoSmmuMemory',
]:
    compile_unit(A740 / (n + '.cpp'), name='a740-' + n, flags=A740I)
for p in sorted([q for q in list((KITS / 'ArmSmmu4K').glob('*.c')) + list((KITS / 'AdrenoPM4').glob('*.c')) if not q.stem.startswith('test_')]):
    compile_unit(p, name='a740-' + p.parent.name + '-' + p.stem, flags=A740I)

for n in [
    'BootWatchdogPolicy', 'ObserverAnchor', 'CompactObserver', 'DisplayObservation',
    'BootProcessProbe', 'P20ExitProbe', 'BootFaultProbe', 'StartupWaitProbe',
    'CheeseburgerLaunchdCache',
]:
    compile_unit(S / (n + '.c'))

subprocess.run([sys.executable, str(R / 'scripts/p21-select-official-log-reports.py'), *[str(x) for x in compiled]], env=ENV, check=True)
compile_unit(S / 'BootLog.c')

for n in ['verified_root', 'xnu_crypto']:
    p = U_VR / ('src/verified_root.c' if n == 'verified_root' else 'adapters/xnu_crypto.c')
    compile_unit(p)

# Emit each unique original superclass alias once; reject conflicting addresses.
bindings = {}
binding_sources = []
for n in ['display', 'hid', 'pmgr', 'ufs', 'ram', 'accelerator']:
    src = S / (n + '-original-bindings.S')
    binding_sources.append({'source': str(src.relative_to(R)), 'sha256': hashlib.sha256(src.read_bytes()).hexdigest()})
    for line in src.read_text().splitlines():
        if line.startswith('.set '):
            symbol, address = line[5:].split(',', 1)
            address = int(address.strip(), 0)
            if symbol in bindings and bindings[symbol] != address:
                raise SystemExit('Conflicting original binding: ' + symbol)
            bindings[symbol] = address
src = O / 'original-bindings.S'
src.write_text(''.join('.globl ' + s + '\n.set ' + s + ', ' + hex(a) + '\n' for s, a in sorted(bindings.items())))
obj = O / 'original-bindings.o'
run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-c', src, '-o', obj], 'original-bindings')
compiled.append(obj)
(O / 'original-bindings.json').write_text(json.dumps({
    'sources': binding_sources,
    'unique_aliases': len(bindings),
    'conflicts': 0,
    'aliases': {s: hex(a) for s, a in bindings.items()},
}, indent=2) + '\n')

# Recompile the unchanged signed policy inputs from workspace inputs/policies: never regenerate keys/manifests.
os_manifest = POLICIES / 'OS/manifest.bin'
sysos_manifest = POLICIES / 'SystemOS/manifest.bin'
trusted_key = POLICIES / 'OS/trusted-key.bin'
for req in (os_manifest, sysos_manifest, trusted_key):
    if not req.is_file():
        raise SystemExit(f'Missing verified policy input: {req} (set UNIXNU_POLICIES_DIR if stored elsewhere)')
policy = O / 'inputs.S'
policy.write_text(
    '.section __DATA_CONST,__const\n'
    '.balign 8\n'
    '.globl _verified_root_os_manifest\n'
    '_verified_root_os_manifest:\n'
    f'.incbin "{os_manifest}"\n'
    '.balign 8\n'
    '.globl _verified_root_systemos_manifest\n'
    '_verified_root_systemos_manifest:\n'
    f'.incbin "{sysos_manifest}"\n'
    '.balign 8\n'
    '.globl _verified_root_key\n'
    '_verified_root_key:\n'
    f'.incbin "{trusted_key}"\n'
    '.balign 8\n'
    '.globl _verified_root_policies,_verified_root_policy_count\n'
    '_verified_root_policies:\n'
    f'.quad _verified_root_os_manifest, {os_manifest.stat().st_size}\n'
    f'.quad _verified_root_systemos_manifest, {sysos_manifest.stat().st_size}\n'
    '_verified_root_policy_count:\n'
    '.quad 2\n'
)
obj = O / 'verified-policy.o'
run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-c', policy, '-o', obj], 'verified-policy')
compiled.append(obj)

archive = O / 'libCheeseburgerRuntime.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, *compiled], 'archive')

(O / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')
(O / 'result.json').write_text(json.dumps({
    'result': 'BOARD_RUNTIME_SOURCE_BUILD_PASS',
    'objects': len(compiled),
    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    'old_objects_reused': False,
    'touch_producer': 'CheeseburgerTouch QUP5/RMI4 F12; opt-in, hardware unverified',
    'hardware_tested': False,
}, indent=2) + '\n')

dest = T / 'build/native-legacy-display'
dest.mkdir(parents=True, exist_ok=True)
shutil.copy2(archive, dest / 'libNativeLegacyDisplay.late.a')
report = {
    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    'source_sha256': {
        'kits/cheeseburger/' + str(Path(x['source']).relative_to('package')): x['source_sha256']
        for x in commands if x['source'].startswith('package/')
    },
    'objects_rebuilt': len(compiled),
    'old_objects_reused': False,
}
(dest / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print('Source-only board runtime built', len(compiled), 'objects')
