#!/usr/bin/env python3
"""Stage the VPU firmware for the Data addon, under the path package/VideoProbe.cpp reads at the first session. The file is
the "Video" entry of proprietary-files.txt, extracted beforehand by scripts/extract-files.py into .cache/firmware/ (it never
enters a repository); this script only checks it against its SHA-256 and copies it. OUTPUT gets <prefix>/ and report.json.

UNIXNU_VIDEO_TEST_CLIP=FILE[:FILE...] (made by scripts/make-video-test-clip.swift) also stages clips for the decode tests, as
firmware/video-test/clip.bin, clip1.bin and so on: the kernel's (video=4) plays the first, package/VtPlay.m all; for test images only.

UNIXNU_ICP_FIRMWARE=FILE, the phone's CAMERA_ICP.mbn, also stages it for package/IcpProbe.cpp; for test images only."""
import argparse
import json
import os
import shutil
from pathlib import Path

from stage_firmware import ROOT, stage

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('output', type=Path)
p.add_argument('--source', type=Path, default=ROOT / '.cache/firmware', help='the extracted firmware (default .cache/firmware)')
a = p.parse_args()
stage('Video (Iris2 VPU, two pipes)', 'package/VideoProbe.cpp', 'kFirmware', a.output, a.source, 'VPU firmware')
clip = os.environ.get('UNIXNU_VIDEO_TEST_CLIP')
if clip:
    out = a.output.resolve()
    (out / 'firmware/video-test').mkdir(exist_ok=True)
    for i, file in enumerate(clip.split(':')):
        shutil.copyfile(file, out / f"firmware/video-test/clip{i or ''}.bin")
    report = json.loads((out / 'report.json').read_text())
    report.update(firmware_prefix='firmware', directory='firmware')   # the whole prefix: both files
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('Staged the decode test clips: ' + clip)
icp = os.environ.get('UNIXNU_ICP_FIRMWARE')
if icp:
    out = a.output.resolve()
    (out / 'firmware/icp').mkdir(exist_ok=True)
    shutil.copyfile(icp, out / 'firmware/icp/CAMERA_ICP.mbn')
    report = json.loads((out / 'report.json').read_text())
    report.update(firmware_prefix='firmware', directory='firmware')
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('Staged the image processor\'s firmware: ' + icp)
