#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The camera's part of the Data add-on: iOS's capture plug-in (hal/CameraPlugIn.m) and the settings that go with it.

  build-camera-plugin.py OUTDIR          for the runtime builder ([payload.runtime] firmware_tools): firmware/camera/ of the add-on
  build-camera-plugin.py --take SYSTEM   once: copy the iPhone's camera settings out of its system image into .cache/camera-settings/

  MediaCapture/ISP.mediacapture   the plug-in, signed ad hoc
  MediaCapture/streams.plist      the cameras it offers, with the stream formats of the iPhone's own list, and how the sensors see white (camera_tuning.py)
  sensors.bin                     the settings of the main, the tele and the front camera's sensors for the kernel (camera_sensors.py)
  D48/*.plist                     CMCapture's settings for this iPhone without what needs Apple's image processor or neural engine; the
                                  app and cameracaptured both read them and have to agree

The settings are Apple's: they stay on the computer that builds and are in no repository. What to leave out of them is from
scripts/sanitize-camera-v57.py of https://github.com/Mrioosts/UniXNU-fuxi (for another iPhone of the same build, 24A446).
CAMERA_DEBUG=1: the plug-in also writes cameracaptured's own errors to the kernel's log."""
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

import camera_sensors
import camera_tuning

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / '.cache/camera-settings'
MODEL = 'D48'
SETTINGS = f'System/Library/PrivateFrameworks/CMCapture.framework/{MODEL}'

# Features to switch off.
OFF = frozenset('''SmartStyleRenderingSupported SemanticRenderingSupported softISPSupported ConfigureForSoftISPSupport SWFRSupported DigitalFlashSupported
DigitalFlashRawNightModeSupported ConfigureForDigitalFlashSupport DeepFusionSupported DeferredPhotoProcessingSupported LearnedFusionSupported LearnedNRSupported
LearnedHRNRSupported StillImageGGMSupported SISSupported ConfigureForSISSupport SushiRawSupported HDRSupported 10BitVideoHDRSupportedForProRes VideoSTFSupported
VideoSTFMetadataEnabled VideoSTFMetadataSupported ConfigureForDepthDataDelivery ZeroShutterLagWithDepthSupported PortraitAutoSuggestSupported PortraitAutoSuggestEnabled
BackgroundBlurSupported BackgroundReplacementSupported ReactionEffectsSupported StudioLightingSupported StudioAndContourPreviewRenderingSupported
StagePreviewRenderingSupported ZeroShutterLagSupported UltraHighResolutionZeroShutterLagSupported ResponsiveShutterSupported IrisSupported
IrisVideoStabilizationSupported LensSmudgeDetectionSupported SmartFramingSupported FaceAwareVideoStabilizationSupported CinematicFramingSupportedForContinuityCapture
cinematicAudioCaptureSupported DynamicAspectRatioSupported geometricDistortionCorrection geometricDistortionCorrectionForSmartCropEnabled smartCameraSupported
visionDataDeliverySupported realtimeFSDNetSupported objectDetectionSupported faceTrackingSupported livePhotoVitalityScoringSupported CaptureTimePhotoCurationSupported
DeepZoomSupported GainMapSupported ContentAwareAWBSupported ContentAwareEnhancementSupported IntelligentDistortionCorrectionSupported
MotionCompensatedTemporalFilteringSupported PocketDetectionSupported VideoGreenGhostMitigationSupported VideoGreenGhostOfflineMetadataEnabled
previewQualityAdjustedPhotoFilterRenderingSupported lowlightSingleFrameHighlightRecoverySupported singleFrameHighlightRecoverySupported quadraQSubProcessingSupported
ispMBNRSupported UsesPacked10BitFirmwareStillImageOutputPixelFormat CinematicVideoSupported CinematicVideoStabilizationSupported
CinematicVideoStabilizationExtendedEnhancedSupported PreviewStabilizationSupported VideoStabilizationSupported VideoStabilizationAdaptiveOverscanSupported
SpatialOverCaptureSupported ConfigureForSpatialOverCaptureSupport StereoPhotoCaptureSupported ConfigureForStereoPhotoCaptureSupport StereoVideoCaptureSupported
MultiCamSupported SensorOutputLargerThanImageCircle SmartCropSupported'''.split())
# Keys to take out.
OUT = frozenset('''stillImageDepthDataType SupportedDepthDataFormats DepthDataFormats DepthCompanionFormat DepthDataDeliveryConfigurations MonocularStreamingDepth
PortraitAutoSuggest PortraitSceneMonitoringParameters PortraitSceneMonitoringParametersByZoomFactor PersonSemantics SWFRVersion ColorConstancyVersion
ColourConstancyParameters SmartStyleRenderingVersion SemanticRenderingVersion SemanticDevelopmentVersion SubjectRelightingPreviewVersion
SupportedSemanticSegmentationMatteURNs FastSwitchingMainCaptureStreamFormat'''.split())
# Numbers with a limit.
AT_MOST = {'stillImageNoiseReductionAndFusionScheme': 1, 'CameraSensorOrientationCompensation': 0, 'MaxContinuousZoomFactorForDepthDataDelivery': 1.0}

# The cameras of the iPhone, and which of the phone's show them: the first of Cameras that works (package/CameraHw.h: 0 ultrawide, 1 tele, 2 main, 3 front),
# from a zoom of 2 on the tele camera. Zoom: what is taken of the ultrawide camera's picture when it shows this one, 2.0 is the middle half of its width: iOS
# puts it at 0.5x and the main one at 1x. Channel: CameraChannelIndex.
CAMERAS = [
    dict(Name='Back', PortType='PortTypeBack', Device='Back Camera', Cameras=[2, 0], Tele=True, Zoom=2.0, FieldOfView=73.8, FocalLength=5.96, FNumber=1.6, PixelSize=1.0,
         Focal35=26, Channel=0),
    dict(Name='Back Ultra Wide', PortType='PortTypeBackSuperWide', Device='Back Ultra Wide Camera', Cameras=[0], Zoom=1.0, FieldOfView=108.3, FocalLength=2.22,
         FNumber=2.2, PixelSize=0.7, Focal35=13, Channel=1),
    dict(Name='Front', PortType='PortTypeFront', Device='Front Camera', Cameras=[3], Zoom=1.0, FieldOfView=73.3, FocalLength=2.69, FNumber=1.9, PixelSize=1.0,
         Focal35=23, Channel=2),
]


def trimmed(value):
    if isinstance(value, list):
        return [trimmed(v) for v in value]
    if not isinstance(value, dict):
        return value
    result = {}
    for key, v in value.items():
        if key in OUT:
            continue
        if key in OFF:
            v = False
        elif key in AT_MOST and isinstance(v, (int, float)) and not isinstance(v, bool):
            v = min(v, AT_MOST[key])
        elif key in ('SmartFramingZoomFactorsByFieldOfView', 'BaseZoomFactorOverridesByAspectRatio') and isinstance(v, dict):
            v = {k: 1.0 if isinstance(n, (int, float)) else n for k, n in v.items()}
        elif key == 'HighResStillImageDimensions' and isinstance(v, list):
            # One frame has no more than 12 megapixels, and that is already enlarged.
            v = [d for d in v if not (d.get('Width', 0) > 4032 or d.get('Flavor', 0) in (1, 2))] or v
            v = trimmed(v)
        elif key.startswith('Photo') and isinstance(v, dict):
            v = trimmed({k: n for k, n in v.items() if k != 'FESCompanionFormats'})
        else:
            v = trimmed(v)
        result[key] = v
    return result


def merged(base, over):
    result = dict(base)
    for key, v in over.items():
        result[key] = merged(result[key], v) if isinstance(v, dict) and isinstance(result.get(key), dict) else v
    return result


def stream_formats(settings, base_settings):
    """Every camera's named formats, with the companions some of them name; as CMCapture reads them, a camera starts from its base."""
    devices = {d['uniqueName']: d for d in settings['AVCaptureDevices']}

    def of(name):
        device = devices[name]
        formats = device.get('MultiStream', {}).get('FigCaptureStreamFormats', {})
        if device.get('deviceInfoBase'):
            formats = merged(base_settings[device['deviceInfoBase']]['MultiStream']['FigCaptureStreamFormats'], formats)
        if device.get('baseCaptureDeviceUniqueName'):
            formats = merged(of(device['baseCaptureDeviceUniqueName']), formats)
        return formats

    def simple(f):
        binned = bool(f.get('Binned'))
        r = {k: int(f[k]) for k in ('SensorWidth', 'SensorHeight') if k in f}
        r['MaxFrameRate'] = int(f.get('MaxFrameRate', 60))
        r['AutoFocusSystem'] = int(f.get('AutoFocusSystem', 2))
        r['Binned'] = binned
        r['SIFREnabled'] = bool(f.get('SIFREnabled'))
        if r['SIFREnabled']:
            r['SIFRBinningFactor'] = int(f.get('SIFRBinningFactor') or (2 if binned else 1))
        if f.get('FES'):
            r['FESWidth'], r['FESHeight'] = int(f['FESWidth']), int(f['FESHeight'])
        return r

    result = {}
    for camera in CAMERAS:
        found = []
        for name in sorted(of(camera['Device']), key=lambda n: (n != 'Photo', n)):
            f = of(camera['Device'])[name]
            wanted = [f]
            for key, companion in f.items():
                if 'Companion' in key:
                    wanted += [merged({k: v for k, v in f.items() if 'Companion' not in k}, c) for c in (companion if isinstance(companion, list) else [companion]) if isinstance(c, dict)]
            for w in wanted:
                if 'SensorWidth' in w and simple(w) not in found:
                    found.append(simple(w))
        result[camera['PortType']] = found
    return result


def take(system):
    source = Path(system) / SETTINGS
    CACHE.mkdir(parents=True, exist_ok=True)
    files = sorted(source.glob('*.plist'))
    if not files:
        sys.exit(f'no settings in {source}')
    for f in files:
        shutil.copyfile(f, CACHE / f.name)
    print(f'{len(files)} files in {CACHE}')


def settings_to(directory):
    files = sorted(CACHE.glob('*.plist'))
    if not files:
        sys.exit(f'{CACHE} is empty: scripts/build-camera-plugin.py --take SYSTEM (the mounted iOS system image)')
    directory.mkdir(parents=True)
    all_settings = {f.name: plistlib.loads(f.read_bytes()) for f in files}
    clean = {name: trimmed(v) for name, v in all_settings.items()}
    for name, v in clean.items():
        (directory / name).write_bytes(plistlib.dumps(v, fmt=plistlib.FMT_BINARY))
    formats = stream_formats(clean['AVCaptureSession.plist'], clean)
    sensors = {}
    for port, v in clean['CameraSetup.plist']['TuningParameters'].items():
        if isinstance(v, dict) and 'DefaultSensorIDs' in v:
            ids = v['DefaultSensorIDs']
            sensors[port] = ids[0] if isinstance(ids, list) else ids
    streams = []
    for camera in CAMERAS:
        about = {k: v for k, v in camera.items() if k != 'Device'}
        about['Formats'] = formats[camera['PortType']]
        sensor = sensors.get(camera['PortType'], {'PortTypeBack': 0x904, 'PortTypeBackSuperWide': 0x633, 'PortTypeFront': 0x714}[camera['PortType']])
        about['SensorID'] = int(sensor, 0) if isinstance(sensor, str) else int(sensor)
        about['SensorWidth'] = max(f['SensorWidth'] for f in about['Formats'])
        about['SensorHeight'] = max(f['SensorHeight'] for f in about['Formats'])
        streams.append(about)
    return streams


def plug_in(directory):
    page = os.environ.get('UNIXNU_PAGE_SIZE', '4096')
    if page not in ('4096', '16384'):
        sys.exit(f'UNIXNU_PAGE_SIZE must be 4096 or 16384, got {page!r}')
    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    binary = directory / 'ISP.mediacapture'
    env = {k: v for k, v in os.environ.items() if k != 'SDKROOT'}
    subprocess.run(['xcrun', 'clang', '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-I', str(ROOT / 'hal'), '-I', str(ROOT / 'package'), '-O2', '-g0', '-fobjc-arc',
                    '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror', '-Wno-multichar', '-dynamiclib', '-install_name', '/System/Library/MediaCapture/ISP.mediacapture',
                    *(['-DCAMERA_DEBUG'] if os.environ.get('CAMERA_DEBUG') == '1' else []),
                    *sum((['-framework', f] for f in ('Foundation', 'CoreFoundation', 'CoreGraphics', 'CoreMedia', 'CoreVideo', 'IOKit')), []),
                    str(ROOT / 'hal/CameraPlugIn.m'), str(ROOT / 'hal/CameraHooks.m'), '-o', str(binary)], check=True, env=env)
    if ' _ISPCaptureDeviceCreate' not in subprocess.check_output(['nm', '-gU', str(binary)], text=True):
        sys.exit('the plug-in does not export ISPCaptureDeviceCreate')
    subprocess.run(['codesign', '--force', '--sign', '-', '--pagesize', page, '--identifier', 'org.unixnu.asteroids.isp', str(binary)], check=True)
    detail = subprocess.run(['codesign', '--display', '--verbose=4', str(binary)], capture_output=True, text=True, check=True).stderr
    return re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M).group(1)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--take':
        return take(sys.argv[2])
    if len(sys.argv) != 2 or sys.argv[1].startswith('-'):
        sys.exit(__doc__)
    out = Path(sys.argv[1]).resolve()
    shutil.rmtree(out / 'camera', ignore_errors=True)
    media = out / 'camera/MediaCapture'
    media.mkdir(parents=True)
    if not any(CACHE.glob('*.plist')):
        # The camera is optional: an image without it is built all the same.
        (out / 'report.json').write_text(json.dumps({'firmware_prefix': 'firmware/camera', 'directory': 'camera', 'staged': False,
                                                     'skipped_reason': "no copy of iOS's camera settings"}, indent=2) + '\n')
        print(f'Skipped the camera plug-in, camera=6 will not work: {CACHE} is empty (docs/camera.md, build-camera-plugin.py --take)')
        return
    streams = settings_to(out / 'camera' / MODEL)
    white = camera_tuning.build()
    if not white:
        print(f'The cameras have to learn how their colours differ: {camera_tuning.CACHE} lacks the tuning files (scripts/extract-files.py --section Cameras)')
    (media / 'streams.plist').write_bytes(plistlib.dumps({'Streams': streams, **({'White': white} if white else {})}))
    sensors = camera_sensors.build()
    if sensors:
        (out / 'camera/sensors.bin').write_bytes(sensors)
    else:
        print(f'Only the ultrawide camera will work: {camera_sensors.CACHE} lacks the sensor modules (scripts/extract-files.py --section Cameras)')
    cdhash = plug_in(media)
    (out / 'report.json').write_text(json.dumps({'firmware_prefix': 'firmware/camera', 'directory': 'camera', 'cdhash': cdhash, 'sensors': len(sensors or b''),
                                                 'formats': {s['PortType']: len(s['Formats']) for s in streams}}, indent=2) + '\n')
    print(f'camera plug-in: CDHash {cdhash}, ' + ', '.join(f"{s['Name']} {len(s['Formats'])} formats" for s in streams))


if __name__ == '__main__':
    main()
