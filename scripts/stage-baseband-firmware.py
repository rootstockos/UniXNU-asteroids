#!/usr/bin/env python3
"""Stage Apple's baseband firmware (Mav24, the iPhone17,4's) for the Data addon, where patches/xnu-12377/zzzzzzzzzo mounts it for CommCenter
(board variant "cellular"). iOS offers these files to the baseband at its start; here the CommCenter bridge takes the one it asks for
(xbl_cfg.elf) and drops it, and the phone's modem runs its own firmware. The file is Apple's and part of iOS: copy
/usr/standalone/update/Mav24.Release.bbfw of the root image (24A446) to .cache/apple-baseband/, or name it with UNIXNU_BASEBAND_FIRMWARE=FILE. It
never enters a repository or an image that is given away.

The two large files (the modem's code and its settings, 176 MB) are staged with their first 64 KiB only: nothing reads further, and the image has to
stay small. OUTPUT gets firmware/baseband/Mav24/ and report.json."""
import hashlib
import json
import os
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SHA256 = '39cbc0b0'   # version 3.02.02
SHORT = {'qdsp6sw.mbn': 0x10000, 'bbcfg.mbn': 0x10000}
PREFIX = 'firmware/baseband/Mav24'

out = Path(sys.argv[1]).resolve()
source = Path(os.environ.get('UNIXNU_BASEBAND_FIRMWARE') or ROOT / '.cache/apple-baseband/Mav24.Release.bbfw')
if not source.is_file():
    raise SystemExit(f'{source} is missing: the board variant "cellular" needs Apple\'s Mav24 firmware (see README.md)')
with source.open('rb') as handle:
    digest = hashlib.file_digest(handle, 'sha256').hexdigest() if hasattr(hashlib, 'file_digest') else hashlib.sha256(handle.read()).hexdigest()
if not digest.startswith(SHA256):
    raise SystemExit(f'{source}: not version 3.02.02 of Mav24.Release.bbfw')
target = out / PREFIX
target.mkdir(parents=True, exist_ok=True)
files = {}
with zipfile.ZipFile(source) as archive:
    for item in archive.infolist():
        name = item.filename
        if item.is_dir() or Path(name).name != name or name.startswith('.'):
            raise SystemExit(f'{source}: unexpected entry {name}')
        with archive.open(item) as handle:
            data = handle.read(SHORT.get(name, item.file_size))
        (target / name).write_bytes(data)
        files[name] = dict(bytes=len(data), of=item.file_size)
if 'Info.plist' not in files or 'xbl_cfg.elf' not in files:
    raise SystemExit(f'{source}: Info.plist or xbl_cfg.elf is missing')
# CommCenter's updater wants the device's boot ticket and only hands it on; there is none, and this is no imitation of one
(target / 'Caches').mkdir(exist_ok=True)
(target / 'Caches/apticket.der').write_bytes(b'UniXNU: this machine has no boot ticket\n')
(out / 'report.json').write_text(json.dumps(dict(staged=True, firmware_prefix=PREFIX, directory=PREFIX, source_sha256=digest, files=files), indent=2) + '\n')
print(f'Staged baseband firmware: {len(files)} files, {sum(f["bytes"] for f in files.values())} bytes')
