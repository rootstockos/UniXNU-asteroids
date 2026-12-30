#!/bin/sh
# The camera's plug-in on the Mac: the picture code, and the plug-in against a made-up service with the iPhone's own list of formats
# (.cache/camera-settings, scripts/build-camera-plugin.py --take).
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
unset SDKROOT
ls ../../.cache/camera-settings/*.plist > /dev/null 2>&1 || { echo "camera plug-in: not tested, .cache/camera-settings is empty (docs/camera.md)"; exit 1; }
f="-O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined"
xcrun clang $f camera_picture.c -o "$out/picture" & one=$!
xcrun clang $f camera_focus.c -o "$out/focus" & two=$!
xcrun clang $f camera_align.c -o "$out/align" & three=$!
xcrun clang $f camera_tint.c -o "$out/tint" & four=$!
xcrun clang $f camera_flash.c -o "$out/flash" & six=$!
xcrun clang $f -fobjc-arc -Wno-multichar -Wno-sign-compare -Wno-unused-function -I../../hal camera_turn.m -framework Foundation -framework CoreGraphics -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o "$out/turn" & five=$!
UNIXNU_PAGE_SIZE=16384 python3 ../../scripts/build-camera-plugin.py "$out/plug" > /dev/null
PYTHONPATH=../../scripts python3 - ../../scripts/build-camera-plugin.py "$out/plug/camera/D48" "$out/names.plist" <<'P'
import importlib.util, plistlib, sys
from pathlib import Path
spec = importlib.util.spec_from_file_location('b', sys.argv[1]); b = importlib.util.module_from_spec(spec); spec.loader.exec_module(b)
s = {f.name: plistlib.loads(f.read_bytes()) for f in Path(sys.argv[2]).glob('*.plist')}
devices = {d['uniqueName']: d for d in s['AVCaptureSession.plist']['AVCaptureDevices']}
def of(n):
    d = devices[n]; f = d.get('MultiStream', {}).get('FigCaptureStreamFormats', {})
    if 'deviceInfoBase' in d: f = b.merged(s[d['deviceInfoBase']]['MultiStream']['FigCaptureStreamFormats'], f)
    if 'baseCaptureDeviceUniqueName' in d: f = b.merged(of(d['baseCaptureDeviceUniqueName']), f)
    return f
text = repr(s)
for k in b.OUT: assert repr(k) not in text, k
plistlib.dump({'PortTypeBack': of('Back Dual Wide Camera'), 'PortTypeBackSuperWide': of('Back Ultra Wide Camera'), 'PortTypeFront': of('Front TrueDepth Camera')}, open(sys.argv[3], 'wb'))
P
r="-DPHOTO_MOST=2.5 -DIOServiceGetMatchingService=test_get -DIOServiceOpen=test_open -DIOObjectRelease=test_release -DIOServiceClose=test_close -DIOConnectMapMemory64=test_map -DIOConnectCallStructMethod=test_struct -DIOConnectCallScalarMethod=test_scalar -DIOConnectCallMethod=test_draw -DCFPreferencesCopyAppValue=test_kept -DCFPreferencesSetAppValue=test_keep -DCFPreferencesAppSynchronize=test_kept_now"
xcrun clang $f -fobjc-arc -Wno-unguarded-availability $r -DCAMERA_STREAMS="\"$out/plug/camera/MediaCapture/streams.plist\"" -I../../hal -I.. camera_plugin.m ../../hal/CameraPlugIn.m \
    -framework Foundation -framework CoreMedia -framework CoreVideo -framework IOKit -o "$out/plugin"
wait $one; wait $two; wait $three; wait $four; wait $five; wait $six; "$out/picture" & one=$!; "$out/align" & all=$!; "$out/tint" & all="$all $!"
"$out/turn" & all="$all $!"
"$out/flash" & all="$all $!"
for i in 0 1 2 3 4; do "$out/focus" $i & all="$all $!"; done
for i in 0 1 2 3 4 5; do "$out/align" $i 6 & all="$all $!"; done
wait $one                 # the next two look at the time, so nothing large beside them
"$out/plugin" "$out/names.plist" x
PROCESSOR=1 "$out/plugin" "$out/names.plist" x
for i in $all; do wait $i; done
