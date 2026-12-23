#!/usr/bin/env python3
"""Build the live access of a lab image: a root shell over Wi-Fi, and the tools it needs, for iOS 27 on the owner's own phone.

    build-live-access.py OUTPUT KEY.pub        adds OUTPUT/bin and OUTPUT/daemons; prints a JSON report

build-wifi-userspace.py calls it when UNIXNU_LIVE_ACCESS names a public key (ssh-ed25519), and only then. Never for a release: whoever
holds the private half is root on the phone. The key is compiled into the signed server; there are no passwords and no other account.
The host key is made on the phone at the first start. live-access=0 on the kernel command line keeps the server off.

    unixnu-live-access   package/live/LiveAccess.c: starts the server, announces _rootstock-live._tcp
    unixnu-dropbear, unixnu-dropbearkey, unixnu-scp    Dropbear with package/live/dropbear.patch
    unixnu-sh            mksh (iOS has no shell)           unixnu-toybox      file and text commands
    unixnu-gpubench      NativeMetal's tools/nm-gpubench, when UNIXNU_LIVE_GPUBENCH names nm_gpubench.mm
    unixnu-driver-NAME   other signed GPU drivers to switch to, when UNIXNU_LIVE_DRIVERS lists NAME=EXECUTABLE ...
    unixnu-launchctl     Procursus launchctl               unixnu-live        package/live/LiveTool.m: log, top, screenshot
    unixnu-bench         package/live/BenchTool.m: UI tests, with the kernel side of package/BenchProbe.h
    unixnu-arm64test     package/live/Arm64Test.m: a plain arm64 program, to count how often one starts
    unixnu-labapp        package/live/LabAppTool.m: puts the test app among iOS's apps and takes it away again
    unixnu-labcard/      that app (package/live/LabCard), only with UNIXNU_LIVE_LAB_APP=1; its hash is the one more this image trusts
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
LIVE = ROOT / 'package/live'
CACHE = ROOT / '.cache/live-access'
PORT = 2222
SOURCES = {
    'dropbear': ('https://github.com/mkj/dropbear', 'c83774d6d8271172def0d430af521b4605133e0d'),                 # DROPBEAR_2026.95
    'mksh': ('https://github.com/MirBSD/mksh', '341752823184238dc9b2b0a22b48da984f25442d'),
    'toybox': ('https://github.com/landley/toybox', '887dc6590e76e48f0f0d114730883ca2a3631cde'),
    'launchctl': ('https://github.com/ProcursusTeam/launchctl', '9b5578348f69001c765bfd35aa2a38e3af3dc1fd'),
}
# toybox's build scripts need GNU sed.
SED = ('https://ftp.gnu.org/gnu/sed/sed-4.9.tar.xz', '6e226b732e1cd739464ad6862bd1a1aba42d7982922da7a53519631d24975181')
TOYBOX_OFF = ('HTTPD', 'FTPGET', 'FTPPUT', 'MICROCOM', 'NETCAT', 'NC', 'TOYBOX_SUID')
TOYBOX_ON = ('TR',)   # not in toybox's default set
# Private headers of the macOS SDK that the iOS SDK leaves out.
HEADERS = ('libproc.h', 'net/route.h', 'sys/disk.h', 'sys/kern_control.h', 'sys/proc_info.h', 'sys/reboot.h')
BASE = {'platform-application': True, 'com.apple.private.security.no-container': True, 'com.apple.private.security.no-sandbox': True}
ENTITLEMENTS = {
    'unixnu-bench': {'com.apple.private.kernel.global-proc-info': True, 'com.apple.private.memorystatus': True},
    'unixnu-live': {'com.apple.QuartzCore.global-capture': True, 'com.apple.QuartzCore.secure-capture': True,
                    'com.apple.private.logging.stream': True, 'com.apple.private.logging.diagnostic': True,
                    'com.apple.private.kernel.global-proc-info': True, 'com.apple.system-task-ports.read': True, 'com.apple.private.memoryinfo': True,
                    'com.apple.backboard.client': True, 'com.apple.backboard.displaybrightness': True,
                    'com.apple.security.iokit-user-client-class': ['IOSurfaceRootUserClient']},
    # Containers from containermanagerd, installd's description of one app, one record into and out of LaunchServices' database.
    'unixnu-labapp': {'com.apple.private.MobileContainerManager.allowed': True, 'com.apple.private.security.container-manager': True,
                      'com.apple.private.security.storage.AppBundles': True,
                      'com.apple.private.mobileinstall.allowedSPI': ['CopyContainerizedAppInfoForLaunchServices'],
                      'com.apple.private.coreservices.can-register-install-results': True,
                      'com.apple.private.coreservices.canmaplsdatabase': True, 'com.apple.private.kernel.global-proc-info': True},
    # Its compositor and shared-surface scenarios make IOSurfaces, which the system policy otherwise refuses even without a sandbox.
    'unixnu-gpubench': {'com.apple.security.iokit-user-client-class': ['IOSurfaceRootUserClient']},
}


def run(*command, **kwargs):
    subprocess.run([str(part) for part in command], check=True, stdout=sys.stderr, **kwargs)


def sdk(name):
    return subprocess.check_output(['xcrun', '--sdk', name, '--show-sdk-path'], text=True).strip()


def source(name):
    url, commit = SOURCES[name]
    patch = LIVE / 'dropbear.patch' if name == 'dropbear' else None
    # A changed patch gets a folder of its own: the old one would go on without it.
    path = CACHE / (f'{name}-{commit[:12]}' + (f'-{hashlib.sha256(patch.read_bytes()).hexdigest()[:8]}' if patch else ''))
    if not (path / '.fetched').is_file():
        shutil.rmtree(path, ignore_errors=True)
        path.mkdir(parents=True)
        run('git', 'init', '-q', path)
        run('git', '-C', path, 'fetch', '-q', '--depth=1', url, commit)
        run('git', '-C', path, 'checkout', '-q', '--detach', commit)
        if patch:
            run('git', '-C', path, 'apply', patch)
        (path / '.fetched').touch()
    return path


def gnu_sed():
    prefix = CACHE / 'gnu-sed'
    if not (prefix / 'bin/sed').is_file():
        archive = CACHE / 'sed.tar.xz'
        run('curl', '-fsSL', '-o', archive, SED[0])
        if hashlib.sha256(archive.read_bytes()).hexdigest() != SED[1]:
            raise SystemExit('GNU sed: checksum differs')
        work = CACHE / 'sed-source'
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir()
        run('tar', 'xf', archive, '-C', work, '--strip-components', '1')
        run('./configure', f'--prefix={prefix}', '--disable-nls', '--disable-dependency-tracking', cwd=work)
        run('make', '-j8', 'install', cwd=work)
    return prefix / 'bin'


def toolchain(target):
    """A compiler command of one word (toybox wants that) with the headers the iOS SDK lacks."""
    include = CACHE / f'include-{target}'
    phone, mac = sdk('iphoneos'), sdk('macosx')
    if target == 'ios':
        for name in HEADERS:
            if not Path(phone, 'usr/include', name).is_file():
                (include / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(Path(mac, 'usr/include', name), include / name)
        flags = f'-target arm64e-apple-ios27.0 -isysroot {phone} -idirafter {include}'
    else:   # the same programs for the build Mac, to test them there (build-live-access.py --host)
        flags = f'-target arm64-apple-macos15.0 -isysroot {mac}'
    clang = subprocess.check_output(['xcrun', '-f', 'clang'], text=True).strip()
    compiler = CACHE / f'cc-{target}'
    compiler.write_text(f'#!/bin/sh\nexec {clang} {flags} "$@"\n')
    compiler.chmod(0o755)
    return compiler


def icon(size):
    """A PNG of the test app's icon: a light card on teal. iOS rounds the corners."""
    def colour(x, y):
        x, y = x / size, y / size
        if not (0.22 < x < 0.78 and 0.3 < y < 0.7):
            return b'\x1f\x7a\x7a'
        return b'\x1f\x7a\x7a' if 0.4 < y < 0.46 else b'\xf2\xf5\xf0'
    rows = b''.join(b'\0' + b''.join(colour(x, y) for x in range(size)) for y in range(size))
    return b'\x89PNG\r\n\x1a\n' + b''.join(struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body)) for kind, body in (
        (b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 2, 0, 0, 0)), (b'IDAT', zlib.compress(rows, 9)), (b'IEND', b'')))


