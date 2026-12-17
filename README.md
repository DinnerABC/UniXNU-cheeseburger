# UniXNU-cheeseburger

UniXNU format-2 device repository for the **OnePlus 5 (`cheeseburger`, Qualcomm Snapdragon 835 / MSM8998, Adreno 540)**.

Supports both **iOS 16.7.16 (`20H392`)** and **iPadOS 17.7.11 (`21H461`)** on `arm64`, built on top of the shared SoC repository [`DinnerABC/UniXNU-msm8998-common`](https://github.com/DinnerABC/UniXNU-msm8998-common).

## Current status

- **iOS 16.7.16 (`20H392`)**: Cold-boots via UEFI + `DarwinBoot.efi` from ESP (`sde21`) and persistent APFS root/Data on UFS (`sda18`) to the Home Screen with **8-core Kryo 280 SMP**, **4 GiB window (`~2979 MiB` VM managed)**, **Synaptics S3320 touch**, **clean framebuffer handoff**, and **working Adreno 540 GPU / `NativeAdrenoMetal.bundle` (`NGPUADD2`)**.
- **iPadOS 17.7.11 (`21H461`)**: Reaches desktop with touch, 8-core SMP, UFS APFS persistence, and controlled A540 GPU/AIR submission; system UI presentation uses CPU fallback while A540 `NativeMetal` integration continues.

## Hardware support

| Feature | State | Notes |
| --- | --- | --- |
| Boot & storage | Working | Cold-boot UEFI (`edk2-msm8998`) → `DarwinBoot.efi` → XNU; native UFS (`sda18`) APFS root + persistent Data volume. |
| CPU & memory | Working | All 8 Kryo 280 cores (`cpus=8 smp=1`), `CheeseburgerCpuFreq`, 4 GiB memory window with `darwinboot-memory-excluded` (`~2979 MiB` VM managed). |
| Display | Working | 1080×1920 panel (`16:9` `2208` scaled layout on iOS 16); clean black clear + checkpoint squares + desktop presentation. |
| Touch & buttons | Working / Partial | Synaptics S3320 over QUP I2C (tap/swipe/orientation verified); power & volume buttons with Home chord. |
| Adreno 540 / Metal | Working (iOS 16) / Partial (iPadOS 17) | Kernel A540 SMMU/CP/service (`CheeseburgerGpu*`) + `NGPUADD2` addon (`adrenoprobed`, `NativeAdrenoMetal.bundle`, `QcomGPUCompiler.dylib`) verified booting and running on iOS 16.7.16; iPadOS 17.7.11 system Metal composition remains in progress. |
| KeyStore | Partial | Development compatibility (`AppleKeyStoreState`); no SEP-backed security claim. |
| Persistent logging | Working | `SHLOG001` 32 MiB ring buffer on `sda18 + 10 GiB`, readable from Recovery via `scripts/logging/read-cheeseburger-log.py`. |
| Wi-Fi, Bluetooth, cellular, audio, camera, sensors | Not working / unverified | No support claimed yet. |
| Deep suspend & XNU USB | Unverified | Deep sleep, charging policy, and XNU USB are not qualified. |

Structured subsystem ownership and verification records live in [porting.toml](porting.toml); round-by-round hardware logs and SHA-256 receipts are tracked in [docs/history/HANDOFF_20261217.md](docs/history/HANDOFF_20261217.md).

## Repository layout

- `board.toml`, `feeds.toml`, `unixnu.lock`: Format-2 board configuration and pinned SoC/component revisions (`DinnerABC/UniXNU-msm8998-common`).
- `configs/cheeseburger_defconfig`, `dts/cheeseburger.dts`: Board kernel defconfig and DTS (includes `soc:dts/msm8998.dtsi`).
- `patches/xnu/`: Ordered board XNU patch series (`0001`–`0013`).
- `package/BoardRuntime/`: Board runtime drivers, UFS/display/PMGR/HID/GPU integration, and OS-specific bindings (`bindings-ios-16.7.16-20H392/`).
- `porting.toml`, `.github/workflows/porting-record.yml`: Official UniXNU porting record and CI check.
- `local.toml.example`, `proprietary-files.txt`: Local override template and required external firmware/IPSW input manifest.
- `legacy/`: Archived historical `p1`–`p20` stage scripts, patches, and drivers (frozen; new work follows the format-2 layout).

## Prerequisites & build commands

1. Clone the UniXNU core branch with cheeseburger iOS 16 / MSM8998 submodule forks (`ArmCpu`, `DarwinBoot`, `XnuPrelink`):
   ```sh
   git clone --recursive -b feat/cheeseburger-ios16-a540 https://github.com/DinnerABC/UniXNU.git
   git clone https://github.com/DinnerABC/UniXNU-cheeseburger.git
   ```
2. Copy `UniXNU/unixnu.example.toml` to `UniXNU/unixnu.local.toml` and fill in your local donor IPSW and toolchain paths per the [configuration reference](https://unixnu.com/reference/configuration#local-build-inputs). For local SoC/driver overrides, copy `local.toml.example` to `local.toml` (ignored by Git).
3. Resolve, verify, and build from the `UniXNU` checkout (requires Python 3.11+):
   ```sh
   DEVICE_DIR=../UniXNU-cheeseburger
   ./unixnu defconfig cheeseburger_defconfig -D "$DEVICE_DIR"
   ./unixnu fetch -D "$DEVICE_DIR"
   ./unixnu status -D "$DEVICE_DIR"
   ./unixnu tree -D "$DEVICE_DIR"
   python3 scripts/porting-record.py check --device "$DEVICE_DIR"
   ```
   Pass `--os ios-16.7.16-20H392` to target iOS 16.7.16 (`20H392`) instead of the default `ipados-17.7.11-21H461`.

Apple firmware, IPSWs, signing material, extracted vendor blobs, device logs, and generated disk images are not distributed in this repository.

## References

- [UniXNU Documentation](https://unixnu.com/) — [Device repository](https://unixnu.com/porting/device-repository), [Porting records](https://unixnu.com/porting/records), [Building](https://unixnu.com/building), [Component catalog](https://unixnu.com/reference/components)
- [`DinnerABC/UniXNU-msm8998-common`](https://github.com/DinnerABC/UniXNU-msm8998-common): Shared MSM8998 SoC layer and Adreno 540 kernel driver
- [`DinnerABC/UniXNU`](https://github.com/DinnerABC/UniXNU) (`feat/cheeseburger-ios16-a540`): Core build system, iOS 16.7.16 OS profile, and submodule forks
- [`UniXNU/UniXNU-sheng`](https://github.com/UniXNU/UniXNU-sheng): Reference format-2 device port
- [`MC-XiaoXiao/ios_sagit`](https://github.com/MC-XiaoXiao/ios_sagit): MSM8998 / Adreno 540 reference
- [`edk2-porting/edk2-msm8998`](https://github.com/edk2-porting/edk2-msm8998): MSM8998 UEFI base
