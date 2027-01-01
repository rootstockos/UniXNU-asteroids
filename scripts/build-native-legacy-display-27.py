#!/usr/bin/env python3
# asteroids: UniXNU/UniXNU-sheng 965460a scripts/build-gop-legacy-display-27.py (BSD-2-Clause-Patent) for the 3a on iOS 27: the class
# fixtures of the IPSW's device (legacy-display-24A446-d48.json, hid-device-24A446-d48.json for iPhone17,4, remapped from sheng's iPad17,3
# ones by remap-24A446-display-fixture.py), the board package as kits/asteroids, and this board's input and drivers (from
# build-native-legacy-display.py, the iOS 17 builder) in place of sheng's.
"""Bind the owned GOP backend to the original IOMobileFramebufferLegacy of the iOS/iPadOS 27 (24A446) fileset.

The class ABI (vtable targets and diversities, instance size, field offsets, original bindings) comes from the reviewed fixture
legacy-display-24A446.json. The kernel is arm64e: every vtable entry of the owned subclass must carry the diversity the original
callers authenticate with, so every original slot is declared under a name whose discriminator is that slot's diversity. Original
code is bound at its fileset address plus the collection slide; no original instruction or vtable is changed.
"""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from kernel_target import ARCH, IOS_VERSION, TRIPLE
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27':
    raise SystemExit('This Legacy display builder only supports arm64e iOS/iPadOS 27 (24A446).')
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
# The fixtures of the IPSW's device class: the class layouts are the same in every 24A446 kernelcache, the addresses are not.
# d48ap: iPhone17,4 (remapped by remap-24A446-display-fixture.py); j820ap: iPad17,3, sheng's own fixtures (UniXNU-sheng scripts/).
FIXTURES = {'d48ap': '-d48', 'j820ap': ''}
DEVICE_CLASS = os.environ.get('UNIXNU_IPSW_DEVICE_CLASS', '')
if DEVICE_CLASS not in FIXTURES:
    raise SystemExit(f'No 24A446 class fixtures for device class {DEVICE_CLASS!r} (have {sorted(FIXTURES)})')
ABI_PATH = Path(__file__).resolve().with_name(f'legacy-display-24A446{FIXTURES[DEVICE_CLASS]}.json')
HID_ABI_PATH = Path(__file__).resolve().with_name(f'hid-device-24A446{FIXTURES[DEVICE_CLASS]}.json')
abi = json.loads(ABI_PATH.read_text())
slide = int(abi['collection_slide'], 16)
# Original targets are fixed collection addresses. XnuPrelink recomputes the
# BTI/B adapter displacement after placing native text; no prior build is needed.
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R, N = abi['display'], abi['request'], abi['notify']


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


# Lab images built by hand with live access also get the UI tests' kernel side (package/BenchProbe.h); a release never has it.
BENCH = bool(os.environ.get('UNIXNU_LIVE_ACCESS'))
require(not BENCH or not (os.environ.get('CI') or os.environ.get('GITHUB_ACTIONS')), 'UNIXNU_LIVE_ACCESS is for lab images built by hand, not for CI')
BENCH_FLAGS = ('-DASTEROIDS_BENCH=1',) if BENCH else ()


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


# Prototypes of the original slots the owned backend overrides or calls; every other slot is an opaque dispatch target.
PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    # Slot 366: swap_wait_gated calls it (this only, result logged) after a swap waited 5 s, then cancels its own queue (slot 367).
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    # Slot 316 initializes optional family state and returns void; x0 is not an IOSurface result.
    'create_default_fb_surface': 'void create_default_fb_surface()',
    # Slots 214, 324, 325 and 357: reports about each picture for the clients that ask for them (picture-time). The first three are pure and
    # no other class of this kernel implements them; the names, arguments and request offsets are those of the macOS family (sheng's
    # gen-board-abi.py), whose slots have the same diversities 104 places later.
    'setNotifyTagMaskGated': 'IOReturn setNotifyTagMaskGated(uint32_t,void *,uint32_t)=0',
    'setFrameInfoNotificationState': 'IOReturn setFrameInfoNotificationState(void *,bool)=0',
    'doSwapInfoNotify': 'IOReturn doSwapInfoNotify(void *,const void *)=0',
    'finfoSupportIOSharedQueue': 'bool finfoSupportIOSharedQueue()',
    # Slots 229 and 266: what a power request of the compositor reaches here (NativeLegacyDisplay.cpp). 229 answers the client's selector 79 (kind,
    # argument, further arguments and their number, the answer and its size); 266 is asked by request_power_change alone. The names are ours.
    'getBlock': 'IOReturn getBlock(void *,uint32_t,uint32_t,const uint64_t *,uint32_t,void *,uint32_t)',
    'isSecondExternal': 'bool isSecondExternal()'}
