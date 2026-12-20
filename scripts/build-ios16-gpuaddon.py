#!/usr/bin/env python3
"""Build the iOS 16.7.16 (20H392) userland GPU addon (NGPUADD2) and 3-module
trustcache for OnePlus 5 (cheeseburger), based on upstream NativeMetal V2.

Components packaged into out/ios16-gpuaddon/kernel.macho.gpuaddon:
  1. bin/adrenoprobed (arm64-apple-ios16.0)
  2. addons/NativeAdrenoMetal.bundle/
       - Info.plist (MinimumOSVersion=16.0, NSPrincipalClass=NativeAdrenoMetalDevice)
       - NativeAdrenoMetal16 (upstream NativeMetal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm
         + C++20 NativeMetalV2A540Backend.cpp over CheeseburgerGpuService NativeAdrenoABI v1)
  3. daemons/org.cheeseburger.adrenoprobed.plist

All Mach-O binaries are ad-hoc signed with 4 KiB pages and their sorted
CDHashes are appended as engineering module #2 after the two unchanged 20H392
Apple static trustcache modules.
"""
from __future__ import annotations

import concurrent.futures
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
NATIVEMETAL = ROOT / "NativeMetal"
MESA_SRC = ROOT / ".cache/mesa-src"
MESA_BLD = ROOT / ".cache/mesa-build-ios16"
OUT = ROOT / "out/ios16-gpuaddon"
ORIGINAL_TC = ROOT / "UniXNU/out/ipsw/20H392/20H392-static-system-trustcache.bundle"
ORIGINAL_TC_SHA = "eb1475f643f45a974ebd40596f6e2b1cdf40205d2ca3c6094d774886099399c3"
DAEMON_ID = "org.cheeseburger.adrenoprobed"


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


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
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

    # 2. Rebuild NativeAdrenoMetal.bundle cleanly from upstream NativeMetal V2 + A540 backend
    bundle = OUT / "NativeAdrenoMetal.bundle"
    shutil.rmtree(bundle, ignore_errors=True)
    bundle.mkdir(parents=True)

    plugin_exe = bundle / "NativeAdrenoMetal16"
    nmv2_mm = NATIVEMETAL / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    air_dir = NATIVEMETAL / "cpp/air-to-nir"
    backend_cpp = DEVICE / "package/Userland/NativeMetalV2A540Backend.cpp"
    scanout_mm = DEVICE / "package/Userland/CheeseburgerGpuScanout.mm"
    if not nmv2_mm.is_file():
        sys.exit(f"missing upstream NativeAdrenoMetalV2.mm at {nmv2_mm}")
    if not backend_cpp.is_file():
        sys.exit(f"missing NativeMetalV2A540Backend.cpp at {backend_cpp}")
    if not scanout_mm.is_file():
        sys.exit(f"missing CheeseburgerGpuScanout.mm at {scanout_mm}")

    air_srcs = [
        "mtlb_parser.cpp",
        "bitcode_reader.cpp",
        "air_metadata.cpp",
        "air_to_nir.cpp",
        "ir3_pipeline.cpp",
        "air_to_nir_cabi.cpp",
        "air_cache.cpp",
    ]
    for fname in air_srcs:
        if not (air_dir / "src" / fname).is_file():
            sys.exit(f"missing upstream air-to-nir source {air_dir / 'src' / fname}")

    mesa_archives = [
        MESA_BLD / "src/freedreno/ir3/libfreedreno_ir3.a",
        MESA_BLD / "src/freedreno/isa/libir3encode.a",
        MESA_BLD / "src/freedreno/isa/libir3decode.a",
        MESA_BLD / "src/freedreno/common/libfreedreno_common.a",
        MESA_BLD / "src/compiler/nir/libnir.a",
        MESA_BLD / "src/compiler/isaspec/libisaspec.a",
        MESA_BLD / "src/compiler/libcompiler.a",
        MESA_BLD / "src/util/libmesa_util.a",
        MESA_BLD / "src/c11/impl/libmesa_util_c11.a",
        MESA_BLD / "src/util/libmesa_util_simd.a",
        MESA_BLD / "src/util/blake3/libblake3.a",
    ]
    for lib in mesa_archives:
        if not lib.is_file():
            sys.exit(f"missing cross-compiled iOS 16 Mesa archive {lib}")

    mesa_include_flags = [
        "-isystem", str(MESA_SRC / "include"),
        "-isystem", str(MESA_SRC / "src"),
        "-isystem", str(MESA_SRC / "src/compiler"),
        "-isystem", str(MESA_SRC / "src/compiler/nir"),
        "-isystem", str(MESA_SRC / "src/freedreno"),
        "-isystem", str(MESA_SRC / "src/freedreno/common"),
        "-isystem", str(MESA_SRC / "src/freedreno/ir3"),
        "-isystem", str(MESA_BLD / "src"),
        "-isystem", str(MESA_BLD / "src/compiler"),
        "-isystem", str(MESA_BLD / "src/compiler/nir"),
        "-isystem", str(MESA_BLD / "src/freedreno/ir3"),
        "-isystem", str(MESA_BLD / "src/freedreno/isa"),
    ]

    with tempfile.TemporaryDirectory(prefix="nmv2-a540-build-") as tmp:
        tmp_dir = Path(tmp)
        nmv2_obj = tmp_dir / "NativeAdrenoMetalV2.o"
        backend_obj = tmp_dir / "NativeMetalV2A540Backend.o"
        scanout_obj = tmp_dir / "CheeseburgerGpuScanout.o"
        air_objs = [tmp_dir / f"{fname}.o" for fname in air_srcs]

        compile_jobs: list[list[str]] = [
            [
                "xcrun",
                "clang++",
                "-target",
                "arm64-apple-ios16.0",
                "-isysroot",
                sdk,
                "-std=c++17",
                "-O2",
                "-fobjc-arc",
                "-DNM_V2_A540=1",
                "-I",
                str(NATIVEMETAL / "objc/NativeAdrenoMetalV2"),
                "-I",
                str(NATIVEMETAL / "schema/include"),
                "-I",
                str(NATIVEMETAL / "cpp/pm4-a740/include"),
                "-I",
                str(air_dir / "include"),
                "-c",
                str(nmv2_mm),
                "-o",
                str(nmv2_obj),
            ],
            [
                "xcrun",
                "clang++",
                "-target",
                "arm64-apple-ios16.0",
                "-isysroot",
                sdk,
                "-std=c++17",
                "-O2",
                "-Wall",
                "-Wextra",
                "-I",
                str(NATIVEMETAL / "objc/NativeAdrenoMetalV2"),
                "-I",
                str(NATIVEMETAL / "schema/include"),
                "-I",
                str(NATIVEMETAL / "cpp/pm4-a740/include"),
                "-I",
                str(DEVICE / "package/BoardRuntime"),
                "-isystem",
                str(MESA_BLD / "src/freedreno/registers/adreno"),
                "-c",
                str(backend_cpp),
                "-o",
                str(backend_obj),
            ],
            [
                "xcrun",
                "clang++",
                "-target",
                "arm64-apple-ios16.0",
                "-isysroot",
                sdk,
                "-std=c++17",
                "-O2",
                "-fobjc-arc",
                "-Wall",
                "-Wextra",
                "-I",
                str(DEVICE / "package/BoardRuntime"),
                "-c",
                str(scanout_mm),
                "-o",
                str(scanout_obj),
            ],
        ]
        for fname, obj in zip(air_srcs, air_objs):
            compile_jobs.append(
                [
                    "xcrun",
                    "clang++",
                    "-target",
                    "arm64-apple-ios16.0",
                    "-isysroot",
                    sdk,
                    "-std=c++17",
                    "-O2",
                    "-Wno-c++20-extensions",
                    "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
                    "-DNM_AIR_HAS_MESA=1",
                    "-DNDEBUG",
                    "-DUTIL_ARCH_LITTLE_ENDIAN=1",
                    "-DUTIL_ARCH_BIG_ENDIAN=0",
                    "-DHAVE_PTHREAD=1",
                    "-DHAVE_TIMESPEC_GET=1",
                    "-DHAVE_STRUCT_TIMESPEC=1",
                    "-I",
                    str(air_dir / "include"),
                    "-I",
                    str(air_dir / "src"),
                    *mesa_include_flags,
                    "-c",
                    str(air_dir / "src" / fname),
                    "-o",
                    str(obj),
                ]
            )

        def run_compile(cmd: list[str]) -> None:
            subprocess.run(cmd, check=True, env=ENV)

        with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, len(compile_jobs))) as pool:
            list(pool.map(run_compile, compile_jobs))

        subprocess.run(
            [
                "xcrun",
                "clang++",
                "-target",
                "arm64-apple-ios16.0",
                "-isysroot",
                sdk,
                "-bundle",
                "-Wl,-dead_strip",
                "-Wl,-U,_OBJC_CLASS_$__MTLDevice",
                "-Wl,-U,_OBJC_METACLASS_$__MTLDevice",
                str(nmv2_obj),
                *(str(o) for o in air_objs),
                str(backend_obj),
                str(scanout_obj),
                *(str(lib) for lib in mesa_archives),
                "-lz",
                "-lm",
                "-framework",
                "Foundation",
                "-framework",
                "Metal",
                "-framework",
                "IOSurface",
                "-framework",
                "IOKit",
                "-framework",
                "CoreFoundation",
                "-o",
                str(plugin_exe),
            ],
            check=True,
            env=ENV,
        )

    subprocess.run(["strip", "-x", str(plugin_exe)], check=True, env=ENV)

    # Verify principal class symbol, iOS 16 libc++ ABI compatibility, and clean dylib linkage
    exports = subprocess.check_output(["nm", "-gU", str(plugin_exe)], text=True)
    if "_OBJC_CLASS_$_NativeAdrenoMetalDevice" not in exports:
        sys.exit("NativeAdrenoMetal16 missing _OBJC_CLASS_$_NativeAdrenoMetalDevice")
    undefs = subprocess.check_output(["nm", "-u", str(plugin_exe)], text=True)
    if "_OBJC_CLASS_$__MTLDevice" not in undefs:
        sys.exit("NativeAdrenoMetal16 missing _MTLDevice superclass reference")
    for forbidden_sym in ("__grow_by_and_replace", "IOGPUMetalDevice"):
        if forbidden_sym in undefs:
            sys.exit(f"NativeAdrenoMetal16 references iOS 16-incompatible symbol {forbidden_sym}")
    otool_deps = subprocess.check_output(["otool", "-L", str(plugin_exe)], text=True)
    for forbidden in ("IOGPU", "QcomGPUCompiler", "libLLVM", "NativeAdrenoMetalBackend"):
        if forbidden in otool_deps:
            sys.exit(f"NativeAdrenoMetal16 unexpectedly links {forbidden}:\n{otool_deps}")

    (bundle / "Info.plist").write_bytes(
        plistlib.dumps(
            {
                "CFBundleIdentifier": "org.cheeseburger.NativeAdrenoMetal",
                "CFBundleExecutable": "NativeAdrenoMetal16",
                "CFBundlePackageType": "BNDL",
                "CFBundleVersion": "2",
                "MinimumOSVersion": "16.0",
                "NSPrincipalClass": "NativeAdrenoMetalDevice",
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
    exec_names = {"NativeAdrenoMetal16"}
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

    # 5. Build 3-module 20H392 trustcache (2 unchanged Apple modules + 2 owner CDHashes)
    original = ORIGINAL_TC.read_bytes()
    if sha256_bytes(original) != ORIGINAL_TC_SHA:
        sys.exit("20H392 original trustcache SHA-256 mismatch")
    count = struct.unpack_from("<I", original)[0]
    offsets = struct.unpack_from("<2I", original, 4)
    if count != 2:
        sys.exit("expected exactly 2 Apple modules in 20H392 trustcache")
    originals = [original[offsets[0] : offsets[1]], original[offsets[1] :]]
    own_cdhashes = sorted({daemon_cdhash, plugin_cdhash})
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
        "architecture": "upstream-NativeAdrenoMetalV2+A540-backend",
        "daemon_sha256": sha256_bytes(daemon.read_bytes()),
        "daemon_cdhash": daemon_cdhash,
        "plugin_sha256": sha256_bytes(plugin_exe.read_bytes()),
        "plugin_cdhash": plugin_cdhash,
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
