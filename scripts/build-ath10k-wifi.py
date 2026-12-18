#!/usr/bin/env python3
"""Compile Ath10kWifi (WCN3990 SNOC ath10k + mainline mac80211/cfg80211/qmi/qrtr) into libath10k_wifi.a."""
import hashlib, json, shlex, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
ATH10K_MOD = BASE / "drivers/Ath10kWifi"
ATH12K_MOD = Path("/Volumes/Data/sheng-unixnu/UniXNU-sheng/drivers/Ath12kWifi")
OUT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else (ATH10K_MOD / "out/build-arm64")
OUT.mkdir(parents=True, exist_ok=True)
RAW = OUT / "raw"
RAW.mkdir(exist_ok=True)

TRIPLE = "arm64-apple-ios16.0.0"
clang = subprocess.run(["xcrun", "-f", "clang"], check=True, capture_output=True, text=True).stdout.strip()
resource = subprocess.run([clang, "-print-resource-dir"], check=True, capture_output=True, text=True).stdout.strip() + "/include"
llvm_bin = Path("/opt/homebrew/opt/llvm/bin")

common_flags = [
    "-target", TRIPLE, "-mkernel", "-O2", "-g0",
    "-ffreestanding", "-fno-builtin", "-fno-common", "-fno-strict-aliasing", "-fwrapv",
    "-fno-stack-protector", "-Wno-incompatible-pointer-types", "-Wno-error",
    "-fno-delete-null-pointer-checks", "-mgeneral-regs-only", "-momit-leaf-frame-pointer",
    "-std=gnu11", "-w",
    "-DCONFIG_CFG80211=1", "-DCONFIG_MAC80211=1",
    "-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0", '-DCONFIG_MAC80211_RC_DEFAULT=""',
    "-DCONFIG_ATH10K_SNOC=1", "-DCONFIG_ATH10K_DEBUG=1",
    "-nostdinc",
    "-isystem", str(ATH12K_MOD / "shim/libc"),
    "-isystem", resource,
    "-include", "lx_pci.h",
    "-I", str(ATH10K_MOD / "shim"),
    "-I", str(ATH10K_MOD / "include"),
    "-I", str(ATH12K_MOD / "shim/include"),
    "-I", str(ATH12K_MOD / "include"),
    "-I", str(ATH12K_MOD / "out/pinned"),
    "-I", str(ATH12K_MOD / "src"),
    "-I", str(ATH10K_MOD / "out"),
    "-I", str(ATH12K_MOD / "out"),
]

ath10k_extra = [
    "-I", str(ATH10K_MOD / "out/ath10k-src"),
    "-I", str(ATH10K_MOD / "out"),
]
ath10k_post = ["-include", str(ATH10K_MOD / "shim/ath10k_compat.h")]

trees = {
    "ath10k": ath10k_extra,
    "qmi": ["-I", str(ATH12K_MOD / "out/os-src")],
    "mac80211": ["-I", str(ATH12K_MOD / "out/mac80211")],
    "cfg80211": ["-I", str(ATH12K_MOD / "out/cfg80211")],
    "generated": ["-I", str(ATH12K_MOD / "out/cfg80211")],
    "crypto": ["-I", str(ATH12K_MOD / "shim/crypto"), "-I", str(ATH12K_MOD / "out/crypto")],
}

