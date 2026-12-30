#!/usr/bin/env python3
"""Stage the native supplicant and its launchd job for the Data add-on (asteroids, iOS 27).

sheng's build-wifi-userspace.py (UniXNU-sheng 516a780) for drivers/Ath11kWifi: the supplicant is the module's wpa_supplicant 2.12 with
the -Dsheng backend (the module's native control socket, org.unixnu.wifi.control), signed ad hoc with the no-container entitlement;
build-boot-runtime.py merges its job into the OS launchd cache and adds its trust hash. The WCN6750 needs no firmware files here (the
WPSS image and board data are read from the firmware partition in place), so nothing else is staged, except for unattended testing:
UNIXNU_WIFI_JOIN names a local file (the network name on the first line, its key on the second) that goes to wifi-test/join.txt, which
the board joins with wifi-aj=1. Never set for a release: the file holds a network key.
UNIXNU_VIDEO_TEST_CLIP (stage-video-firmware.py) adds package/VtPlay.m, which decodes those clips through VideoToolbox. Test images only.
UNIXNU_VIDEO_RECORD_TEST=1 adds package/VtRecord.m, which codes video as a recording does; wants video=5. Test images only.
UNIXNU_LIVE_ACCESS names an ssh-ed25519 public key and adds the live access (build-live-access.py): a root shell over Wi-Fi for the
holder of the private key. Off when unset, and never set for a release.

    build-wifi-userspace.py OUTPUT ios27
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
# Code-signature page size: the kernel's CPU page size (UNIXNU_PAGE_SIZE, set by the runtime builder), 4 KiB by default.
SIGN_PAGE_SIZE = os.environ.get("UNIXNU_PAGE_SIZE", "4096")
if SIGN_PAGE_SIZE not in ("4096", "16384"):
    raise SystemExit(f"UNIXNU_PAGE_SIZE must be 4096 or 16384, got {SIGN_PAGE_SIZE!r}")

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument("output", type=Path)
parser.add_argument("target", choices=("ios27",))
args = parser.parse_args()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=True)
(out / "report.json").unlink(missing_ok=True)
component = root / "drivers/Ath11kWifi"
for name in ("bin", "etc/wifi", "daemons", "firmware"):
    shutil.rmtree(out / name, ignore_errors=True)
    (out / name).mkdir(parents=True)
join = os.environ.get("UNIXNU_WIFI_JOIN")
if join:
    (out / "firmware/join.txt").write_bytes(Path(join).read_bytes())
subprocess.run([sys.executable, component / "tools/build-supplicant.py", "--target", "ios"], check=True)
binary = out / "bin/unixnu-wpa_supplicant"
shutil.copy2(component / "out/wpa-ios/bin/wpa_supplicant", binary)
binary.chmod(0o755)
entitlements = out / "entitlements.plist"
# iOS puts a daemon without this entitlement in a container.
entitlements.write_bytes(plistlib.dumps({"com.apple.private.security.no-container": True}))
subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", SIGN_PAGE_SIZE, "--identifier", "org.unixnu.wifi.supplicant",
                "--entitlements", entitlements, binary], check=True)
subprocess.run(["codesign", "--verify", "--strict", binary], check=True)
detail = subprocess.run(["codesign", "--display", "--verbose=4", binary], check=True, capture_output=True, text=True).stderr
match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
if not match:
    raise SystemExit("signed supplicant has no CDHash")
(out / "etc/wifi/wpa_supplicant.conf").write_text("# Networks arrive from the native Wi-Fi control channel.\nap_scan=1\n")
# /usr/libexec/unixnu-wpa_supplicant: the add-on's wifi-bin/ shown over /usr/libexec (patches/xnu-12377/zzzzzzzzzc). -s: warnings and
# errors go to syslog (logd keeps them bounded); no log file grows on Data.
job = {"Label": "org.unixnu.wifi.supplicant", "ProgramArguments": [
    "/usr/libexec/unixnu-wpa_supplicant", "-Dsheng", "-ien0", "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf", "-q", "-s"],
    "RunAtLoad": True, "KeepAlive": True, "ThrottleInterval": 3, "UserName": "root", "Umask": 0o77, "ProcessType": "Interactive"}
(out / "daemons/org.unixnu.wifi.supplicant.plist").write_bytes(plistlib.dumps(job))
# The one-shot icon store reset (package/IconCacheReset.c) rides on this add-on's bin/ and daemons/ (the board's only iOS 27 channel for
# owner jobs): it clears iconservicesagent's store once per generation. Bump ICON_CACHE_GENERATION to drop the store on every phone again.
ICON_CACHE_GENERATION = os.environ.get("UNIXNU_ICON_CACHE_GENERATION", "8")
sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
reset = out / "bin/unixnu-icon-cache-reset"
subprocess.run(["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64e-apple-ios27.0", "-isysroot", sdk, "-O2", "-Wall", "-Werror",
                "-o", reset, root / "package/IconCacheReset.c"], check=True)
subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", SIGN_PAGE_SIZE, "--identifier", "org.unixnu.icon-cache.reset",
                "--entitlements", entitlements, reset], check=True)
subprocess.run(["codesign", "--verify", "--strict", reset], check=True)
(out / "daemons/org.unixnu.icon-cache.reset.plist").write_bytes(plistlib.dumps({
    "Label": "org.unixnu.icon-cache.reset", "ProgramArguments": ["/usr/libexec/unixnu-icon-cache-reset", ICON_CACHE_GENERATION],
    "RunAtLoad": True, "LaunchOnlyOnce": True, "UserName": "root"}))
if os.environ.get("UNIXNU_VIDEO_TEST_CLIP"):
    # The clips themselves come with the VPU firmware (scripts/stage-video-firmware.py).
    player = out / "bin/unixnu-vt-play"
    subprocess.run(["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64e-apple-ios27.0", "-isysroot", sdk, "-O2", "-Wall", "-Werror", "-fobjc-arc",
                    "-framework", "Foundation", "-framework", "IOKit", "-framework", "VideoToolbox", "-framework", "CoreMedia", "-framework", "CoreVideo",
                    "-lz", "-o", player, root / "package/VtPlay.m"], check=True)
    # The system policy otherwise refuses it IOSurfaces, and every decoded picture arrives as kVTVideoDecoderMalfunctionErr.
    surfaces = out / "video-test-entitlements.plist"
    surfaces.write_bytes(plistlib.dumps({"com.apple.private.security.no-container": True,
                                         "com.apple.security.iokit-user-client-class": ["IOSurfaceRootUserClient"]}))
    subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", SIGN_PAGE_SIZE, "--identifier", "org.unixnu.video-test",
                    "--entitlements", surfaces, player], check=True)
    (out / "daemons/org.unixnu.video-test.plist").write_bytes(plistlib.dumps({
        "Label": "org.unixnu.video-test", "ProgramArguments": ["/usr/libexec/unixnu-vt-play"], "RunAtLoad": True, "LaunchOnlyOnce": True,
        "UserName": "root", "ProcessType": "Interactive"}))
    print("TEST IMAGE: decodes the video test clips through VideoToolbox (package/VtPlay.m); do not release this build")
if os.environ.get("UNIXNU_VIDEO_RECORD_TEST"):
    recorder = out / "bin/unixnu-vt-record"
    subprocess.run(["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64e-apple-ios27.0", "-isysroot", sdk, "-O2", "-Wall", "-Werror", "-fobjc-arc",
                    *(x for name in ("Foundation", "IOKit", "VideoToolbox", "CoreMedia", "CoreVideo") for x in ("-framework", name)),
                    "-o", recorder, root / "package/VtRecord.m"], check=True)
    record_access = out / "record-test-entitlements.plist"
    record_access.write_bytes(plistlib.dumps({"com.apple.private.security.no-container": True,   # the user clients as cameracaptured has them
        "com.apple.videotoolbox.encode-in-process": True, "com.apple.private.memorystatus": True,
        "com.apple.security.iokit-user-client-class": ["IOSurfaceRootUserClient", "AppleVideoToolboxParavirtualizationUserClient"]}))
    subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", SIGN_PAGE_SIZE, "--identifier", "org.unixnu.record-test",
                    "--entitlements", record_access, recorder], check=True)
    (out / "daemons/org.unixnu.record-test.plist").write_bytes(plistlib.dumps({
        "Label": "org.unixnu.record-test", "ProgramArguments": ["/usr/libexec/unixnu-vt-record"], "RunAtLoad": True, "LaunchOnlyOnce": True,
        "UserName": "root", "ProcessType": "Interactive"}))
    print("TEST IMAGE: codes and decodes drawn pictures through VideoToolbox (package/VtRecord.m); do not release this build")
if os.environ.get("UNIXNU_COLOR_TEST"):
    probe = out / "bin/unixnu-color-test"
    subprocess.run(["xcrun", "--sdk", "iphoneos", "clang", "-target", "arm64e-apple-ios27.0", "-isysroot", sdk, "-O2", "-Wall", "-Werror", "-fobjc-arc",
                    "-Wno-four-char-constants", *(x for name in ("Foundation", "IOKit", "Metal", "QuartzCore", "CoreVideo", "CoreMedia", "CoreGraphics",
                    "ImageIO", "VideoToolbox", "AudioToolbox", "AVFAudio", "IOSurface") for x in ("-framework", name)), "-o", probe, root / "package/ColorTest.m"], check=True)
    access = out / "color-test-entitlements.plist"
    access.write_bytes(plistlib.dumps({"com.apple.private.security.no-container": True, "com.apple.security.iokit-user-client-class": [
        "IOSurfaceRootUserClient", "AGXDeviceUserClient", "AGXDeviceUserClient1"]}))
    subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", SIGN_PAGE_SIZE, "--identifier", "org.unixnu.color-test",
                    "--entitlements", access, probe], check=True)
    (out / "daemons/org.unixnu.color-test.plist").write_bytes(plistlib.dumps({
        "Label": "org.unixnu.color-test", "ProgramArguments": ["/usr/libexec/unixnu-color-test"], "RunAtLoad": True, "LaunchOnlyOnce": True,
        "UserName": "root", "ProcessType": "Interactive"}))
    print("TEST IMAGE: draws known colors in every pixel format (package/ColorTest.m); do not release this build")
live = os.environ.get("UNIXNU_LIVE_ACCESS")
live_report = None
if live:
    live_report = json.loads(subprocess.run([sys.executable, root / "scripts/build-live-access.py", out, Path(live).resolve()],
                                            check=True, stdout=subprocess.PIPE, text=True).stdout)
    print("LAB IMAGE: live access (root shell over Wi-Fi) is included; do not release this build")
files = [path for name in ("bin", "etc/wifi", "daemons") for path in sorted((out / name).rglob("*")) if path.is_file()]
(out / "report.json").write_text(json.dumps({
    "built": True, "target": args.target, "cdhash": match[1], "hardware_verified": False,
    # The runtime adds the firmware/ directory under this prefix; only the join test's file is ever there.
    "firmware_prefix": "wifi-test" if join else None,
    "daemons_prefix": "daemons",
    "join_test": bool(join),
    "live_access": live_report,
    "files": {str(path.relative_to(out)): hashlib.sha256(path.read_bytes()).hexdigest() for path in files},
    "supplicant": json.loads((component / "out/wpa-ios/report.json").read_text())}, indent=2) + "\n")
print(f"staged signed native Wi-Fi service: {out}; CDHash {match[1]}" + ("; with the join test's network" if join else ""))