by_slot = {slot: name for name, slot in abi['methods'].items()}
pure = {i for i, (t, _) in enumerate(slots) if t == slots[214][0]}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original iPadOS 27 (24A446) class, generated from {ABI_PATH.name}. Each original slot is declared
// under a name whose pointer-authentication discriminator is the original slot's diversity (the names below), so original
// callers authenticate the owned subclass's entries. Only qualified base prototypes may be called from source.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
#define NATIVE_LEGACY_PICTURE_TIME 1
#define NATIVE_LEGACY_POWER_REQUEST 1
static constexpr unsigned kLegacyCurrentSwap={D['current']},kLegacySwapInfoClients={D['swap_info_clients']};
static constexpr unsigned kRequestDropReasons={R['drop_reasons']},kRequestSwapInfoA={R['swap_info_a']},kRequestSwapInfoB={R['swap_info_b']};
static constexpr unsigned kNotifyAsyncReference={N['async_reference']},kNotifyMask={N['mask']},kNotifyLastTime={N['last_time']};
static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  // Transfer the factory reference to the family; its stop path releases this field.
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 // Tail queue: head {D['head']}, tail pointer {D['tail']}, each request's next {R['next']} and previous-link {R['prev']}; the head moves
 // to the current-swap slot {D['current']} for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(168, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')



def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi['family_text']))   # IOMobileGraphicsFamily's own text in this cache
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < 168 and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
# Absolute symbols get no fixup: a pointer to one is neither signed nor moved. Every original function is therefore reached through
# an owned stub in kernel text (the vtable signs and moves it like any native code), whose branch lands on the original. Data
# symbols are reached through GOT entries, which keep their absolute value.
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    target = f'{va:#x}'
    if name in DATA:
        # Reached through GOT entries: plain pointers that the emitter does not move.
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        # The absolute target lives in the other object, so the branch stays a relocation the linker resolves.
        addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

# The board probe and the owned support code, compiled with the kernel's own C++ flags.
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
source = ROOT / 'kits/asteroids/LegacyDisplayProbe.cpp'


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


def compile_c(src, dst, recipe='osfmk/DEVELOPMENT/startup.o.json', extra=()):
    """A C board core with the flags of one kernel C file (osfmk for the cores, bsd for the VFS readers)."""
    rc = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / recipe).read_text().strip().rstrip(','))
    cmd, args, i = [], rc['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rc['file']:
            cmd.append(str(src))
        elif value in ('-o', '-MF', '-MT', '-MJ'):
            if value == '-o':
                cmd += ['-o', str(dst)]
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only', '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(ROOT / 'kits/asteroids'),
            *extra]
    run(cmd, cwd=rc['directory'])


compile_cpp(source, OUT / 'LegacyDisplayProbe.o', BENCH_FLAGS)
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-gop-legacy-display-27.py. The iPadOS 27 IOSurface has no allocation-size getter: bound the copy by the
// surface's memory descriptor instead. Board probes not yet built for iPadOS 27 start nothing.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("sheng-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("sheng-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
// The board diagnostic page is not drawn on iPadOS 27: the keystore service's extension rows go nowhere.
extern "C" {char boot_progress_ext[8][48];}
// No boot progress animation runs on iPadOS 27: the scanout is always free and no pulse anchors to the framebuffer.
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
// Weak imports of the 2026-12 core drivers (GopFramebuffer, ArmCpu, AppleKeyStoreState, RamBlock) that only Sheng boards define. An
// undefined weak symbol does not link on arm64e, so each gets the value its caller reads as absent; a real definition elsewhere wins.
#define BOARD_WEAK extern "C" __attribute__((weak, visibility("hidden")))
BOARD_WEAK int native_aks_per_user_not_found(void) {return -1;}
BOARD_WEAK int native_aks_soft_screen_lock(void) {return -1;}
BOARD_WEAK void native_aks_call_detail(uint32_t,uint32_t,uint64_t,int32_t) {}
BOARD_WEAK bool native_dpu_ubwc_ready(void) {return false;}
BOARD_WEAK void native_dpu_set_scanout_slot(unsigned,uint64_t) {}
BOARD_WEAK bool native_dpu_retain_ubwc_companion(uint64_t,IOMemoryDescriptor **,uint32_t *,uint32_t *,uint32_t *,uint32_t *) {return false;}
BOARD_WEAK bool native_dpu_ubwc_companion_matches(uint64_t,const IOMemoryDescriptor *,bool) {return false;}
BOARD_WEAK void sheng_display_standby_notify(bool) {}
BOARD_WEAK void sheng_display_standby_wait_awake(void) {}
BOARD_WEAK int sheng_dpu_vblank_register(void (*)(void *),void *) {return -1;}
BOARD_WEAK void sheng_dpu_vblank_arm(bool) {}
BOARD_WEAK uint64_t sheng_dpu_vblank_last_abs(void) {return 0;}
BOARD_WEAK void sheng_gpu_note_display_wait(void) {}
BOARD_WEAK bool sheng_sched_has_active_gpu_render(void) {return false;}
// Adreno740 here has no lock-free ring read and no scanout waiters: the display stays on native_adreno_surface_fence.
BOARD_WEAK bool native_adreno_ring_done_lockfree(uint32_t *,uint32_t *) {return false;}
BOARD_WEAK bool native_adreno_both_rings_fences(uint32_t *,uint32_t *,uint32_t *,uint32_t *) {return false;}
BOARD_WEAK void native_adreno_scanout_released(void) {}
extern "C" { __attribute__((weak, visibility("hidden"))) volatile uint32_t native_external_display_active=0; __attribute__((weak, visibility("hidden"))) volatile uint32_t sheng_system_sleeping=0;
           __attribute__((weak, visibility("hidden"))) volatile uint32_t native_legacy_panel_off=0; }
