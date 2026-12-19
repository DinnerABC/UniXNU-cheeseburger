#!/usr/bin/env python3
"""Build the iOS 16.7.16 (20H392) userland GPU addon (NGPUADD2) and 3-module
trustcache for OnePlus 5 (cheeseburger).

Components packaged into out/ios16-gpuaddon/kernel.macho.gpuaddon:
  1. bin/adrenoprobed (arm64-apple-ios16.0)
  2. addons/NativeAdrenoMetal.bundle/
       - Info.plist (MinimumOSVersion=16.0, NSPrincipalClass=NativeAdrenoMetalDevice16)
       - NativeAdrenoMetal16 (iOS 16.7.16-qualified adapter + entry bundle)
       - NativeAdrenoMetalBackend (prebuilt CBMetal* desktop backend)
       - QcomGPUCompiler.dylib (relocated to @loader_path/libLLVM16Compat.dylib)
       - libLLVM16Compat.dylib (re-exports /usr/lib/libLLVM.dylib + 15 LLVM shims)
  3. daemons/org.cheeseburger.adrenoprobed.plist

All 5 Mach-O binaries are ad-hoc signed with 4 KiB pages and their sorted
CDHashes are appended as engineering module #2 after the two unchanged 20H392
Apple static trustcache modules.
"""
from __future__ import annotations

import hashlib
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

ENV = dict(os.environ, DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer")
ROOT = Path("/Volumes/Data/cheeseburger-unixnu")
DEVICE = ROOT / "UniXNU-cheeseburger"
OUT = ROOT / "out/ios16-gpuaddon"
PREBUILT = OUT / ".prebuilt"
ORIGINAL_TC = ROOT / "UniXNU/out/ipsw/20H392/20H392-static-system-trustcache.bundle"
ORIGINAL_TC_SHA = "eb1475f643f45a974ebd40596f6e2b1cdf40205d2ca3c6094d774886099399c3"
DAEMON_ID = "org.cheeseburger.adrenoprobed"

REQUIRED_LLVM_SHIMS = [
    "_LLVMBuildCall2",
    "_LLVMBuildGEP2",
    "_LLVMBuildLoad2",
    "_LLVMCreatePassBuilderOptions",
    "_LLVMDisposeErrorMessage",
    "_LLVMDisposePassBuilderOptions",
    "_LLVMGetAtomicRMWBinOp",
    "_LLVMGetCalledFunctionType",
    "_LLVMGetErrorMessage",
    "_LLVMGetGEPSourceElementType",
    "_LLVMGetMaskValue",
    "_LLVMGetPoison",
    "_LLVMGlobalGetValueType",
    "_LLVMIsPoison",
    "_LLVMRunPasses",
]

LIBLLVM_TBD = """--- !tapi-tbd
tbd-version:     4
targets:         [ arm64-ios ]
install-name:    '/usr/lib/libLLVM.dylib'
current-version: 1.0.0
compatibility-version: 1.0.0
exports:
  - targets: [ arm64-ios ]
    symbols:
      - _LLVMBuildCall
      - _LLVMBuildGEP
      - _LLVMBuildLoad
      - _LLVMTypeOf
      - _LLVMGetElementType
      - _LLVMGetOperand
      - _LLVMGetCalledValue
      - _LLVMGetUndef
      - _LLVMPrintValueToString
      - _LLVMDisposeMessage
...
"""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sdk_path() -> str:
    return subprocess.check_output(
        ["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True, env=ENV
    ).strip()


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def sign_and_cdhash(target: Path, identifier: str | None = None, entitlements: Path | None = None) -> str:
    cmd = ["codesign", "--force", "--sign", "-", "--pagesize", "4096"]
    if identifier:
        cmd += ["--identifier", identifier]
    if entitlements:
        cmd += ["--entitlements", str(entitlements)]
    cmd.append(str(target))
    subprocess.run(cmd, check=True, env=ENV)
    subprocess.run(["codesign", "--verify", "--strict", str(target)], check=True, env=ENV)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(target)],
        capture_output=True,
        text=True,
        check=True,
        env=ENV,
    ).stderr
    if "Page size=4096" not in detail:
        sys.exit(f"signature on {target} is not 4 KiB page-sized")
    for line in detail.splitlines():
        if line.startswith("CDHash="):
            h = line.split("=", 1)[1].strip()
            if len(h) == 40:
                return h
    sys.exit(f"failed to extract CDHash for {target}")