def lab_app(folder, page):
    """The test app as a signed bundle, sandboxed like any other: a plain arm64 program with no rights besides its own container."""
    app = folder / 'LabCard.app'
    shutil.rmtree(folder, ignore_errors=True)
    app.mkdir(parents=True)
    info = plistlib.loads((LIVE / 'LabCard/Info.plist').read_bytes())
    program = app / info['CFBundleExecutable']
    run('xcrun', '--sdk', 'iphoneos', 'clang', '-target', f'arm64-apple-ios{info["MinimumOSVersion"]}', '-O2', '-Wall', '-Wextra', '-Werror', '-fobjc-arc',
        '-o', program, LIVE / 'LabCard/LabCard.m', *(part for name in ('UIKit', 'Metal', 'QuartzCore', 'Foundation', 'CoreGraphics') for part in ('-framework', name)))
    run('strip', '-x', program)
    program.chmod(0o755)
    (app / 'Info.plist').write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_BINARY))
    for scale in (2, 3):
        (app / f'AppIcon60x60@{scale}x.png').write_bytes(icon(60 * scale))
    entitlements = CACHE / 'entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({'application-identifier': info['CFBundleIdentifier'], 'com.apple.private.security.container-required': True}))
    run('codesign', '--force', '--sign', '-', '--pagesize', page, '--digest-algorithm', 'sha256', '--generate-entitlement-der', '--entitlements', entitlements, app)
    run('codesign', '--verify', '--strict', app)
    detail = subprocess.run(['codesign', '-d', '--verbose=4', app], check=True, capture_output=True, text=True).stderr
    return re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)[1]


