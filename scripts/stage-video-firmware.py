#!/usr/bin/env python3
"""Stage the VPU firmware for the Data addon, under the path package/VideoProbe.cpp reads at the first session, and the camera's
image processor's for package/IcpProbe.cpp. The files are the "Video" and "Image processor" entries of proprietary-files.txt,
extracted beforehand by scripts/extract-files.py into .cache/firmware/ (they never enter a repository); this script only checks
them against their SHA-256 and copies them. Without the second one the CPU draws the cameras' preview. OUTPUT gets <prefix>/ and
report.json.

UNIXNU_VIDEO_TEST_CLIP=FILE[:FILE...] (made by scripts/make-video-test-clip.swift) also stages clips for the decode tests, as
firmware/video-test/clip.bin, clip1.bin and so on: the kernel's (video=4) plays the first, package/VtPlay.m all; for test images only."""
import argparse
import json
import os
import shutil
from pathlib import Path

from stage_firmware import ROOT, stage

ICP = 'Image processor (ICP: it runs IPE and BPS for the cameras; without it the CPU draws the preview)'

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('output', type=Path)
p.add_argument('--source', type=Path, default=ROOT / '.cache/firmware', help='the extracted firmware (default .cache/firmware)')
a = p.parse_args()
# The image processor's first: the report left in the end is the VPU's.
icp = (a.source / 'CAMERA_ICP.mbn').is_file()
if icp: stage(ICP, 'package/IcpProbe.cpp', 'kFirmware', a.output, a.source, "the image processor's firmware")
else: print("No CAMERA_ICP.mbn (scripts/extract-files.py): the CPU draws the cameras' preview")
stage('Video (Iris2 VPU, two pipes)', 'package/VideoProbe.cpp', 'kFirmware', a.output, a.source, 'VPU firmware')
out = a.output.resolve()
clip = os.environ.get('UNIXNU_VIDEO_TEST_CLIP')
if clip:
    (out / 'firmware/video-test').mkdir(exist_ok=True)
    for i, file in enumerate(clip.split(':')):
        shutil.copyfile(file, out / f"firmware/video-test/clip{i or ''}.bin")
    print('Staged the decode test clips: ' + clip)
if icp or clip:
    report = json.loads((out / 'report.json').read_text())
    report.update(firmware_prefix='firmware', directory='firmware')   # the whole prefix: all files
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