# Reused sources from Ath12kWifi (excluding mhi, pci, nw_wifi, nw_qrtr_mhi, ath12k)
reused_sources = [
    "src/nw_crypto_mac80211.c",
    "src/nw_control_wire.c",
    "src/nw_control.c",
    "src/nw_cfg80211_os.c",
    "src/nw_cfg80211_native.c",
    "src/nw_cfg80211_control.c",
    "src/nw_cfg80211_encoding.c",
    "src/nw_crc32.c",
    "src/nw_device.c",
    "src/nw_drop_reasons.c",
    "src/nw_events.c",
    "src/nw_mainline.c",
    "src/nw_fils.c",
    "src/nw_net.c",
    "src/nw_netdev.c",
    "src/nw_qrtr.c",
    "src/nw_rfkill.c",
    "shim/src/lx_rt.c",
    "deps/linux/lib/rbtree.c",
    "deps/linux/lib/crypto/arc4.c",
    "generated:cfg80211-native-protocol.c",
    "generated:cfg80211-native-events.c",
    "crypto:aes-internal.c",
    "crypto:aes-internal-enc.c",
    "crypto:aes-ccm.c",
    "crypto:aes-gcm.c",
    "crypto:aes-omac1.c",
    "crypto:aes-ctr.c",
    "crypto:aes-siv.c",
    "mac80211:main.c",
    "mac80211:driver-ops.c",
    "mac80211:sta_info.c",
    "mac80211:scan.c",
    "mac80211:offchannel.c",
    "mac80211:ht.c",
    "mac80211:agg-tx.c",
    "mac80211:agg-rx.c",
    "mac80211:vht.c",
    "mac80211:he.c",
    "mac80211:eht.c",
    "mac80211:iface.c",
    "mac80211:link.c",
    "mac80211:rate.c",
    "mac80211:cfg.c",
    "mac80211:rx.c",
    "mac80211:tx.c",
    "mac80211:key.c",
    "mac80211:util.c",
    "mac80211:parse.c",
    "mac80211:wme.c",
    "mac80211:chan.c",
    "mac80211:mlme.c",
    "mac80211:status.c",
    "mac80211:s1g.c",
    "mac80211:ibss.c",
    "mac80211:michael.c",
    "mac80211:tkip.c",
    "mac80211:wep.c",
    "mac80211:wpa.c",
    "mac80211:spectmgmt.c",
    "mac80211:tdls.c",
    "mac80211:ocb.c",
    "mac80211:airtime.c",
    "mac80211:uhr.c",
    "mac80211:wbrf.c",
    "cfg80211:core.c",
    "cfg80211:scan.c",
    "cfg80211:chan.c",
    "cfg80211:util.c",
    "cfg80211:mlme.c",
    "cfg80211:sme.c",
    "cfg80211:reg.c",
    "cfg80211:radiotap.c",
    "cfg80211:ibss.c",
    "cfg80211:mesh.c",
    "cfg80211:ap.c",
    "cfg80211:ocb.c",
    "qmi:qmi_interface.c",
    "qmi:qmi_encdec.c",
]

ath10k_sources = [
    "core.c", "mac.c", "htc.c", "htt.c", "htt_rx.c", "htt_tx.c",
    "wmi.c", "wmi-tlv.c", "ce.c", "hw.c", "txrx.c", "bmi.c",
    "p2p.c", "swap.c", "snoc.c", "qmi.c", "qmi_wlfw_v01.c", "debug.c",
]

local_glue = [
    ("nw_snoc.c", ath10k_extra),
    ("nw_qrtr_glink.c", []),
    ("nw_wifi_ath10k.c", ath10k_extra),
]

jobs = []
for line in reused_sources:
    tree, _, name = line.partition(":") if ":" in line else ("", "", line)
    if tree == "qmi":
        src = ATH12K_MOD / "out/os-src" / name
    elif tree in ("mac80211", "cfg80211", "crypto"):
        src = ATH12K_MOD / "out" / tree / name
    elif tree == "generated":
        src = ATH12K_MOD / "out" / name
    else:
        src = ATH12K_MOD / name
    obj = OUT / ((tree + "_" if tree else "") + src.stem + ".o")
    extra = trees.get(tree, [])
    if name.startswith("src/nw_cfg80211_"):
        extra = trees["cfg80211"]
    if name == "src/nw_fils.c":
        extra = trees["mac80211"]
    if name == "src/nw_crypto_mac80211.c":
        extra = trees["crypto"] + trees["mac80211"]
    if tree == "crypto" and name == "aes-siv.c":
        extra = [*extra, "-Daes_siv_encrypt=nw_aes_siv_encrypt", "-Daes_siv_decrypt=nw_aes_siv_decrypt"]
    jobs.append((src, obj, extra))

for name in ath10k_sources:
    src = ATH10K_MOD / "out/ath10k-src" / name
    obj = OUT / ("ath10k_" + src.stem + ".o")
    jobs.append((src, obj, ath10k_extra))

for name, extra in local_glue:
    src = ATH10K_MOD / "src" / name
    obj = OUT / ("glue_" + src.stem + ".o")
    jobs.append((src, obj, extra))

