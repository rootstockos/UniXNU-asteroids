#!/usr/bin/env python3
"""Fail if a kernel or payload can take signed lab drivers (make-lab-driver-patch.py). For everything that leaves the lab.

    check-no-lab-driver.py FILE... [--key PUBLIC.pem]

Looks for the sysctl, its log text and the record's fixed text, and with --key for the key itself."""
import argparse
import importlib.util
from pathlib import Path
import sys

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('files', nargs='+', type=Path)
parser.add_argument('--key', type=Path)
args = parser.parse_args()
marks = {'the sysctl or its symbols': b'lab_driver', 'its log text': b'[lab-driver]', 'the record text': b'UniXNU lab driver'}
if args.key:
    spec = importlib.util.spec_from_file_location('patch', Path(__file__).with_name('make-lab-driver-patch.py'))
    patch = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(patch)
    marks['the lab key'] = patch.modulus(args.key.read_text())
failed = False
for path in args.files:
    data = path.read_bytes()
    found = [name for name, mark in marks.items() if mark in data]
    failed |= bool(found)
    print(f'{path}: ' + (f'NOT for release, has {", ".join(found)}' if found else 'no lab driver switch'))
sys.exit(failed)
