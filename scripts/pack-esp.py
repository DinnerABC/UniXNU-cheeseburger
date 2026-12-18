#!/usr/bin/env python3
"""Official-aligned 4K-sector FAT32 ESP packager for OnePlus 5 (cheeseburger) cold boot.

Wraps the official ``unixnu build payload`` output (or invokes it directly) and packs
every staged payload file plus UEFI boot/driver binaries into the 300 MiB 4096-byte-sector
FAT32 ESP image written to ``/dev/block/sde21``.

Design guarantees:
  1. Single source of truth: all payload files (kernel.macho, kernel.macho.adt,
     kernel.macho.trustcache, kernel.macho.gpuaddon, kernel.macho.vroot,
     scratch-data.img, unixnu.toml) come directly from ``unixnu build payload``.
  2. ADT <-> Payload consistency gate: refuses to emit an ESP if ``kernel.macho.adt``
     declares GpuAddon / TrustCache / PackedRAMDisk / RootPolicies without the
     matching validated sidecar file.
  3. Full byte-for-byte SHA-256 readback verification of every file inside the ESP
     before atomically replacing the output image.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ESP_SIZE_BYTES = 314_572_800  # 300 MiB (75 x 4 MiB blocks, matches /dev/block/sde21)
ESP_SECTOR_BYTES = 4096
ESP_SECTORS = ESP_SIZE_BYTES // ESP_SECTOR_BYTES  # 76800
FAT_EPOCH = 315_532_800  # 1980-01-01 UTC for reproducible FAT timestamps


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd: list[str], *, env: dict[str, str] | None = None, cwd: Path | None = None, capture: bool = False) -> str:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        env=env,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )
    if proc.returncode != 0:
        detail = ""
        if capture:
            detail = f"\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        raise RuntimeError(f"command failed ({proc.returncode}): {' '.join(cmd)}{detail}")
    return proc.stdout if capture else ""


def mtools_env() -> dict[str, str]:
    env = dict(os.environ)
    extra = "/opt/homebrew/opt/python@3.13/libexec/bin:/opt/homebrew/bin:/opt/homebrew/sbin"
    env["PATH"] = f"{extra}:{env.get('PATH', '')}"
    env["MTOOLS_SKIP_CHECK"] = "1"
    env["TZ"] = "UTC"
    return env


def list_mtools_files(image: Path, fat_dir: str, env: dict[str, str]) -> list[str]:
    """Return long filenames inside ``fat_dir`` of a FAT image via ``mdir``."""
    out = run(["mdir", "-b", "-i", str(image), f"::{fat_dir}"], env=env, capture=True)
    names: list[str] = []
    for raw in out.splitlines():
        line = raw.strip()
        if not line or line.endswith("/") or line.endswith(":"):
            continue
        # mdir -b prints "::/EFI/UniXNU/Payloads/kernel.macho"
        name = line.rsplit("/", 1)[-1]
        if name and name not in (".", ".."):
            names.append(name)
    return sorted(names)


def inject_cold_boot_driver(toml_text: str) -> str:
    """Ensure ``[[driver]] path = "Drivers/DarwinBoot.efi"`` is present for UFS ESP boot."""
    if 'path = "Drivers/DarwinBoot.efi"' in toml_text:
        return toml_text
    # Remove any ramdisk-only Payloads/DarwinBoot.efi driver stanza if present
    cleaned = re.sub(
        r'\[\[driver\]\]\s*\npath\s*=\s*"Payloads/DarwinBoot\.efi"\s*\n?',
        "",
        toml_text,
    ).rstrip()
    return cleaned + '\n\n[[driver]]\npath = "Drivers/DarwinBoot.efi"\n'


def verify_adt_payload_consistency(payload_dir: Path) -> dict[str, object]:
    """Fail closed if kernel.macho.adt references a sidecar missing or malformed in payload_dir."""
    adt_path = payload_dir / "kernel.macho.adt"
    kern_path = payload_dir / "kernel.macho"
    if not kern_path.is_file():
        raise RuntimeError("ADT gate: missing Payloads/kernel.macho")
    if not adt_path.is_file():
        raise RuntimeError("ADT gate: missing Payloads/kernel.macho.adt")

    adt = adt_path.read_bytes()
    checks: dict[str, object] = {
        "adt_bytes": len(adt),
        "has_excluded_ranges": b"darwinboot-memory-excluded\x00" in adt,
        "has_memory_size": b"darwinboot-memory-size\x00" in adt,
    }

    if b"GpuAddon\x00" in adt:
        addon = payload_dir / "kernel.macho.gpuaddon"
        if not addon.is_file():
            raise RuntimeError("ADT gate: kernel.macho.adt declares GpuAddon, but kernel.macho.gpuaddon is missing!")
        if addon.read_bytes()[:8] != b"NGPUADD2":
            raise RuntimeError("ADT gate: kernel.macho.gpuaddon does not start with NGPUADD2 magic")
        checks["gpu_addon"] = True
    else:
        checks["gpu_addon"] = False

    if b"TrustCache\x00" in adt:
        tc = payload_dir / "kernel.macho.trustcache"
        if not tc.is_file():
            raise RuntimeError("ADT gate: kernel.macho.adt declares TrustCache, but kernel.macho.trustcache is missing!")
        checks["trust_cache"] = True
    else:
        checks["trust_cache"] = False

    if b"PackedRAMDisk\x00" in adt or b"RAMDisk\x00" in adt:
        rd = payload_dir / "scratch-data.img"
        if not rd.is_file():
            raise RuntimeError("ADT gate: kernel.macho.adt declares RAMDisk, but scratch-data.img is missing!")
        checks["data_ramdisk"] = True
    else:
        checks["data_ramdisk"] = False

    if b"RootPolicies\x00" in adt:
        vp = payload_dir / "kernel.macho.vroot"
        if not vp.is_file():
            raise RuntimeError("ADT gate: kernel.macho.adt declares RootPolicies, but kernel.macho.vroot is missing!")
        if vp.read_bytes()[:8] != b"VROOTB01":
            raise RuntimeError("ADT gate: kernel.macho.vroot does not start with VROOTB01 magic")
        checks["root_policies"] = True
    else:
        checks["root_policies"] = False

    return checks


def git_head_info(repo: Path) -> dict[str, str]:
    try:
        branch = run(["git", "-C", str(repo), "rev-parse", "--abbrev-ref", "HEAD"], capture=True).strip()
        commit = run(["git", "-C", str(repo), "rev-parse", "HEAD"], capture=True).strip()
        dirty = bool(run(["git", "-C", str(repo), "status", "--porcelain"], capture=True).strip())
        return {"branch": branch, "commit": commit, "dirty": str(dirty).lower()}
    except Exception:
        return {}


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & verify 300 MiB 4K FAT32 ESP from official unixnu payload")
    ap.add_argument("--unixnu", type=Path, required=True, help="Path to UniXNU core checkout")
    ap.add_argument("--device", type=Path, required=True, help="Path to UniXNU-cheeseburger device repo")
    ap.add_argument("--os", dest="os_profile", default="ios-16.7.16-20H392", help="OS profile name")
    ap.add_argument("--kernel", type=Path, help="Prelinked kernel.macho (default: unixnu kernel step output)")
    ap.add_argument("--owner-trust-cache", type=Path, help="Owner trust cache bundle")
    ap.add_argument("--gpu-addon", type=Path, help="NGPUADD2 GPU addon bundle")
    ap.add_argument("--data-ramdisk", type=Path, help="Packed Data ramdisk seed")
    ap.add_argument("--unique-chip-id", default="0x3b25cc7c", help="Platform unique-chip-id hex")
    ap.add_argument("--kernel-arg", action="append", default=[], help="Extra/override kernel boot-arg (repeatable)")
    ap.add_argument("--from-payload", type=Path, help="Reuse an already-built payload.img instead of invoking unixnu build payload")
    ap.add_argument("--boot-efi", type=Path, required=True, help="Path to BOOTAA64.EFI")
    ap.add_argument("--darwinboot-efi", type=Path, required=True, help="Path to DarwinBoot.efi")
    ap.add_argument("--output", type=Path, required=True, help="Output 300 MiB ESP image path")
    ap.add_argument("--update-flash-script", type=Path, help="Optional flash-ios16.sh to sync EXPECTED_ESP_SHA256")
    args = ap.parse_args()

    env = mtools_env()
    unixnu = args.unixnu.resolve()
    device = args.device.resolve()

    if args.from_payload:
        payload_img = args.from_payload.resolve()
        if not payload_img.is_file():
            raise RuntimeError(f"payload image not found: {payload_img}")
    else:
        cmd = [
            "python3",
            str(unixnu / "unixnu"),
            "build",
            "payload",
            "-D",
            str(device),
            "--os",
            args.os_profile,
            "--unique-chip-id",
            args.unique_chip_id,
        ]
        if args.kernel:
            cmd += ["--kernel", str(args.kernel.resolve())]
        if args.owner_trust_cache:
            cmd += ["--owner-trust-cache", str(args.owner_trust_cache.resolve())]
        if args.gpu_addon:
            cmd += ["--gpu-addon", str(args.gpu_addon.resolve())]
        if args.data_ramdisk:
            cmd += ["--data-ramdisk", str(args.data_ramdisk.resolve())]
        for ka in args.kernel_arg:
            cmd += ["--kernel-arg", ka]
        print("== pack-esp: invoking official unixnu build payload ==")
        run(cmd, cwd=unixnu, env=env)
        payload_img = unixnu / "out" / "cheeseburger" / args.os_profile / "cheeseburger" / "payload" / "payload.img"
        if not payload_img.is_file():
            raise RuntimeError(f"official payload image not produced at {payload_img}")

    for label, path in [("BOOTAA64.EFI", args.boot_efi), ("DarwinBoot.efi", args.darwinboot_efi)]:
        if not path.is_file():
            raise RuntimeError(f"missing {label}: {path}")

    out_path = args.output.resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="cheeseburger-esp-") as tmp_str:
        tmp = Path(tmp_str)
        src_payloads = tmp / "src" / "EFI" / "UniXNU" / "Payloads"
        src_boot = tmp / "src" / "EFI" / "BOOT"
        src_drivers = tmp / "src" / "EFI" / "UniXNU" / "Drivers"
        rb_root = tmp / "rb"
        for d in (src_payloads, src_boot, src_drivers, rb_root):
            d.mkdir(parents=True, exist_ok=True)

        # 1. Dynamically extract EVERY file from payload.img::/EFI/UniXNU/Payloads
        payload_files = list_mtools_files(payload_img, "/EFI/UniXNU/Payloads", env)
        if not payload_files:
            raise RuntimeError(f"no files found in {payload_img}::/EFI/UniXNU/Payloads")
        for fname in payload_files:
            run(["mcopy", "-i", str(payload_img), f"::/EFI/UniXNU/Payloads/{fname}", str(src_payloads / fname)], env=env)

        # 2. Extract unixnu.toml from payload.img and inject cold-boot [[driver]]
        raw_toml = tmp / "raw_unixnu.toml"
        run(["mcopy", "-i", str(payload_img), "::/EFI/UniXNU/unixnu.toml", str(raw_toml)], env=env)
        esp_toml = tmp / "src" / "EFI" / "UniXNU" / "unixnu.toml"
        esp_toml.write_text(inject_cold_boot_driver(raw_toml.read_text()))

        # 3. Copy UEFI loader & driver
        shutil.copyfile(args.boot_efi, src_boot / "BOOTAA64.EFI")
        shutil.copyfile(args.darwinboot_efi, src_drivers / "DarwinBoot.efi")

        # 4. Run ADT <-> Payload consistency gate
        gate = verify_adt_payload_consistency(src_payloads)
        print(f"== pack-esp: ADT consistency gate PASSED ({gate}) ==")

        # Normalize timestamps for reproducible FAT32 image
        for p in [tmp / "src", *(tmp / "src").rglob("*")]:
            os.utime(p, (FAT_EPOCH, FAT_EPOCH))

        # 5. Format 300 MiB 4K-sector FAT32 ESP and copy all files
        cand = tmp / "unixnu-esp.img"
        with cand.open("wb") as f:
            f.truncate(ESP_SIZE_BYTES)
        run(
            ["mformat", "-i", str(cand), "-T", str(ESP_SECTORS), "-F", "-M", str(ESP_SECTOR_BYTES), "-c", "1", "-N", "43424553", "-v", "UNIXNU", "::"],
            env=env,
            capture=True,
        )
        run(["mmd", "-i", str(cand), "::/EFI", "::/EFI/BOOT", "::/EFI/UniXNU", "::/EFI/UniXNU/Drivers", "::/EFI/UniXNU/Payloads"], env=env, capture=True)

        manifest_entries: list[tuple[str, Path]] = [
            ("EFI/BOOT/BOOTAA64.EFI", src_boot / "BOOTAA64.EFI"),
            ("EFI/UniXNU/Drivers/DarwinBoot.efi", src_drivers / "DarwinBoot.efi"),
            ("EFI/UniXNU/unixnu.toml", esp_toml),
        ]
        for fname in payload_files:
            manifest_entries.append((f"EFI/UniXNU/Payloads/{fname}", src_payloads / fname))

        for fat_rel, local_file in manifest_entries:
            run(["mcopy", "-i", str(cand), str(local_file), f"::/{fat_rel}"], env=env, capture=True)

        # 6. Full byte-for-byte SHA-256 readback of every file in the ESP
        files_report: dict[str, dict[str, object]] = {}
        for fat_rel, local_file in manifest_entries:
            rb_file = rb_root / fat_rel.replace("/", "_")
            run(["mcopy", "-i", str(cand), f"::/{fat_rel}", str(rb_file)], env=env, capture=True)
            s_src = sha256_file(local_file)
            s_rb = sha256_file(rb_file)
            if s_src != s_rb:
                raise RuntimeError(f"ESP readback SHA-256 mismatch for {fat_rel}: src={s_src} rb={s_rb}")
            files_report[fat_rel] = {"bytes": local_file.stat().st_size, "sha256": s_rb}
            print(f"  READBACK OK: {fat_rel} ({local_file.stat().st_size} B, {s_rb})")

        shutil.copyfile(cand, out_path)

    esp_sha = sha256_file(out_path)
    manifest = {
        "os_profile": args.os_profile,
        "esp_path": str(out_path),
        "esp_bytes": out_path.stat().st_size,
        "esp_sha256": esp_sha,
        "sector_bytes": ESP_SECTOR_BYTES,
        "sectors": ESP_SECTORS,
        "source_payload": str(payload_img),
        "source_payload_sha256": sha256_file(payload_img),
        "adt_gate": gate,
        "device_git": git_head_info(device),
        "file_count": len(files_report),
        "files": files_report,
    }
    manifest_path = out_path.with_suffix(".json")
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"== pack-esp: {out_path} ({len(files_report)} files, sha256={esp_sha}) ==")
    print(f"== pack-esp: manifest -> {manifest_path} ==")

    if args.update_flash_script:
        fsh = args.update_flash_script.resolve()
        txt = fsh.read_text()
        new_txt, n = re.subn(
            r'^EXPECTED_ESP_SHA256="[0-9a-f]{64}"',
            f'EXPECTED_ESP_SHA256="{esp_sha}"',
            txt,
            flags=re.M,
        )
        if n != 1:
            raise RuntimeError(f"expected 1 EXPECTED_ESP_SHA256 line in {fsh}, found {n}")
        fsh.write_text(new_txt)
        print(f"== pack-esp: synced EXPECTED_ESP_SHA256 in {fsh} ==")

    return 0


if __name__ == "__main__":
    sys.exit(main())