def build(job):
    src, obj, extra = job
    raw_obj = RAW / obj.name
    dep = raw_obj.with_suffix(".d")
    ident = raw_obj.with_suffix(".inputs.json")
    post = ath10k_post if extra is ath10k_extra else []
    cmd = [clang, "-c", *extra, *common_flags, *post, "-MD", "-MF", str(dep), str(src), "-o", str(raw_obj)]
    if raw_obj.exists() and ident.exists():
        rec = json.loads(ident.read_text())
        if (rec.get("command") == cmd and
            rec.get("object_sha256") == hashlib.sha256(raw_obj.read_bytes()).hexdigest() and
            all(Path(p).is_file() and hashlib.sha256(Path(p).read_bytes()).hexdigest() == d
                for p, d in rec.get("dependencies", {}).items())):
            return raw_obj
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.stderr.write(f"FAILED: {src}\n{r.stderr}\n")
        raise SystemExit(1)
    hdrs = shlex.split(dep.read_text().replace("\\\n", "").partition(":")[2])
    ident.write_text(json.dumps({
        "command": cmd,
        "object_sha256": hashlib.sha256(raw_obj.read_bytes()).hexdigest(),
        "dependencies": {str(Path(p).absolute()): hashlib.sha256(Path(p).read_bytes()).hexdigest() for p in hdrs},
    }, sort_keys=True) + "\n")
    return raw_obj

with ThreadPoolExecutor(8) as pool:
    raw_objects = list(pool.map(build, jobs))

keep = {
    "_nw_wifi_start", "_nw_wifi_step", "_nw_wifi_stop", "_nw_wifi_stats",
    "_nw_wifi_set_events", "_nw_wifi_scan", "_nw_wifi_scan_frequencies",
    "_nw_wifi_bss_count", "_nw_wifi_bss_get", "_nw_wifi_connect",
    "_nw_wifi_disconnect", "_nw_wifi_tx", "_nw_wifi_status_get",
    "_nw_wifi_where", "_nw_wifi_power", "_nw_wifi_tx_packet",
    "_nw_wifi_link_state", "_nw_wifi_tx_reasons",
    "_nw_wifi_buffer_stats_get", "_nw_wifi_buffer_pool_configure",
    "_nw_wifi_buffer_pool_trim", "_nw_wifi_irq_mode", "_nw_wifi_irq_pending",
    "_nw_wifi_wait_ms", "_nw_wifi_poll", "_nw_wifi_set_platform",
    "_nw_wifi_control_transport_set", "_nw_wifi_control_attach",
    "_nw_wifi_control_detach", "_nw_wifi_control_receive",
    "_nw_wifi_control_writable", "_nw_wifi_control_stats_get",
    "_nw_snoc_configure", "_nw_qrtr_glink_rx", "_nw_qrtr_diag",
}

defined = set()
for o in raw_objects:
    r = subprocess.run([str(llvm_bin / "llvm-nm"), "-g", "--defined-only", str(o)],
                       check=True, capture_output=True, text=True)
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            defined.add(parts[2])

# Check undefined symbols across all raw_objects before renaming
undef = set()
for o in raw_objects:
    r = subprocess.run([str(llvm_bin / "llvm-nm"), "-u", str(o)],
                       check=True, capture_output=True, text=True)
    for line in r.stdout.splitlines():
        parts = line.split()
        if parts:
            undef.add(parts[-1])

missing = sorted(undef - defined)
print(f"Compiled {len(raw_objects)} objects. Defined={len(defined)}, Unresolved external={len(missing)}")
for m in missing:
    print("  UNDEF:", m)

rename_names = sorted(defined - keep)
mapping = OUT / "rename.txt"
mapping.write_text("".join(f"{n} _nwk{n}\n" for n in rename_names))

objs = [o for _, o, _ in jobs]
for o in objs:
    shutil.copyfile(RAW / o.name, o)
    subprocess.run([str(llvm_bin / "llvm-objcopy"), f"--redefine-syms={mapping}", str(o)], check=True)

archive = OUT / "libath10k_wifi.a"
archive.unlink(missing_ok=True)
subprocess.run([str(llvm_bin / "llvm-ar"), "rcs", str(archive), *[str(o) for o in objs]], check=True)
print(f"ARCHIVE {archive} ({archive.stat().st_size} bytes)")
