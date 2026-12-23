#!/usr/bin/env python3
"""Stage the VPU firmware for the Data addon, under the path package/VideoProbe.cpp reads at the first session. The file is
the "Video" entry of proprietary-files.txt, extracted beforehand by scripts/extract-files.py into .cache/firmware/ (it never
enters a repository); this script only checks it against its SHA-256 and copies it. OUTPUT gets <prefix>/ and report.json.

UNIXNU_VIDEO_TEST_CLIP=FILE (made by scripts/make-video-test-clip.swift) also stages the clip of the kernel's decode test (video=4) as
firmware/video-test/clip.bin; for test images only."""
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
    shutil.copyfile(clip, out / 'firmware/video-test/clip.bin')
    report = json.loads((out / 'report.json').read_text())
    report.update(firmware_prefix='firmware', directory='firmware')   # the whole prefix: both files
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print('Staged the decode test clip: ' + clip)