// RamBlock's batched store read; ShengUfs here reads one run at a time (nonzero: done).
struct NativeUfsStoreRun { uint64_t rel; uint32_t blocks; void *dst; };
extern "C" int native_ufs_store_read(uint64_t,uint32_t,void *);
BOARD_WEAK int native_ufs_store_readv(const NativeUfsStoreRun *runs,uint32_t count) {
    for(uint32_t k=0;k<count;++k) if(!native_ufs_store_read(runs[k].rel,runs[k].blocks,runs[k].dst)) return 0;
    return 1;
}
''')
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')
# The keystore state service (AppleKeyStoreState) and its probe, unchanged from iPadOS 17.
keystore_source = ROOT / 'kits/asteroids/KeyStoreProbe.cpp'
compile_cpp(keystore_source, OUT / 'KeyStoreProbe.o')
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     keyevents / 'NativeKeyStoreEvents.o', keyevents_late])
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop / 'NativeGOPPresenter.o', gop_late])
# asteroids: keyboard, buttons and touch. The HID event driver (drivers/ShengHidInput, NATIVE_HID_SOURCE_API) is compiled against the
# public IOHIDFamily sources the OS profile pins, so every IOHIDDevice virtual keeps its real name and pointer-authentication
# discriminator, and is linked against the original IOHIDDevice of this fileset (the HID fixture). This is what sheng's
# build-sheng-source-drivers.py does for its own input; its Novatek touch and firmware are sheng's, so the steps are taken here.
import importlib.util
import shutil
import tomllib


def load_helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


UNIXNU = ROOT.parents[4]   # the UniXNU checkout of this tree (out/<device>/<os>/<config>/tree); it holds the OS profiles
profile = tomllib.loads((UNIXNU / 'profiles/os' / os.environ['UNIXNU_OS_PROFILE'] / 'profile.toml').read_text())
pins = {entry['name']: entry for entry in profile.get('source', [])}
require(all(pins.get(f, {}).get('commit') for f in ('IOStorageFamily', 'IOHIDFamily')), 'The OS profile pins IOStorageFamily and IOHIDFamily')
source_drivers = load_helper('source_drivers', ROOT / 'scripts/build-sheng-source-drivers.py')
storage_headers = load_helper('storage_headers', ROOT / 'scripts/prepare-storage-headers.py')
storage_src, hid_src = (ROOT / 'refer/IOStorageFamily').resolve(), (ROOT / 'refer/IOHIDFamily').resolve()
storage_headers.pinned_source(hid_src, pins['IOHIDFamily']['commit'])
storage_headers.pinned_source(storage_src, pins['IOStorageFamily']['commit'])
SRC = ROOT / 'build/asteroids-source-hid'
SRC.mkdir(parents=True, exist_ok=True)
header_report = storage_headers.prepare(storage_src, pins['IOStorageFamily']['commit'], SRC / 'headers')
include = SRC / 'headers/include'
for source_dir, relative in ((hid_src / 'IOHIDFamily', 'IOKit/hid'), (hid_src / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
    destination = include / relative
    destination.mkdir(parents=True, exist_ok=True)
    for path in sorted(source_dir.glob('*.h')):
        shutil.copyfile(path, destination / path.name)
sdk_kernel = Path(header_report['sdk']) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
hid_source = ROOT / 'drivers/ShengHidInput/NativeHidInput.cpp'
hid_command = source_drivers.compile_command(r, hid_source, SRC / 'NativeHidInput.o', ['-I', str(include), '-idirafter', str(sdk_kernel)],
                                             ['-I', str(ROOT / '.cache/xnu-work/osfmk'), '-DNATIVE_HID_SOURCE_API=1'])
run(hid_command, cwd=r['directory'])
hid_abi = json.loads(HID_ABI_PATH.read_text())
require(hid_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'The display and HID fixtures describe the same kernelcache')
hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == slots[214][0]}


def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    """[(symbol, signed word)] of the first count entries of vtable name (authenticated pointer relocations)."""
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


hid_raw = (SRC / 'NativeHidInput.o').read_bytes()
hid_found = object_symbols(hid_raw)
hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
by_diversity = {}
for i, (_, d) in enumerate(hid_slots):
    by_diversity.setdefault(d, []).append(i)
hid_vtables = [n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]
# An original method in an owned vtable is bound to the original entry of that slot; any other import by the slot whose
# discriminator its name has (sheng's rule).
slot_of = {}
for vt_name in hid_vtables:
    for i, entry in enumerate(object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))):
        if entry and '11IOHIDDevice' in entry[0]:
            require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: one slot in every owned vtable')
for name in sorted({n for n, _, k in hid_found if k == 1 and ('11IOHIDDevice' in n)} - set(hid_bindings)):
    if name in slot_of:
        slot = slot_of[name]
    else:
        matches = by_diversity.get(discriminator(name[1:]), [])
        require(len(matches) == 1, f'{name}: one original IOHIDDevice slot with its discriminator')
        slot = matches[0]
    require(slot not in hid_pure, f'{name}: not an abstract original slot')
    hid_bindings[name] = hid_slots[slot][0] + slide
for vt_name in hid_vtables:
    entries = object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))
    require(all(entries), f'{vt_name}: at least the {len(hid_slots)} IOHIDDevice entries')
    for i, (name, word) in enumerate(entries):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hid_slots[i][1],
                f'{vt_name} slot {i} ({name}) signed with the original diversity {hid_slots[i][1]:#x}')
        if '11IOHIDDevice' in name:
            require(hid_bindings.get(name) == hid_slots[i][0] + slide, f'{vt_name} slot {i} ({name}) is the original entry')
HID_DATA = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
hid_text, hid_addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(hid_bindings.items()):
    if name in HID_DATA:
        hid_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        hid_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        hid_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(OUT / 'hid-bindings.S').write_text(hid_text)
(OUT / 'hid-addresses.S').write_text(hid_addresses)
for stem in ('hid-bindings', 'hid-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])
hid_late = OUT / 'NativeHidInput.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp',
     SRC / 'NativeHidInput.o', hid_late])
hid_probe = ROOT / 'kits/asteroids/HidInputProbe.cpp'
compile_cpp(hid_probe, OUT / 'HidInputProbe.o')
input_objects = [hid_late, OUT / 'hid-bindings.o', OUT / 'hid-addresses.o', OUT / 'HidInputProbe.o']
print(f'HID: {len(hid_bindings)} original IOHIDDevice bindings, vtables {hid_vtables} match the original diversities')

# The 3a's board drivers, as the iOS 17 builder (build-native-legacy-display.py) builds them: CPU frequency, panel and brightness,
# speaker (TFA9873) and audio DSP, battery, buttons, FocalTech touch over GENI SPI, and the GPU power probe with NativeAdreno's staged
# classes. Their classes derive from xnu's own, so the kernel's flags give them its ABI. Classes registered late leave __mod_init_func;
# their probes run the initializers. The Metal accelerator is UniXNU's build-adreno740-accelerator.py archive on 27.
KITS = ROOT / 'kits/asteroids'
board_dir = OUT / 'board'
board_dir.mkdir(exist_ok=True)
board_objects = []
tfa_gen = ROOT / 'build/asteroids-tfa'
require((tfa_gen / 'AsteroidsTfaConfig.h').is_file(), 'build/asteroids-tfa/AsteroidsTfaConfig.h is missing; run prepare-asteroids-tfa.py first')
geni = ROOT / 'drivers/QcomGeniSpi'
require((geni / 'GeniSpi.c').is_file(), 'drivers/QcomGeniSpi (core submodule) is missing')
import re
gpu = tomllib.loads((KITS / '../board.toml').resolve().read_text())['gpu']
pool_base, pool_bytes = int(gpu['gmu_pool_base'], 0), int(gpu['gmu_pool_bytes'], 0)
board_h = (KITS / 'GpuPowerBoard.h').read_text()
require(int(re.search(r'#define GPB_GMU_POOL_BASE (0x[0-9A-Fa-f]+)ULL', board_h).group(1), 16) == pool_base and
        int(re.search(r'#define GPB_GMU_POOL_BYTES (0x[0-9A-Fa-f]+)ULL', board_h).group(1), 16) == pool_bytes,
        'board.toml [gpu] gmu_pool_* and GpuPowerBoard.h GPB_GMU_POOL_* differ')
require(int(re.search(r'#define GPB_UC_OPEN_TYPE (0x[0-9A-Fa-f]+)u', board_h).group(1), 16) ==
        int(re.search(r'NativeAdrenoPluginOpenType=(0x[0-9A-Fa-f]+)', (ROOT / 'drivers/Adreno740/NativeAdrenoPublish.cpp').read_text()).group(1), 16),
        'GpuPowerBoard.h GPB_UC_OPEN_TYPE and NativeAdreno NativeAdrenoPluginOpenType differ')
adreno, smmu4k, pm4 = ROOT / 'drivers/Adreno740', ROOT / 'kits/ArmSmmu4K', ROOT / 'kits/AdrenoPM4'
soc_kit = ROOT / 'kits/Sm7635Platform'
require((soc_kit / 'ShengGmu.c').is_file(), 'kits/Sm7635Platform is missing (select the Sm7635Platform component)')
adreno_flags = ('-I', str(adreno), '-I', str(smmu4k), '-I', str(pm4), '-I', str(soc_kit), '-Wno-incompatible-sysroot',
                '-DSHENG_GMU_POOL_BASE=UINT64_C(%#x)' % pool_base, '-DSHENG_GMU_POOL_BYTES=%#xu' % pool_bytes)
gmu_gen, hfi_kit = ROOT / 'build/sheng-gmu', ROOT / 'kits/AdrenoFirmware'
for header in ('ShengGmuVotesSource.h', 'ShengGmuCommandDbSource.h', 'ShengGmuSource.h', 'ShengGmuFirmware.h', 'ShengSqeFirmware.h',
               'ShengZapFirmware.h'):
    require((gmu_gen / header).is_file(), 'build/sheng-gmu/' + header + ' is missing; run prepare-asteroids-gmu-votes.py and prepare-asteroids-gmu.py first')
vote_flags = ('-I', str(KITS), '-I', str(soc_kit), '-I', str(hfi_kit), '-I', str(gmu_gen))
for stem, extra in [('CpuFreqProbe', ('-Os',)), ('CpuTopProbe', ()), ('PanelProbe', ()), ('AdspProbe', ()), ('WpssProbe', ()), ('BatteryProbe', ()), ('ButtonProbe', ()), ('TouchState', ()),
                    ('AsteroidsAudioProbe', ('-I', str(KITS), '-I', str(tfa_gen), '-Os')),   # -Os: native code ends one page below the collection's __DATA (ActivityRecorder.c)
                    ('AsteroidsTouchProbe', ('-I', str(geni), '-I', str(KITS))),
                    ('GpuPowerProbe', adreno_flags + vote_flags + ('-Os',))]:   # -Os: mostly one-time bring-up; the code window has no slack
    compile_cpp(KITS / (stem + '.cpp'), board_dir / (stem + '.o'), (*extra, *BENCH_FLAGS))
    board_objects.append(board_dir / (stem + '.o'))
if BENCH:
    compile_c(KITS / 'BenchProbe.c', board_dir / 'BenchProbe.bsd.o', recipe='bsd/DEVELOPMENT/kern_exec.o.json', extra=('-Os',))
    board_objects.append(board_dir / 'BenchProbe.bsd.o')
    compile_c(KITS / 'ThreadCounters.c', board_dir / 'ThreadCounters.bsd.o', recipe='bsd/DEVELOPMENT/kern_exec.o.json', extra=('-Os',))
    board_objects.append(board_dir / 'ThreadCounters.bsd.o')
    print('LAB KERNEL: kern.bench_touch, kern.bench_pin, kern.bench_stats')
# WifiNet: sheng's network side of the WiFi module (en0, the wireless framework's requests, DHCP through the packet filter).
for stem, extra in (('AsteroidsBacklight', ()), ('ShengAudioService', ()), ('ShengBattery', ()),
                    ('WifiNet', ('-I', str(KITS.resolve().parent / 'drivers/Ath11kWifi/include')))):
    compile_cpp(KITS / (stem + '.cpp'), board_dir / (stem + '.o'), extra)
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', f'--globalize-symbol=__GLOBAL__sub_I_{stem}.cpp',
         board_dir / (stem + '.o'), board_dir / (stem + '.late.o')])
    board_objects.append(board_dir / (stem + '.late.o'))
# NativeAdreno's classes the GPU power probe stages (the memory, VM and SMMU contexts, the ring, CP init, submit, the user client and
# the published service), as on iOS 17.
gmu_sources = [adreno / (n + '.cpp') for n in ('NativeAdrenoMemory', 'NativeAdrenoSmmuMemory', 'NativeAdrenoVm', 'NativeAdrenoGmuMemory',
                                               'NativeAdrenoSmmuContext', 'NativeAdrenoGmuContext', 'NativeAdrenoCpu', 'NativeAdrenoSha256',
                                               'NativeAdrenoGpuContext', 'NativeAdrenoRing', 'NativeAdrenoCpInit', 'NativeAdrenoPwrup',
                                               'NativeAdrenoSubmit', 'NativeAdrenoTimer', 'NativeAdrenoProfile', 'NativeAdrenoUserClient',
                                               'NativeAdrenoPublish', 'NativeAdrenoPool', 'NativeAdrenoPreempt')]
for src in gmu_sources:
    compile_cpp(src, board_dir / (src.stem + '.o'), adreno_flags)
    board_objects.append(board_dir / (src.stem + '.o'))
smmu_sources = sorted(smmu4k.glob('ArmSmmu4K*.c')) + [pm4 / 'AdrenoPM4.c']
vote_sources = [KITS / 'ShengGmuVotes.c', soc_kit / 'ShengGmuCommandDb.c', hfi_kit / 'AdrenoHfiVotes.c', hfi_kit / 'AdrenoHfiStartup.c',
                hfi_kit / 'AdrenoHfi.c', soc_kit / 'ShengGmu.c', hfi_kit / 'AdrenoFirmware.c']
kit_sources = [geni / 'GeniSpi.c', KITS / 'QcomRpmh.c'] + \
    [KITS / (n + '.c') for n in ('QcomMdt', 'FatVolume', 'QcomQrtr', 'ShengQrtr', 'QcomSmem', 'QcomSmp2p', 'QcomGlink', 'QcomQmp',
                                 'ShengBattmgr', 'ShengGpr', 'ShengAudioReach', 'GeniI2c', 'AsteroidsTfa9873', 'SafeRead')]
for sources_, extra, tag in ((smmu_sources, ('-I', str(smmu4k), '-I', str(pm4)), 'kit'), (vote_sources, vote_flags, 'kit'),
                             (kit_sources, ('-I', str(geni), '-I', str(KITS), '-I', str(tfa_gen)), 'board')):
    for src in sources_:
        dst = board_dir / f'{src.stem}.{tag}.o'
        compile_c(src, dst, extra=extra)
        board_objects.append(dst)
# asteroids: the WiFi module (drivers/Ath11kWifi: ath11k on the WCN6750's hybrid bus) and the board's worker for it (AsteroidsWifi.cpp, wifi=5),
# with its Data firmware reader (VFS, BSD flags). ATH11K_WIFI_DIR names another checkout of the module.
WIFI = Path(os.environ.get('ATH11K_WIFI_DIR') or KITS.resolve().parent / 'drivers/Ath11kWifi')
require((WIFI / 'include/nw_abi.h').is_file(), f'{WIFI}: the Ath11kWifi module is missing')
compile_cpp(KITS / 'AsteroidsWifi.cpp', board_dir / 'AsteroidsWifi.o', ('-I', str(WIFI / 'include'), '-I', str(KITS)))
board_objects.append(board_dir / 'AsteroidsWifi.o')
compile_c(KITS / 'ActivityRecorder.c', board_dir / 'ActivityRecorder.o')   # the 10 ms recorder AsteroidsWifi.cpp freezes at a WPSS fatal
board_objects.append(board_dir / 'ActivityRecorder.o')
compile_c(KITS / 'AsteroidsWifiFiles.c', board_dir / 'AsteroidsWifiFiles.bsd.o', recipe='bsd/DEVELOPMENT/kern_exec.o.json')
board_objects.append(board_dir / 'AsteroidsWifiFiles.bsd.o')
wifi_build = subprocess.check_output(['python3', str(ROOT / 'scripts/build-ath11k-wifi.py'), str(WIFI), str(board_dir / 'ath11k-wifi')],
                                     timeout=3600, text=True)
wifi_objects = [Path(line.split(' ', 1)[1]) for line in wifi_build.splitlines() if line.startswith('OBJ ')]
require(wifi_objects, 'build-ath11k-wifi.py built no objects')
board_objects += wifi_objects
print(f'WiFi module (ath11k): {len(wifi_objects)} objects')
# asteroids: Bluetooth (bluetooth=1): the WCN6750's controller through QcaBluetooth (drivers/QcaBluetooth, sheng's component built for
# QCA_WCN6750 by scripts/build-qca-bluetooth.py with the UART clock of package/AsteroidsGeniUart.c), the board's worker
# (BluetoothProbe.cpp). QCA_BLUETOOTH_DIR names another
# checkout of the component.
BLUETOOTH = Path(os.environ.get('QCA_BLUETOOTH_DIR') or KITS.resolve().parent / 'drivers/QcaBluetooth')
require((BLUETOOTH / 'include/qbt.h').is_file(), f'{BLUETOOTH}: the QcaBluetooth module is missing')
compile_cpp(KITS / 'BluetoothProbe.cpp', board_dir / 'BluetoothProbe.o', ('-I', str(BLUETOOTH / 'include'), '-I', str(KITS)))
board_objects.append(board_dir / 'BluetoothProbe.o')
# Its firmware reader (package/BluetoothFirmware.c) is UniXNU's source storage runtime's (build-sheng-source-storage.py).
bluetooth_build = subprocess.check_output(['python3', str(ROOT / 'scripts/build-qca-bluetooth.py'), str(BLUETOOTH),
                                           str(board_dir / 'qca-bluetooth'), '--tree', str(ROOT), '--package', str(KITS)],
                                          timeout=1800, text=True)
bluetooth_objects = [Path(line.split(' ', 1)[1]) for line in bluetooth_build.splitlines() if line.startswith('OBJ ')]
require(bluetooth_objects, 'build-qca-bluetooth.py built no objects')
board_objects += bluetooth_objects
print(f'Bluetooth (QcaBluetooth, WCN6750): {len(bluetooth_objects)} objects')
# asteroids: the VPU (video=N, board.toml has 5 for iOS): the Iris core of QcomIris (drivers/QcomIris, sheng's component with this board's VPU 2
# variant), its platform (VideoProbe.cpp), the video clock controller and the apps SMMU domain. QCOM_IRIS_DIR names another checkout.
IRIS = Path(os.environ.get('QCOM_IRIS_DIR') or KITS.resolve().parent / 'drivers/QcomIris')
require((IRIS / 'include/QcomIrisCore.h').is_file(), f'{IRIS}: the QcomIris module is missing')
for name in ('Sm7635VideoCc', 'Sm8550AppsSmmu'):
    compile_c(KITS / (name + '.c'), board_dir / (name + '.board.o'), extra=('-I', str(KITS), '-Os'))
    board_objects.append(board_dir / (name + '.board.o'))
# The encoder, iOS's HEIC photos through the VPU (VtHost.cpp, vt-encode=), is built for iOS; UNIXNU_VIDEO_ENCODER=0 leaves it out, 1 builds it
# elsewhere. UNIXNU_VIDEO_ENCODE_TEST=1 builds only the device and its test (VideoEncodeTest.cpp, video=4 video-encode=1), and iOS is told of no
# encoder. Either is built for size and takes the place of the kernel's decode test: the code window has no room for all. Test clips bring that back.
encode_test = os.environ.get('UNIXNU_VIDEO_ENCODE_TEST') == '1'
by_default = os.environ['UNIXNU_OS_PROFILE'].startswith('ios-') and not encode_test and not os.environ.get('UNIXNU_VIDEO_TEST_CLIP')
encoder = os.environ.get('UNIXNU_VIDEO_ENCODER', '1' if by_default else '0') == '1'
require(not (encoder and encode_test), 'UNIXNU_VIDEO_ENCODER and UNIXNU_VIDEO_ENCODE_TEST do not fit one kernel')
os.environ['UNIXNU_VIDEO_ENCODER'] = '1' if encoder else '0'   # for build-qcom-iris.py
iris_build = subprocess.check_output(['python3', str(KITS.resolve().parent / 'scripts/build-qcom-iris.py'), str(IRIS),
                                      str(board_dir / 'qcom-iris'), '--tree', str(ROOT)], timeout=1800, text=True)
iris_objects = [Path(line.split(' ', 1)[1]) for line in iris_build.splitlines() if line.startswith('OBJ ')]
require(iris_objects, 'build-qcom-iris.py built no objects')
# After the build above, which fetches the HFI constants. The decoder device's tables are allocated at the first session. VtHost and
# VtParavirt: VideoToolbox's paravirtualized codecs over it (video=5), the transport's classes registered late.
for src in (KITS / 'VideoProbe.cpp', *([KITS / 'VideoEncodeTest.cpp'] if encode_test else [] if encoder else [KITS / 'VideoDecodeTest.cpp']),
            IRIS / 'kernel/IrisMedia.cpp', IRIS / 'kernel/VtHost.cpp', IRIS / 'kernel/VtParavirt.cpp'):
    compile_cpp(src, board_dir / (src.stem + '.o'),
                ('-I', str(IRIS / 'include'), '-I', str(IRIS / 'kernel'), '-I', str(IRIS / 'deps/linux/drivers/media/platform/qcom/iris'),
                 '-I', str(IRIS / 'shim'), '-I', str(smmu4k), '-I', str(KITS), '-DQCOM_IRIS_HEAP_TABLES=1',
                 '-DQCOM_IRIS_VPU2=1', '-Oz' if encoder or encode_test and src.parent == KITS else '-Os',
                 *(['-DVIDEO_TEST_ENCODER=1'] if encode_test else []),
                 *(['-DQCOM_IRIS_ENABLE_ENCODER=1'] if encoder or encode_test and src.stem not in ('VtHost', 'VtParavirt') else [])))
    if src.stem != 'VtParavirt': board_objects.append(board_dir / (src.stem + '.o'))
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_VtParavirt.cpp',
     board_dir / 'VtParavirt.o', board_dir / 'VtParavirt.late.o'])
board_objects.append(board_dir / 'VtParavirt.late.o')
board_objects += iris_objects
# The cameras' bring-up (camera=N, board.toml has 6 for iOS): steps in CameraHw.c, the kernel's side in CameraProbe.cpp, the camera's I2C from QcomCamera.
for name in ('QcomCamCci', 'CameraHw'):
    compile_c(KITS / (name + '.c'), board_dir / (name + '.board.o'), extra=('-I', str(KITS), '-Oz'))
    board_objects.append(board_dir / (name + '.board.o'))
compile_cpp(KITS / 'CameraProbe.cpp', board_dir / 'CameraProbe.o', ('-I', str(KITS), '-I', str(smmu4k), '-Oz'))
board_objects.append(board_dir / 'CameraProbe.o')
# Its service for iOS's capture plug-in (camera=6), whose classes are registered late.
compile_cpp(KITS / 'CameraService.cpp', board_dir / 'CameraService.o', ('-I', str(KITS), '-Oz'))
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_CameraService.cpp',
     board_dir / 'CameraService.o', board_dir / 'CameraService.late.o'])
board_objects.append(board_dir / 'CameraService.late.o')
# The cameras' image processor (icp=N, board.toml has 7), for iOS as the encoder is: a kernel with one of the video tests has no room for it.
if by_default:
    for name in ('IcpWire', 'IcpPicture', 'IcpColour'): compile_c(KITS / f'{name}.c', board_dir / f'{name}.board.o', extra=('-I', str(KITS), '-Oz'))
    compile_cpp(KITS / 'IcpProbe.cpp', board_dir / 'IcpProbe.o', ('-I', str(KITS), '-I', str(smmu4k), '-Oz'))
    board_objects += [board_dir / 'IcpWire.board.o', board_dir / 'IcpPicture.board.o', board_dir / 'IcpColour.board.o', board_dir / 'IcpProbe.o']
print(f'VPU (QcomIris): {len(iris_objects)} objects' + (', with the encoder and its test' if encode_test else ', with the encoder' if encoder else ''))
# The audio DSP firmware reader (sheng_fw_*, which AdspProbe uses): a VFS reader, so with kern_exec's BSD flags, as iPadOS 17's
# boot progress kit builds it (build-boot-progress.py).
compile_c(KITS / 'AdspFirmware.c', board_dir / 'AdspFirmware.bsd.o', recipe='bsd/DEVELOPMENT/kern_exec.o.json',
          extra=('-I', str(geni), '-I', str(KITS)))
board_objects.append(board_dir / 'AdspFirmware.bsd.o')
compile_c(KITS / 'LegacyDisplayStubs.c', board_dir / 'LegacyDisplayStubs.o')
board_objects.append(board_dir / 'LegacyDisplayStubs.o')
input_objects += board_objects
print(f'Board drivers: {len(board_objects)} objects')
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o', OUT / 'original-addresses.o', OUT / 'LegacyDisplayProbe.o',
     OUT / 'LegacyDisplaySupport27.o', gop_late, OUT / 'KeyStoreProbe.o', keyevents_late, *input_objects])
sources = [ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp', ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
           ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp', ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
           ROOT / 'drivers/GopFramebuffer/NativeHalfCodes.h', ROOT / 'drivers/GopFramebuffer/NativeScanReturn.h',
           ROOT / 'drivers/GopFramebuffer/NativeTimedPresent.h', source, ABI_PATH, HID_ABI_PATH, keystore_source,
           ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp', hid_source, hid_probe, *gmu_sources, *smmu_sources, *vote_sources,
           KITS / 'AsteroidsWifi.cpp', KITS / 'AsteroidsWifiFiles.c',
           KITS / 'BluetoothProbe.cpp', KITS / 'BluetoothFirmware.c', KITS / 'BluetoothFirmware.h', KITS / 'WcnPower.h',
           KITS / 'CameraProbe.cpp', KITS / 'CameraService.cpp', KITS / 'CameraService.h', KITS / 'CameraHw.c', KITS / 'CameraHw.h', KITS / 'CameraLight.h', KITS / 'QcomCamCci.c', KITS / 'QcomCamCci.h',
           KITS / 'VideoProbe.cpp', KITS / 'VideoDecodeTest.cpp', KITS / 'VideoEncodeTest.cpp', KITS / 'VideoEncodeTest.h', KITS / 'Sm7635VideoCc.c', KITS / 'Sm8550AppsSmmu.c', KITS / 'ShengScm.h',
           KITS / 'AppsSmmuLock.h', KITS / 'AsteroidsGeniUart.c', KITS / 'AsteroidsGeniUart.h',
           *kit_sources, *[KITS / (stem + '.cpp') for stem in ('CpuFreqProbe', 'CpuTopProbe', 'PanelProbe', 'AdspProbe', 'WpssProbe', 'BatteryProbe', 'ButtonProbe',
                                                               'TouchState', 'AsteroidsAudioProbe', 'AsteroidsTouchProbe', 'GpuPowerProbe',
                                                               'AsteroidsBacklight', 'ShengAudioService', 'ShengBattery')],
           KITS / 'LegacyDisplayStubs.c', KITS / 'GpuPowerBoard.h', tfa_gen / 'AsteroidsTfaConfig.h']
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources}, generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'], device_class=DEVICE_CLASS, compiled_object_sha256=sha(obj), archive_sha256=sha(archive),
    bindings={n: hex(v) for n, v in bindings.items()}, hid_bindings={n: hex(v) for n, v in hid_bindings.items()},
    virtual_entries=len(slots), owned_entries=owned, inherited_native_entries=native, original_bindings='fixed-collection-addresses',
    original_instructions_modified=False), indent=2) + '\n')
print(f'Built the owned Legacy backend on the 24A446 class ({DEVICE_CLASS}): {len(owned)} owned, {len(native)} native, '
      f'{len(bindings)} original bindings')