def compile_all(key, target, output):
    env = {name: value for name, value in os.environ.items() if name not in ('SDKROOT', 'CC', 'CFLAGS', 'LDFLAGS')}
    cc = toolchain(target)
    work = CACHE / f'build-{target}'
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    built = {}

    path = work / 'dropbear'
    path.mkdir()
    host = '' if target == 'ios' else f'#define LIVE_UID getuid()\n#define LIVE_SHELL "{work}/mksh/mksh"\n'
    (path / 'localoptions.h').write_text(f'{host}#define LIVE_AUTHORIZED_KEY "{key}"\n' + (LIVE / 'dropbear-localoptions.h').read_text())
    disable = ('zlib', 'lastlog', 'utmp', 'utmpx', 'wtmp', 'wtmpx', 'pututline', 'pututxline', 'loginfunc', 'harden')
    run(source('dropbear') / 'configure', '--host=aarch64-apple-darwin', '--enable-bundled-libtom', *(f'--disable-{name}' for name in disable),
        f'CC={cc}', 'CFLAGS=-O2 -w', cwd=path, env=env)
    run('make', '-s', '-j8', 'PROGRAMS=dropbear dropbearkey scp', cwd=path, env=env)
    built.update({f'unixnu-{name}': path / name for name in ('dropbear', 'dropbearkey', 'scp')})
    if b'kern.start_guard' not in built['unixnu-dropbear'].read_bytes():   # with start-guard= the phone would restart in spite of a login
        raise SystemExit('the SSH server does not end the start guard')

    path = work / 'mksh'
    path.mkdir()
    run('sh', source('mksh') / 'Build.sh', '-r', cwd=path, env=dict(env, TARGET_OS='Darwin', CC=str(cc), CFLAGS='-O2'))
    built['unixnu-sh'] = path / 'mksh'

    path = work / 'toybox'
    shutil.copytree(source('toybox'), path, ignore=shutil.ignore_patterns('.git'))
    toybox = dict(env, PATH=f'{gnu_sed()}:{env["PATH"]}', CC=str(cc), HOSTCC=f'cc -isysroot {sdk("macosx")}', CFLAGS='-O2 -w', LDOPTIMIZE=' ',
                  NOSTRIP='1')
    run('make', '-s', 'macos_defconfig', cwd=path, env=toybox)
    config = path / '.config'
    config.write_text(''.join(line if not re.match(rf'CONFIG_({"|".join(TOYBOX_OFF)})=', line) else f'# {line.split("=")[0]} is not set\n'
                              for line in config.read_text().splitlines(True) if not re.match(rf'# CONFIG_({"|".join(TOYBOX_ON)}) is not set', line))
                      + ''.join(f'CONFIG_{name}=y\n' for name in TOYBOX_ON))
    run('make', '-s', '-j8', cwd=path, env=toybox)
    built['unixnu-toybox'] = path / 'toybox'
    commands = [name.lower() for name in re.findall(r'^CONFIG_([A-Z0-9_]+)=y', config.read_text(), re.M)
                if not name.startswith(('TOYBOX', 'IS_')) and name != 'TEST_GLUE']

    path = source('launchctl')
    if target == 'ios':
        built['unixnu-launchctl'] = work / 'launchctl'
        run(cc, '-O2', '-w', '-o', built['unixnu-launchctl'], *sorted(path.glob('*.c')),
            f'-Wl,-sectcreate,__TEXT,__info_plist,{path / "Info.plist"}', env=env)

    rows = [(name, 'unixnu-toybox') for name in commands] + [(name, 'unixnu-sh') for name in ('sh', 'ksh')]
    rows += [('toybox', 'unixnu-toybox'), ('scp', 'unixnu-scp'), ('launchctl', 'unixnu-launchctl'), ('live', 'unixnu-live'), ('bench', 'unixnu-bench'), ('gpubench', 'unixnu-gpubench'),
             ('arm64test', 'unixnu-arm64test'), ('labapp', 'unixnu-labapp')]
    (work / 'live_commands.h').write_text('static const char *const kCommands[][2] = {\n' + ''.join(
        f'    {{"{name}", "/usr/libexec/{program}"}},\n' for name, program in rows) + '};\n')
    strict = ('-O2', '-Wall', '-Wextra', '-Werror')
    built['unixnu-live-access'] = work / 'live-access'
    paths = [] if target == 'ios' else [f'-DSTATE="{work}/state"', f'-DPROGRAMS="{output}/bin/"', '-DLISTEN="127.0.0.1:"',
                                        '-DINTERFACE=kDNSServiceInterfaceIndexLocalOnly']
    run(cc, *strict, *paths, f'-I{work}', f'-DLIVE_PORT={PORT}', '-o', built['unixnu-live-access'], LIVE / 'LiveAccess.c', env=env)
    built['unixnu-live'] = work / 'live'
    run(cc, *strict, '-fobjc-arc', '-o', built['unixnu-live'], LIVE / 'LiveTool.m', '-framework', 'Foundation', '-framework', 'CoreGraphics',
        '-framework', 'ImageIO', '-framework', 'IOSurface', env=env)
    built['unixnu-bench'] = work / 'bench'
    run(cc, *strict, '-fobjc-arc', f'-I{ROOT / "package"}', '-o', built['unixnu-bench'], LIVE / 'BenchTool.m', '-framework', 'Foundation', env=env)
    built['unixnu-arm64test'] = work / 'arm64test'   # not arm64e: what a third-party app is
    run(cc, *([] if target == 'host' else ['-target', 'arm64-apple-ios27.0']), *strict, '-fobjc-arc', '-o', built['unixnu-arm64test'],
        LIVE / 'Arm64Test.m', '-framework', 'Foundation', env=env)
    built['unixnu-labapp'] = work / 'labapp'
    run(cc, *strict, '-fobjc-arc', '-o', built['unixnu-labapp'], LIVE / 'LabAppTool.m', '-framework', 'Foundation', env=env)
    benchmark = os.environ.get('UNIXNU_LIVE_GPUBENCH')
    if benchmark:
        built['unixnu-gpubench'] = work / 'gpubench'
        run(cc, '-O2', '-w', '-std=c++20', '-fobjc-arc', '-o', built['unixnu-gpubench'], benchmark, '-lc++', '-framework', 'Foundation',
            '-framework', 'Metal', '-framework', 'IOSurface', env=env)
    return built, commands


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('output', type=Path)
    parser.add_argument('key', type=Path)
    parser.add_argument('--host', action='store_true', help='build the programs for this Mac instead, to test them here')
    args = parser.parse_args()
    if os.environ.get('CI') or os.environ.get('GITHUB_ACTIONS'):
        raise SystemExit('live access is for lab images built by hand, not for CI')
    key = args.key.read_text().strip()
    if not re.fullmatch(r'ssh-ed25519 [A-Za-z0-9+/=]+( [\w.@-]+)?', key):
        raise SystemExit('live access needs one ssh-ed25519 public key')
    CACHE.mkdir(parents=True, exist_ok=True)
    built, commands = compile_all(key, 'host' if args.host else 'ios', args.output.resolve())
    page = os.environ.get('UNIXNU_PAGE_SIZE', '4096')
    (args.output / 'bin').mkdir(parents=True, exist_ok=True)
    (args.output / 'daemons').mkdir(exist_ok=True)
    report = {'port': PORT, 'commands': commands, 'sources': {name: commit for name, (_, commit) in SOURCES.items()}, 'programs': {},
              'drivers': {}}
    # UNIXNU_LIVE_DRIVERS="NAME=EXECUTABLE ...": signed NativeAdrenoMetal builds that this image trusts besides its own, to switch between
    # without another image (`phone driver NAME`). The code stays; the signature is made anew, because theirs covers the bundle's Info.plist too
    # and the builder checks every add-on file by itself.
    for name, path in (item.split('=', 1) for item in os.environ.get('UNIXNU_LIVE_DRIVERS', '').split()):
        if not re.fullmatch(r'[A-Za-z0-9._-]+', name) or name == 'original':
            raise SystemExit(f'not a driver name: {name}')
        target = args.output / 'bin' / f'unixnu-driver-{name}'
        run('codesign', '--verify', '--strict', path)
        shutil.copyfile(path, target)
        target.chmod(0o755)
        run('codesign', '--force', '--sign', '-', '--pagesize', page, '--identifier', 'org.blu-sharky.NativeAdrenoMetal', target)
        run('codesign', '--verify', '--strict', target)
        report['drivers'][name] = hashlib.sha256(target.read_bytes()).hexdigest()
    for name, path in built.items():
        target = args.output / 'bin' / name
        shutil.copyfile(path, target)
        target.chmod(0o755)
        run('strip', '-x', target)
        if args.host:
            continue
        entitlements = CACHE / 'entitlements.plist'
        extra = plistlib.loads((source('launchctl') / 'launchctl.xml').read_bytes()) if name == 'unixnu-launchctl' else ENTITLEMENTS.get(name, {})
        entitlements.write_bytes(plistlib.dumps({**BASE, **extra}))
        run('codesign', '--force', '--sign', '-', '--pagesize', page, '--digest-algorithm', 'sha256', '--generate-entitlement-der',
            '--identifier', 'org.unixnu.live.' + name.removeprefix('unixnu-'), '--entitlements', entitlements, target)
        run('codesign', '--verify', '--strict', target)
        detail = subprocess.run(['codesign', '-d', '--verbose=4', target], check=True, capture_output=True, text=True).stderr
        report['programs'][name] = re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)[1]
    lab = os.environ.get('UNIXNU_LIVE_LAB_APP', '0')
    if lab not in ('0', '1'):
        raise SystemExit('UNIXNU_LIVE_LAB_APP is 1 or 0')
    if lab == '1' and not args.host:
        report['lab_app'] = lab_app(args.output / 'bin/unixnu-labcard', page)
    (args.output / 'daemons/org.unixnu.live.access.plist').write_bytes(plistlib.dumps({
        'Label': 'org.unixnu.live.access', 'ProgramArguments': ['/usr/libexec/unixnu-live-access'], 'RunAtLoad': True,
        'KeepAlive': {'SuccessfulExit': False}, 'ThrottleInterval': 5, 'UserName': 'root', 'ProcessType': 'Interactive'}))
    print(json.dumps(report))


if __name__ == '__main__':
    main()
