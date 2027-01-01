# UniXNU-asteroids

[UniXNU](https://github.com/UniXNU/UniXNU) device repository for the **Nothing Phone (3a)** (`asteroids`, Qualcomm
SM7635 "Volcano"). Work in progress: not hardware-complete, and nothing here is meant to be flashed yet (images are booted with
`fastboot boot`; the OS lives in `userdata`).

| Repository | Contents |
|---|---|
| [rootstockos/uefi-asteroids](https://github.com/rootstockos/uefi-asteroids) (branch `asteroids`) | Mu-Silicium UEFI port: `VolcanoPkg` and `asteroidsPkg` |
| [rootstockos/UniXNU](https://github.com/rootstockos/UniXNU) (branch `asteroids`) | the UniXNU core fork the port builds with: v3/v4 boot images, the payload carried in the kernel image, bring-up patches, CI |
| [rootstockos/NativeMetal](https://github.com/rootstockos/NativeMetal) (branch `asteroids`) | the Metal driver, with the Adreno 810 port; built separately and packaged by the runtime step |
| [rootstockos/UniXNU-sm7635-common](https://github.com/rootstockos/UniXNU-sm7635-common) | the shared SM7635 profile (device format 2): CPUs, GIC, UFS and Adreno 810 resources |
| this repository | `board.toml`, `dts/asteroids.dts`, kernel defconfigs, board XNU patches, device package (`kits/asteroids`), device scripts |

The repository uses UniXNU's device format 2 (`schema_version = 2`): the SM7635 SoC profile, the iPadOS 17.7.11 (21H461) OS
profile and catalog components. Its own driver forks are submodules at their catalog paths, where they take precedence over
UniXNU's:

| Module | Repository | Use |
|---|---|---|
| `drivers/ShengUfs` | [rootstockos/NativeUfs](https://github.com/rootstockos/NativeUfs) (branch `asteroids`) | UFS root in `userdata` |
| `drivers/Adreno740` | [rootstockos/NativeAdreno](https://github.com/rootstockos/NativeAdreno) (branch `asteroids`) | Adreno 810 (gen8): GMU, ring, submits and the user client |
| `drivers/ArmDTPlatform` | [rootstockos/ArmDTPlatform](https://github.com/rootstockos/ArmDTPlatform) (branch `asteroids`) | Platform expert; forwards the wall clock to the PMIC RTC (counter + offset on Data) |
| `drivers/ShengHidInput` | [UniXNU/ShengHidInput](https://github.com/UniXNU/ShengHidInput) | HID touch and buttons |
| `drivers/GopFramebuffer` | [rootstockos/GopFramebuffer](https://github.com/rootstockos/GopFramebuffer) (branch `asteroids`: UniXNU's current driver with this board's scanout pipes; `archive/2026-12-22/ipados-17` holds the iPadOS 17 fork) | GOP framebuffer, zero-copy scanout and the GPU copy presenter |
| `kits/AdrenoFirmware` | [rootstockos/AdrenoFirmware](https://github.com/rootstockos/AdrenoFirmware) (branch `asteroids`) | GMU/HFI kit with the A8xx performance table and votes |

## State (2026-12-25)

**iOS 27.0.1 (24A446, the iPhone17,4 images)** is the profile in daily use. On a 12 GB / 256 GB phone it is started from memory with
`fastboot boot` and runs with GPU drawing, touch, buttons, brightness, sound with volume, Wi-Fi and the right date; what was measured
is in `porting.toml`. These measurements are all from the 12 GB phone.

What does not work or was not tried:

- There is no system sleep and no battery or charging status. How long the phone runs on its battery has not been measured.
- A hung GPU is not restarted. A freeze that Maps could cause is repaired (2026-12-23, `porting.toml`, area `gpu`).
- Opening an app takes about a second until its own picture is there (Weather 1.0 s, Maps 0.7 s for a fresh start).
- It is not yet as smooth as an iPhone: most system animations run at 60 to 90 frames per second instead of 120, and Maps still
  drops frames while zooming.
- Protected video, the camera and pairing a Bluetooth device are untested.

Notes on iOS 27:

- Kernel (2026-11-14): the iPhone kernelcache leaves less room, so `patches/xnu-12377-ios27` moves DTrace's probe records out of
  `__DATA_CONST`.
- Data seed: a seed without `Offline Dictation Status` (`com.apple.assistant.support`) makes typing slow, because each dictation
  availability query announces a change and the iPhone keyboard's dock rebuilds itself in a loop. UniXNU 1f3f2a8 seeds it empty
  (2026-12-02; `scripts/seed-data-prefs.py` adds it to an existing seed, which then needs one boot with `data-reset=1`).
- Sound (2026-11-14): no 27 profile had ever enabled it (`audio=1` and the audio server plug-in were missing). With both,
  the plug-in posing as the built-in Codec device, a ringtone preview plays through the speakers; the volume buttons and the
  slider work (2026-12-23); the lock and keyboard clicks were silent when last checked;
  capture runs, but what the microphone records is unchecked. Since the add-on's `audio/` mount, the Bluetooth HAL plug-in's
  XPC listeners fail in a loop in the audio server. Tested on iOS 27 only.
  Since 2026-12-23 Safari's videos have sound: the audio server's thread with their long buffers was refused by the kernel's
  real-time limit, which counts in ticks of a slower timer than Apple's.
- Video (2026-12-23): `video=5` lets VideoToolbox decode H.264 and HEVC on the VPU (`drivers/QcomIris`), checked picture by
  picture up to 1080p. On by default for iOS since 2026-12-26; VP9, 10-bit, sleep and recovery after errors are untested. The firmware `vpu20_2v.mbn` is
  in `proprietary-files.txt`.
- HEIC photos on the VPU (2026-12-26, on by default for iOS): `video=5` also lets the Camera app's photos be coded by the VPU,
  in 0.2 to 0.3 s. In the last two runs all 13 photos were saved. Known problem: before that, once in 11 photos the VPU's firmware stopped with an
  error, which loses the photo; the ones after it are coded in software until the next start. `vt-encode=0` goes back to iOS's software encoder,
  and a kernel built with `UNIXNU_VIDEO_ENCODER=0` has no encoder.
- Video recording (2026-12-30, on by default for iOS): the Camera app records 1080p at 30 pictures a second, coded by the VPU, without sound. 4K is too
  slow. `vt-encode=1` leaves the VPU the photos alone.
- Cameras (2026-12-25, on by default for iOS 27 since 2026-12-26): iOS's Camera app shows live pictures from all four cameras:
  0.5x ultrawide, 1x main, 2x tele, and front. Main and tele focus, by themselves and by a tap; no sound.
  The camera's image processor draws the preview (`icp=7`, the default). `docs/camera.md`.
- Bluetooth (2026-11-14): the WCN6750 through sheng's QcaBluetooth (`drivers/QcaBluetooth`), firmware read from the
  `bluetooth_a/b` partition, iOS 27 only: the controller starts and scanning works. Pairing, Bluetooth audio and sleep/wake
  are untested.
- Restart: most restarts on 27 (iOS and iPadOS) ended in a `vnode_rele_ext: usecount -ve` panic when the root was
  unmounted; the 27 kernels lacked UniXNU's kernproc root reference fix (`native-union-root-checkdirs.patch`, only in the
  iPadOS 17 series). UniXNU 69520db adds it to the 27 series (upstream UniXNU/UniXNU#248); the restarts checked since
  (four boots, 2026-11-15 to 2026-12-02) completed without the panic.
- Lite mode (`lite=1`) also leaves out `fairplayd.H2`, `fskitd` and `aonsensed` (2026-11-15), which kept relaunching;
  no launchd job relaunched in the next boot.
  Since 2026-12-23 also `lskdd`, which restarted every second from the sixth minute on. `lite-keep=com.apple.lskdd` starts it again.
  Also `spotlightknowledged.updater`, which crashed once in every start: it asks for a file protection class that a new file on
  our unencrypted Data volume does not get. Search itself stays.
- Upstream (2026-11-30 and 2026-12-02): UniXNU, Adreno740, GopFramebuffer, ArmDTPlatform, ShengUfs, AdrenoFirmware and
  XnuPrelink are merged with upstream (UniXNU 11837dd). Upstream's metal2vulkan asks for host-cached coherent memory,
  which the Adreno 810 lacks (no IO coherence), so without UniXNU's `patches/metal2vulkan/0101` everything was drawn
  on the CPU; with it the 2026-12-02 boot made 4,677 GPU submissions in 7.5 minutes, with no GPU faults or stalls.

**iPadOS 27.0.1 (24A446, the iPad17,3 images)** boots from UFS to the home screen on all eight cores (2026-11-11): touch and
buttons work, the GPU add-on renders through Metal on the Adreno 810 (metal2vulkan and Turnip), the system apps are there,
icons load (rendered on the CPU) and the wallpaper shows on the home and lock screens. Open issues:

- graphic artifacts in GPU-rendered content. The compositor renders 8-bit frames (a QuartzCore text fixup; it chose half float
  because `vmm-present` makes iPadOS think it runs in a virtual machine) and the display scans them out directly (`dpu-scanout=2`),
  so the UI is noticeably smoother since 2026-11-13;
- the GPU fault and freeze after the 2026-11-12 sync (about half of the boots, mostly once the lock screen was touched) is
  fixed (2026-11-13, UniXNU 1aa69d2: the Darwin Turnip backend wiped a live BO's entry); the kernel still does not restart
  the GPU after a hang, so a hang freezes the UI until a reboot;
- iconservicesagent renders icons on the CPU (RenderBox aborted on the GPU once per boot);
- Wi-Fi (WCN6750, an ath11k port) works and is on by default (`wifi=5` in `board.toml` since 2026-11-13; that image is not
  yet booted): Settings lists networks and joins them, web pages load (see `porting.toml`, area `network`); sound is enabled as on iOS 27 but not yet tested on iPadOS.

iPadOS 17.7.11 (21H461) remains the board's default profile and boots to the desktop as before. `porting.toml` records each
area; older test results are in `docs/asteroids-gpu-gen8.md` and `docs/asteroids-touch.md` of rootstockos/iosonandng.

Several vendor drivers are disabled in the UEFI port for bring-up; `Platforms/Nothing/asteroidsPkg/PORTING.md` there
lists them and why.

## Build

These are the steps for iOS 27.0.1 (24A446), the profile in daily use. `board.toml` still defaults to iPadOS 17.7.11, so every
command names the OS.

### Sources

Check the repositories out next to each other. The board's own driver forks and UniXNU's modules are submodules; `./unixnu`
updates them and fetches the SoC profile pinned in `feeds.toml`.

```sh
git clone --recursive -b asteroids https://github.com/rootstockos/UniXNU
git clone --recursive https://github.com/rootstockos/UniXNU-asteroids
git clone --recursive -b asteroids https://github.com/rootstockos/NativeMetal
git clone --recursive -b asteroids https://github.com/rootstockos/uefi-asteroids
```

The last one takes the longest (more than 1 GB, with OpenSSL's own submodules). The kernel step does not need it, the payload does.

### Requirements

- Xcode with the iOS 27 SDK (27.2 and 27.3 are used) and Python 3.11 or newer as `python3` (3.12 is used).
- `dtc`, `ipsw`, `ninja`, `llvm-objcopy`, `glslangValidator` and `glslc`, and bison 3.7 or newer (3.8.2 is used; Xcode's 2.3
  fails `ir3_parser`).
- The Rust toolchain 1.98.0 with its `rust-src` component (`build_ios_bundle.py` builds the standard library for arm64e).
- The phone's live device tree, a copy of `/sys/firmware/fdt`. It carries the `splash_region` the bootloader needs to keep the
  panel on.
- Root policies for the OS and SystemOS windows of the userdata image on the phone. The kernel step needs
  `manifest.header.bin` and `trusted-key.bin` in `scripts/policies/ios-27.0.1-24A446/{OS,SystemOS}/`. They belong to one
  installation and its owner key, so they are not in this repository. `scripts/sign-root-policies.py` makes them from the
  userdata image and `scripts/verify-root-policies.py` writes the matching `verification.json`. Never commit the owner key.

- The board's firmware files and the Linux sources the GPU header is made from, fetched once and checked by their SHA-256, in
  UniXNU-asteroids: `python3 scripts/extract-files.py`, then `python3 scripts/prepare-asteroids-gmu.py --fetch`.

### Setup

From the UniXNU checkout, in one shell (bash or zsh). For the 12 GB / 256 GB phone add `--variant 12gb-256gb` to `A` here (see
below), and `OUT` begins with `$PWD/out/asteroids-12gb-256gb/`:

```sh
OUT=$PWD/out/asteroids/ios-27.0.1-24A446/asteroids_ios27
NM=$PWD/out/native-metal
A=(--os ios-27.0.1-24A446 -D ../UniXNU-asteroids --uefi ../uefi-asteroids --edk2 ../uefi-asteroids/Mu_Basecore)
export UNIXNU_GPU_BACKEND=m2v
./unixnu defconfig asteroids_ios27_defconfig "${A[@]}"   # once per checkout and variant; without it every build stops
```

`m2v` is deliberate: it makes the runtime step build Mesa and the plug-in bundle. The driver inside the bundle is then replaced
by NativeMetal's through `NATIVE_METAL_EXECUTABLE` (below). UniXNU's own `native` backend is not used on this board.

### First build only: the Data seed and Mesa

```sh
./unixnu build kernel runtime --init-data "${A[@]}"
mkdir -p ../seed && cp "$OUT/runtime/data.dbr" ../seed/data-ios27.dbr
```

This needs `NATIVE_METAL_EXECUTABLE` unset. It creates the Data seed for a first installation and the Mesa build the next step
links against. Keep the seed: every later build for the same installation must use the same file. A seed made before UniXNU
1f3f2a8 also needs `scripts/seed-data-prefs.py` (see State).

### Every build

```sh
A+=(--data-ramdisk ../seed/data-ios27.dbr)

# 1. The kernel. Its first pass ("bootstrap") only collects compile records: "linker command failed" there is no error
#    of the build, which goes on and ends with the kernel's path and SHA-256.
./unixnu build kernel "${A[@]}"

# 2. The Mesa libraries, then the NativeMetal driver for the Adreno 810
ninja -C "$OUT/tree/build/mesa-tu-ios27" \
  src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/isa/libir3encode.a src/freedreno/isa/libir3decode.a \
  src/freedreno/common/libfreedreno_common.a src/compiler/nir/libnir.a src/compiler/isaspec/libisaspec.a \
  src/compiler/libcompiler.a src/util/libmesa_util.a src/c11/impl/libmesa_util_c11.a \
  src/util/libmesa_util_simd.a src/util/blake3/libblake3.a
PAC=$PWD/scripts/rust-pac-rewrite.py   # the tool runs in the NativeMetal checkout, where cargo finds its .cargo/config.toml
(cd ../NativeMetal && python3 tools/build_ios_bundle.py --mesa-src "$OUT/tree/.cache/mesa-work" \
  --mesa-build "$OUT/tree/build/mesa-tu-ios27" --pac-rewrite "$PAC" --out "$NM")
export NATIVE_METAL_EXECUTABLE=$NM/NativeAdrenoMetal.bundle/NativeAdrenoMetal

# 3. The runtime packages the driver, so it comes after step 2
./unixnu build runtime "${A[@]}"

# 4. The payload and the boot image
./unixnu build payload "${A[@]}"
./unixnu bootimg "${A[@]}" --dtb /path/to/live.dtb -o boot-ios27.img
```

A change to the kernel, its drivers or `package/` needs steps 1 and 4; a change to NativeMetal needs steps 2 to 4. Add
`--kernel-arg NAME=VALUE` to the payload command for extra boot arguments.

A first boot, or one after the Data seed or the data protection settings change, needs a payload built with
`--kernel-arg data-reset=1`. **This erases everything in the phone's Data volume**, so build the next image without it.

### The 12 GB / 256 GB phone

The board as written is the 8 GB / 128 GB phone. For the other one add `--variant 12gb-256gb` to `A`, so that
every command has it; it also gives the loader that phone's memory map. It needs its own Data seed (200 GiB); the outputs are
under `out/asteroids-12gb-256gb/`.

### The state tested on the phone

The `dev` branches hold what runs on a 12 GB / 256 GB phone (iOS 27.0.1, 2026-12-25), with the GPU driver of NativeMetal `77223a2`: check
all four repositories under "Sources" out with `-b dev`. They belong together: the driver asks the kernel of this branch whether it may
leave out cleaning the cache. The images on that phone were lab images (below). Most of the state is in `board.toml` and needs nothing.
These are given to the payload command:

```sh
./unixnu build payload "${A[@]}" --kernel-arg ui-points=390 --kernel-arg picture-time=2000 --kernel-arg msgbuf=1048576 \
  --kernel-arg ubwc-scanout=1 --kernel-arg panic-restart=1 --kernel-arg mark-bootloader=1
```

| Boot argument | Without it | What it does |
|---|---|---|
| `ui-points=390` | 360 points | iOS draws 1170 x 2592 pixels at scale 3 and the display fits them to the panel: smaller text, more on the screen, about a tenth fewer frames per second when apps open and close |
| `picture-time=2000` | off | iOS starts each frame 2 ms after a picture change |
| `msgbuf=1048576` | 128 KiB | a longer kernel log |
| `gpu-private-pages=0` | closed | leaves the kernel's own GPU buffers (rings, fences, saved contexts) open to GPU programs, for a comparison |
| `ubwc-scanout=1` | off | the display reads compressed pictures itself; in daily use since 2026-12-24 |
| `panic-restart=1`, `mark-bootloader=1` | off | after a panic the hypervisor restarts the phone into the bootloader, 70 to 75 s later (seen twice); a hang should end the same way |
| `panic-restart=2`, `mark-bootloader=1` | off | the same, and after a panic the kernel asks for the restart itself once the log is on flash; the watchdog stays armed behind it. Not yet run on a phone. A kernel without this takes 2 for off |

Set in `board.toml`, with the measurements beside them:

| Setting | Value | Other values |
|---|---|---|
| `gpu-dcvs-min`, `-max`, `-idle` | 6, 7, 3 (763, 895, 510 MHz) | `gpu-dcvs-max=9` allows 1050 MHz |
| `gpu-dcvs-boost-level`, `-boost-ms`, `-target` | 6, 250, 75 | the level a touch holds, for how long, and how busy the GPU should be in percent |
| `gpu-rest` | 0 | 1: the GPU clock stays at the `-idle` level between the small jobs of a still screen, such as the second hand of the Clock icon |
| `gpu-start-ms` | 0 | 10000 is the package default |
| `gpu-pool-mib` | 256 | memory that only the GPU gets |
| `memlimit-small` | (not set) factor 2 | `memlimit-small=1`: iOS's own limits for its small services |

Variables of `com.apple.backboardd`, also in `board.toml`, read by NativeMetal's driver. The names ending in `_DEFAULT` are defaults;
the same name without the ending in the environment decides over them:

| Variable | Value | Other values |
|---|---|---|
| `NATIVE_METAL_PREFER_SYSMEM_1X` | 1 | |
| `NATIVE_METAL_SCANOUT_TWIN_DEFAULT` | 1 | 0: the screen buffers are drawn uncompressed |
| `NATIVE_METAL_DROP_HIDDEN_DEFAULT` | 3 | 1: only covered fills are left out; 0: everything is drawn |
| `NATIVE_METAL_DROP_REPEATS` | (not set) 1 | in every process, apps too: 0: stencil draws that repeat the one before them are drawn as well; 2: the same, and counted in the log |
| `NATIVE_METAL_LOOSE_SHAPES` | (not set) 64 | shapes of the UI with at least so many vertices are drawn without the GPU's ordering of overlapping triangles; 0: none |
| `NATIVE_METAL_DROP_EXACT` | (not set) | 1: an older rule for what may be left out, whose saving fades with use |

### Lab images

A lab image is one with a root shell for its developer. It is made only when these variables name something at build time, never in CI,
and must not be given to anyone else: whoever holds the private key is root on the phone.

| Variable | For the step | What it adds |
|---|---|---|
| `UNIXNU_LIVE_ACCESS=KEY.pub` | kernel, runtime, payload | an SSH server for this one ssh-ed25519 key, no passwords (`package/live`), and the UI tests (`package/BenchProbe.c`) |
| `UNIXNU_EXTRA_PATCHES=FILE.patch` | kernel | the patch `scripts/make-lab-driver-patch.py` makes: drivers signed with one key can be tried without a new image |
| `UNIXNU_LIVE_DRIVERS="NAME=FILE ..."` | payload | more GPU drivers to switch to |
| `UNIXNU_LIVE_GPUBENCH=nm_gpubench.mm` | payload | NativeMetal's GPU benchmark |
| `UNIXNU_LIVE_LAB_APP=1` | payload | our own test app and its installer |

Without them none of this is in the kernel or the payload. `scripts/check-no-lab-driver.py FILE...` checks a finished one for the driver
switch. The kernel and the payload of a lab image belong together: the payload step refuses a kernel without `live_kernel_marks`.

### Boot

```sh
fastboot boot boot-ios27.img
```

This does not flash anything. Do not flash the image to `boot`: the recovery uses the kernel in that partition and stops
working.

### Other OS profiles

- iPadOS 27.0.1: `--os ipados-27.0.1-24A446`, with its own Data seed and root policies. The outputs are under
  `out/asteroids/ipados-27.0.1-24A446/asteroids_ios27/`.
- iPadOS 17.7.11, the default profile, has no NativeMetal step:

  ```sh
  ./unixnu build kernel -D ../UniXNU-asteroids
  ./unixnu build payload -D ../UniXNU-asteroids --uefi ../uefi-asteroids --edk2 ../uefi-asteroids/Mu_Basecore
  ./unixnu bootimg -D ../UniXNU-asteroids --uefi ../uefi-asteroids --dtb /path/to/live.dtb
  ```

  The outputs are under `out/asteroids/ipados-17.7.11-21H461/asteroids/`.

The payload step compiles `dts/asteroids.dts` with `dtc` and writes the ADT with UniXNU's shared generator.

## Third-party sources in `package/`

The boot progress kit (`BootProgress*.{c,h}`, `BootFaultProbe.c`, `BootDiagExport.c`, `BootUiTrace*`, `BootProcessProbe.c`)
is UniXNU-sheng's (commit 0e1f6e5; MIT, `BootProcessProbe.c` BSD-2-Clause-Patent), unchanged. `Font.h` is the AOSP
framebuffer font from Mu-Silicium's FrameBufferSerialPortLib (its licence is in the file). `BootWatchdogPolicy.c` is
Allenwdk/UniXNU-uke's (MIT) with asteroids additions.