def valid_like_loader(data: bytes) -> bool:
    count = struct.unpack_from("<I", data)[0]
    if not 0 < count <= 128:
        return False
    for index in range(count):
        start = struct.unpack_from("<I", data, 4 + 4 * index)[0]
        end = struct.unpack_from("<I", data, 8 + 4 * index)[0] if index + 1 < count else len(data)
        if (
            start < 4 + 4 * count
            or start & 3
            or end > len(data)
            or end - start < 24
            or struct.unpack_from("<I", data, start)[0] != 2
        ):
            return False
        entries = struct.unpack_from("<I", data, start + 20)[0]
        if end - start != 24 + entries * 24:
            return False
        for entry in range(entries):
            at = start + 24 + entry * 24
            if not 1 <= data[at + 20] <= 4 or (entry and data[at - 24 : at - 4] >= data[at : at + 20]):
                return False
    return True


def ensure_prebuilt() -> tuple[Path, Path]:
    PREBUILT.mkdir(parents=True, exist_ok=True)
    saved_backend = PREBUILT / "NativeAdrenoMetalBackend"
    saved_compiler = PREBUILT / "QcomGPUCompiler.dylib"
    existing_bundle = OUT / "NativeAdrenoMetal.bundle"
    if not saved_backend.is_file():
        src = existing_bundle / "NativeAdrenoMetalBackend"
        if not src.is_file():
            src = existing_bundle / "NativeAdrenoMetal"
        if not src.is_file():
            sys.exit("missing prebuilt NativeAdrenoMetal backend")
        shutil.copy2(src, saved_backend)
    if not saved_compiler.is_file():
        src = existing_bundle / "QcomGPUCompiler.dylib"
        if not src.is_file():
            sys.exit("missing prebuilt QcomGPUCompiler.dylib")
        shutil.copy2(src, saved_compiler)
    return saved_backend, saved_compiler


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    saved_backend, saved_compiler = ensure_prebuilt()
    sdk = sdk_path()

    # 1. Build adrenoprobed for arm64-apple-ios16.0
    entitlements = OUT / "adrenoprobed-entitlements.plist"
    entitlements.write_bytes(
        plistlib.dumps(
            {
                "com.apple.private.security.no-container": True,
                "com.apple.security.iokit-user-client-class": ["AGXDeviceUserClient"],
            }
        )
    )
    daemon = OUT / "adrenoprobed"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-target",
            "arm64-apple-ios16.0",
            "-isysroot",
            sdk,
            "-std=c++17",
            "-O2",
            "-fno-exceptions",
            "-fno-rtti",
            "-I",
            str(DEVICE / "package/BoardRuntime"),
            str(DEVICE / "package/Userland/adrenoprobed.cpp"),
            "-framework",
            "IOKit",
            "-o",
            str(daemon),
        ],
        check=True,
        env=ENV,
    )
    daemon_cdhash = sign_and_cdhash(daemon, identifier=DAEMON_ID, entitlements=entitlements)

    # 2. Rebuild NativeAdrenoMetal.bundle cleanly
    bundle = OUT / "NativeAdrenoMetal.bundle"
    shutil.rmtree(bundle, ignore_errors=True)
    bundle.mkdir(parents=True)

    # 2a. Build libLLVM16Compat.dylib re-exporting /usr/lib/libLLVM.dylib
    llvm_compat = bundle / "libLLVM16Compat.dylib"
    with tempfile.TemporaryDirectory(prefix="llvm16-tbd-") as tmp:
        tbd = Path(tmp) / "libLLVM.tbd"
        tbd.write_text(LIBLLVM_TBD)
        subprocess.run(
            [
                "xcrun",
                "clang",
                "-target",
                "arm64-apple-ios16.0",
                "-isysroot",
                sdk,
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-dynamiclib",
                "-Wl,-install_name,@loader_path/libLLVM16Compat.dylib",
                f"-Wl,-reexport_library,{tbd}",
                str(DEVICE / "package/Userland/libLLVM16Compat.c"),
                "-o",
                str(llvm_compat),
            ],
            check=True,
            env=ENV,
        )
    otool_l = subprocess.check_output(["otool", "-l", str(llvm_compat)], text=True)
    if "LC_REEXPORT_DYLIB" not in otool_l or "/usr/lib/libLLVM.dylib" not in otool_l:
        sys.exit("libLLVM16Compat.dylib missing LC_REEXPORT_DYLIB /usr/lib/libLLVM.dylib")
    exports = set(
        line.split()[-1]
        for line in subprocess.check_output(["nm", "-gU", str(llvm_compat)], text=True).splitlines()
        if line.strip()
    )
    missing_shims = [s for s in REQUIRED_LLVM_SHIMS if s not in exports]
    if missing_shims:
        sys.exit(f"libLLVM16Compat.dylib missing shims: {missing_shims}")
    llvm_compat_cdhash = sign_and_cdhash(llvm_compat, identifier="org.cheeseburger.libLLVM16Compat")

    # 2b. Copy & relocate QcomGPUCompiler.dylib -> @loader_path/libLLVM16Compat.dylib
    compiler = bundle / "QcomGPUCompiler.dylib"
    shutil.copy2(saved_compiler, compiler)
    subprocess.run(
        [
            "install_name_tool",
            "-change",
            "/usr/lib/libLLVM.dylib",
            "@loader_path/libLLVM16Compat.dylib",
            str(compiler),
        ],
        check=True,
        env=ENV,
    )
    compiler_deps = subprocess.check_output(["otool", "-L", str(compiler)], text=True)
    if "/usr/lib/libLLVM.dylib" in compiler_deps or "@loader_path/libLLVM16Compat.dylib" not in compiler_deps:
        sys.exit(f"QcomGPUCompiler.dylib relocation failed:\n{compiler_deps}")
    compiler_cdhash = sign_and_cdhash(compiler, identifier="org.cheeseburger.QcomGPUCompiler")

    # 2c. Copy & sign NativeAdrenoMetalBackend
    backend = bundle / "NativeAdrenoMetalBackend"
    shutil.copy2(saved_backend, backend)
    backend_cdhash = sign_and_cdhash(backend, identifier="org.cheeseburger.NativeAdrenoMetalBackend")

    # 2d. Build NativeAdrenoMetal16 entry + iOS 16.7.16-qualified adapter bundle
    plugin_exe = bundle / "NativeAdrenoMetal16"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-target",
            "arm64-apple-ios16.0",
            "-isysroot",
            sdk,
            "-std=c++17",
            "-fobjc-arc",
            "-O2",
            "-fno-exceptions",
            "-fno-rtti",
            "-DNATIVE540_TARGET_METAL=1",
            "-DNATIVE540_IOS16_ADAPTER=1",
            "-I",
            str(DEVICE / "package/BoardRuntime"),
            "-I",
            str(DEVICE / "package/Userland"),
            "-bundle",
            str(DEVICE / "package/Userland/NativeAdrenoMetal16Entry.mm"),
            str(DEVICE / "package/Userland/NativeMetal540DeviceAdapter.mm"),
            str(DEVICE / "package/Userland/NativeMetal540Capabilities.mm"),
            str(DEVICE / "package/Userland/NativeMetal540ProtocolAudit.mm"),
            str(DEVICE / "package/Userland/NativeMetal540UnknownSelector.cpp"),
            "-framework",
            "Foundation",
            "-framework",
            "IOKit",
            "-framework",
            "Metal",
            "-framework",
            "IOSurface",
            "-o",
            str(plugin_exe),
        ],
        check=True,
        env=ENV,
    )
    subprocess.run(["strip", "-x", str(plugin_exe)], check=True, env=ENV)
    (bundle / "Info.plist").write_bytes(
        plistlib.dumps(
            {
                "CFBundleIdentifier": "org.cheeseburger.NativeAdrenoMetal",
                "CFBundleExecutable": "NativeAdrenoMetal16",
                "CFBundlePackageType": "BNDL",
                "CFBundleVersion": "1",
                "MinimumOSVersion": "16.0",
                "NSPrincipalClass": "NativeAdrenoMetalDevice16",
            },
            fmt=plistlib.FMT_XML,
        )
    )
    plugin_cdhash = sign_and_cdhash(bundle, identifier="org.cheeseburger.NativeAdrenoMetal")

    # 3. Launchd job plist
    job_plist = OUT / f"{DAEMON_ID}.plist"
    job_plist.write_bytes(
        plistlib.dumps(
            {
                "Label": DAEMON_ID,
                "ProgramArguments": ["/private/var/mobile/ngpu/bin/adrenoprobed"],
                "RunAtLoad": True,
                "KeepAlive": False,
                "UserName": "root",
                "ThrottleInterval": 30,
                "LimitLoadToSessionType": "System",
                "ProcessType": "Interactive",
                "StandardErrorPath": "/dev/null",
            },
            fmt=plistlib.FMT_XML,
        )
    )

    # 4. Pack NGPUADD2 gpuaddon
    exec_names = {
        "NativeAdrenoMetal16",
        "NativeAdrenoMetalBackend",
        "QcomGPUCompiler.dylib",
        "libLLVM16Compat.dylib",
    }
    files: list[tuple[str, int, bytes]] = [("bin/adrenoprobed", 0o755, daemon.read_bytes())]
    for path in sorted(bundle.rglob("*")):
        if path.is_file() and not path.is_symlink():
            rel = path.relative_to(bundle).as_posix()
            mode = 0o755 if rel in exec_names else 0o644
            files.append((f"addons/NativeAdrenoMetal.bundle/{rel}", mode, path.read_bytes()))
    files.append((f"daemons/{DAEMON_ID}.plist", 0o644, job_plist.read_bytes()))

    entries = []
    for path_str, mode, data in files:
        raw = path_str.encode() + b"\0"
        if len(raw) > 160:
            sys.exit(f"addon path too long: {path_str}")
        packed = zlib.compress(data, 9)
        entries.append(
            struct.pack("<IIQQ", len(raw), mode, len(data), len(packed)) + pad8(raw) + pad8(packed)
        )
    body = b"".join(entries)
    addon = struct.pack("<8sIIQ", b"NGPUADD2", len(files), 0, 24 + len(body)) + body
    (OUT / "kernel.macho.gpuaddon").write_bytes(addon)

    # 5. Build 3-module 20H392 trustcache (2 unchanged Apple modules + 5 owner CDHashes)
    original = ORIGINAL_TC.read_bytes()
    if sha256_bytes(original) != ORIGINAL_TC_SHA:
        sys.exit("20H392 original trustcache SHA-256 mismatch")
    count = struct.unpack_from("<I", original)[0]
    offsets = struct.unpack_from("<2I", original, 4)
    if count != 2:
        sys.exit("expected exactly 2 Apple modules in 20H392 trustcache")
    originals = [original[offsets[0] : offsets[1]], original[offsets[1] :]]
    own_cdhashes = sorted(
        {daemon_cdhash, plugin_cdhash, backend_cdhash, compiler_cdhash, llvm_compat_cdhash}
    )
    hashes = [bytes.fromhex(h) for h in own_cdhashes]
    own = struct.pack(
        "<I16sI",
        2,
        uuid.uuid5(uuid.NAMESPACE_URL, "org.cheeseburger.adreno.ios16:" + plugin_cdhash).bytes,
        len(hashes),
    ) + b"".join(h + bytes([2, 0, 0, 0]) for h in hashes)
    modules = [*originals, own]
    cursor, starts = 16, []
    for mod in modules:
        starts.append(cursor)
        cursor += len(mod)
    tc_bundle = struct.pack("<4I", len(modules), *starts) + b"".join(modules)
    if not valid_like_loader(tc_bundle):
        sys.exit("trustcache bundle failed loader validation")
    (OUT / "kernel.macho.trustcache").write_bytes(tc_bundle)

    report = {
        "result": "IOS16_GPUADDON_BUILD_PASS",
        "daemon_sha256": sha256_bytes(daemon.read_bytes()),
        "daemon_cdhash": daemon_cdhash,
        "plugin_sha256": sha256_bytes(plugin_exe.read_bytes()),
        "plugin_cdhash": plugin_cdhash,
        "backend_sha256": sha256_bytes(backend.read_bytes()),
        "backend_cdhash": backend_cdhash,
        "compiler_sha256": sha256_bytes(compiler.read_bytes()),
        "compiler_cdhash": compiler_cdhash,
        "llvm_compat_sha256": sha256_bytes(llvm_compat.read_bytes()),
        "llvm_compat_cdhash": llvm_compat_cdhash,
        "addon_bytes": len(addon),
        "addon_sha256": sha256_bytes(addon),
        "addon_files": [f[0] for f in files],
        "trustcache_bytes": len(tc_bundle),
        "trustcache_sha256": sha256_bytes(tc_bundle),
        "trustcache_modules": len(modules),
        "trust_original_sha256": ORIGINAL_TC_SHA,
        "trust_own_cdhashes_sorted": own_cdhashes,
    }
    (OUT / "build.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
