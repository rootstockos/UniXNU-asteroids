# Cameras

State of 2026-12-30. **iOS's Camera app shows live pictures from all four cameras** (see "The Camera app"): ultrawide, main, tele and front, at 20 to 30 frames a second. It records video at 1080p, without sound (see "Video").

On iOS 27 the cameras are on: `board.toml` sets `camera=6 disable-jobs=com.apple.none`. To turn them off, add
`camera=0 disable-jobs=com.apple.cameracaptured`. Without `camera=N`, as on iPadOS, nothing touches the hardware. Levels 1 to 5 are for the bring-up; they run once, `camera-delay` seconds (60) after the GPU, and switches everything off again:

| Boot argument | |
| --- | --- |
| `camera=1` | looks at the camera's clocks and pins; changes nothing |
| `camera=2` | also wakes the two regulator chips of the cameras (WL28681), gives the second one its address and reads their IDs; all outputs stay off |
| `camera=3` | also powers the four cameras, one after the other, and reads their chip IDs |
| `camera=4` | also takes the ultrawide camera's own test picture, eight colour bars, and compares it |
| `camera=5` | also takes a real picture, with a simple exposure control |
| `camera=6` | the camera for iOS: nothing runs until an app asks (see "The Camera app") |

**With `camera=5` a small picture (40x30) of what the camera sees goes to the log.** Look at a log before passing it on. To make an image:
`python3 scripts/camera-picture.py LOG OUT.png`. With `camera=4` the rows show the colour bars.

Go up one number at a time and look at the `[camera]` rows first:

- `st` is the step reached (13: done), `err` the error of the step that failed, `at` the register or address it is about. The steps are
  `enum camera_step` in `package/CameraHw.h`. When the phone hangs, the last `[camera]` line of the kernel log names the step.
- `chips` should say `0d03 on 80 1` twice from level 2 on; `wide` should be `0355`, `tele` `38e5`, `main` `08e9` and `front` `4841` from level 3 on; `bars` should be
  `WYCGMRBK` from level 4 on.
- `rx`, `path`, `writer`, `viol`, `over`, `fault`, `ecc` and `crc` are what the receiver, the writer and the SMMU noted.

## The parts

| | |
| --- | --- |
| Ultrawide (0) | Sony IMX355, PHY 3, CCI 1 bus 1; 1600x1200 |
| Tele (1) | Samsung S5KJN5, PHY 2 (three-wire lanes, C-PHY), CCI 1 bus 0; 4096x3072 |
| Main (2) | Samsung S5KGN9, PHY 0 (C-PHY), CCI 0 bus 0; 4080x3072 |
| Front (3) | Samsung S5KKD1, PHY 1, CCI 0 bus 1; 3280x2464, mounted upside down compared with the iPhone's |

- `package/CameraHw.c`: the steps, with a table of the four cameras. One runs at a time, RAW10, 30 frames a second: sensor, its PHY, CSID 0, TFE 0's raw path, memory. The
  picture processor (OPE, ICP firmware) is only used for the preview; see "The image processor".
- `package/CameraProbe.cpp`: the kernel's side. The writer has its own SMMU domain with nothing but its buffers in it, so a write past a picture's end
  is stopped. It takes one frame for each address it is given.
- `package/QcomCamCci.c`: the cameras' I2C, from UniXNU's QcomCamera.
- The regulator chips' bus is driven by hand over two pins, since its engine is shared with other processors.

- The main and the tele camera each have a motor for the lens (AW86016, 0x0c on the sensor's bus; 3.1 V and 2.8 V from output 5 of their regulator
  chip). 512 of 0 to 1023 is where the lens is without current.

Voltages, pins and order come from the phone's stock devicetree; a voltage is read back before it is switched on. Never written: the
calibration memories (EEPROM) and the stabiliser. For the lights see "Flash and torch".

The ultrawide camera's settings are in `package/CameraHw.c`. Those of the other three sensors are the phone maker's and not in this repository.
They are listed in `proprietary-files.txt` and come with the board's other firmware files, from the same public mirror:

    python3 scripts/extract-files.py

The build makes `firmware/camera/sensors.bin` of them for the add-on, and the kernel reads it when one of these cameras is first used. Without the files
only the ultrawide camera works.

The four tuning files in that list say how the sensors see white (see "The colours at the switch"). Without them the cameras learn at the first
switches how their colours differ.

The three large sensors need 45 MB of memory in one piece, taken at the start with `camera=6`. When there is none, only the ultrawide camera works.

## What the phone showed

- The ultrawide camera is at I2C address 0x1a, the tele camera at 0x2d.
- The link works without errors: 1203 packets a frame, no ECC or CRC errors. Bit 22 of `rx` (4000ff) is for the camera's own data lines, which
  nobody takes; it is harmless.
- The writer stops after one frame until it gets the next address and a register update.
- In the SMMU's fault register bit 10 (0x400) only names the format of the tables; it is not a fault.
- The secure world lets us use the camera's registers and streams 0x880 and 0x8a0. The colour bars come in the right order.

## The Camera app

iOS shows the app only on a phone that says it has a camera. `board.toml` describes it (`/product/camera`), and the kernel then adds
`/arm-io/isp` with a rear and a front camera (`describe()` in `package/CameraProbe.cpp`). This is on by default and touches no hardware.

Without `camera=6` the app opens black. With it, and with `disable-jobs=com.apple.none` (iOS's camera service, cameracaptured, is off
otherwise: `package/BootWatchdogPolicy.c`), both the default for iOS 27, these parts work together:

1. The kernel has a service named `AppleCamera` (`package/CameraService.cpp`), for the program `/usr/libexec/cameracaptured` only. A thread in `package/CameraProbe.cpp`
   keeps the camera that is wanted running, with three buffers: one is written, one is the latest, one is being read.
2. Because of that name cameracaptured loads the capture plug-in `/System/Library/MediaCapture/ISP.mediacapture`: `hal/CameraPlugIn.m`. It takes
   the raw frames, makes pictures of them on the CPU (`hal/CameraPicture.h`: colours, white balance, exposure) and hands them to iOS.
3. `hal/CameraHooks.m` changes some methods inside cameracaptured that expect Apple's image processor, scaler, encoder or neural engine.
4. The Camera app and cameracaptured read a copy of iOS's camera settings with those features switched off.

Two more things had to be right before iOS took the cameras (2026-12-25): `unique-model` in the device tree's `/product`, which names the settings'
directory (`D48`), and `kern.hv_vmm_present`, which must be 0 for cameracaptured (`patches/xnu-12377/zzzzzzzzzs`): on a virtual machine CMCapture
drops the rear cameras. The model name had two side effects, each undone by a text fixup (`board.toml`). It told the audio server to
prepare sound for use as a webcam; it has no profile for that here and gave up, so iOS had no sound. And it made MediaToolbox take the model's own list
of formats, which has AV1; the video processor cannot decode that, so YouTube in Safari showed no picture.

On the phone the plug-in alone got 30 frames a second from the ultrawide camera for ten seconds, without errors, and needs 10 ms for a preview picture of
1440x1080.

With the Camera app open (2026-12-25) both rear cameras showed the right picture, with much grain, and the front camera grey. The app asks for a preview of
4032x3024, which took 77 ms a frame, so 13 frames a second. Making the colours once for each value of the sensor before enlarging brought that to
15 to 40 ms, about 25 frames a second.

iOS then cuts the preview out of that picture, makes it smaller and turns it, on Apple's scaler. Without one VideoToolbox did it, for the front camera in
146 ms a picture (why so much longer than the 11 for the rear ones is not known), so its preview had 7 frames a second and was half a second late.
`hal/CameraTurn.h` does all of it in one pass on the CPU: 4 ms for the front camera, 7 for the rear ones. The front camera's preview has
28 to 30 frames a second since then, 30 ms old (2026-12-29). What it is not made for (other formats, making larger, other colours) still goes
to VideoToolbox; `turn:` in the `[camera-log]` rows then says why. `package/tests/camera_turn.m` compares it with the Mac's VideoToolbox.

The plug-in averages the frames against the grain. The first way to do that left a trail in a dark room when the phone moved: with the gain at 16
it took movement for grain. Now it measures how far the whole picture moved, averages each block with where it was, and learns how strong the grain
is from the frames (`picture_moved()`, `picture_calm()`, `picture_grain_seen()`). In the test's dark scene the old way kept up to 45% of the
place before, the new one less than 8%. On the phone the trail was gone (2026-12-25).

Which camera iOS sees where is in `CAMERAS` of `scripts/build-camera-plugin.py`: 0.5x is the ultrawide camera, 1x the main one, and the front camera the
front one. **The iPhone17,4 has no tele camera**, so ours sits behind 1x: from a zoom of 1.95 on the plug-in switches to it, and labels its frames as
already zoomed twice. The picture stands still while one camera takes over from another. When a camera fails twice or gives no picture for seven
seconds, the next one takes its place: the middle half of the ultrawide picture for 1x, grey for the front.

All four ran on the phone on 2026-12-25. Main and front only answered after two changes: the strong pull-up of the bus pins, which the phone's
device tree asks for, and 400 kHz instead of 1 MHz (the two were not tried one by one). The three-wire links work with the first set of values.

The frames of the large sensors are made half as wide and high first, which also takes out grain (`picture_halve()`).

A video is silent: there is no driver for the microphones, and iOS stops the camera when it cannot start one (`unable to make session active`,
561145203, seen as a video mode that stays at its first picture). `hal/CameraHooks.m` takes the sound out of the session.

### From one camera to another

Only one camera sends pictures. A switch from 1x to 2x used to take 0.82 to 0.85 s on the phone (cap10, 2026-12-25), in which the picture stood
still: 0.2 s to switch the main camera off, and then the tele camera's power and its 1559 writes of settings, 0.4 s at 400 kHz. After that the first
pictures were dark, since every start had the same short exposure. Now:

- While a rear camera runs, the kernel switches the other two on and writes their settings, a piece after each picture (`camera_idle()`). They are ready
  about two seconds after the app opens, and send nothing until they are wanted (`ready` in the second `[camera]` row, 4 each for ultrawide, tele, main, front). A
  switch before that finishes the rest first.
- A switch stops the one and starts the other. The lens that is no longer used goes to its rest afterwards.
- The plug-in starts it at a zoom of 1.95, because the app comes to 2 slowly, and names the exposure the last rear camera had.
- When the pictures stop, the cameras stay ready for three seconds: iOS stops 1x before it starts 0.5x.
- A camera that was ready and then sends nothing is started once more from the beginning, and from then on none is kept ready.

On the phone (cap11, 2026-12-25) nine switches between 1x and 2x took 0.14 to 0.16 s, from the start to the first picture; a switch right after the app
opened, before the tele camera was ready, took 0.64 s. `camera N: first frame after` in the log tells. 0.5x took 0.09 s and the front camera
0.07 to 0.26 s (2026-12-26). **Not seen on the phone yet**: a ready camera that sends nothing.

**The jump at the switch.** The tele camera enlarges by not quite 2 (1.95 to 1.99 with far things on the phone, less with near ones), looks in a slightly different
direction, and sits beside the main one, so near things are at another place than far ones. The plug-in (`hal/CameraAlign.h`) evens that out:

- At a switch from 1x to 2x it compares the last picture of the main camera with one of the first of the tele camera: size, turn and place. The
  middle of what the tele camera sees, or the part of a tap, counts eight times. When the phone moves, or there is nothing to recognise, it leaves it.
- From these it learns a place and how that changes with the main lens's position, which stands for the distance, but only where a search for the focus has
  ended. During one the place of the last switch counts, for some ten seconds; it also counts beside what is learned. It does not go far beyond the
  lens positions it has seen.
- It keeps fourteen numbers in cameracaptured's preferences (`AsteroidsCameraAlign`). They are still there after a restart of the phone (2026-12-26).
- From 1x to 2x the main camera's picture goes over into the part the tele camera will show, evenly with the width of what is seen: one point of the picture
  stays where it is on the screen. Before, it did so between 1.3x and 1.85x only. For a tap on 2x iOS goes there in some ten steps, one of them from 1.25x
  to 1.67x, and with something near that was seen as a jump to the side (2026-12-26). On the phone (cap17, 2026-12-26) nine
  switches: 3.0% off at the first, 2.4% at the first after cameracaptured had crashed and started again, 0.1 to 0.6% at the other seven.
  Three later runs of that day had 15 more: 3.0% and 1.5% at the first ones after a change, 1.1% and 0.8% at two others, 0.04 to 0.6% at the rest; one found nothing.
  By eye the zoom from 1x to 2x is smooth now (2026-12-26).
- The tele camera's picture has nothing to spare at its edges and stays as it is, and so does 1x. A comparison that ends after the app is back on the main
  camera's picture changes that over some ten pictures.

What stays: the first switch, things at another distance than what is sharp, the turn, and the way back when the app is at 1x before the main camera's
first picture comes. In the test on the Mac the picture jumps by 6.5% of its width at the first switch and by nearly nothing after it.

On the phone (2026-12-26, 14 switches) the pictures were 2% of the 1x picture's width apart with something some metres away, and 4 to 4.5% with something
half a metre away. The first version told the far ones to 0.4%, but was wrong with the near ones: three of their five lens positions were steps of a search
that was not done yet. With the second version what was shown was right to 0.5% of what was measured then, and near things still jumped: the
part that counted was nearly all the tele camera sees, so what was measured was the background. On the Mac a thing smaller than 45% of the picture's height
was missed by all of its shift, and is now met to 0.05%. On the phone (2026-12-26) this version showed near things to 0.5% of what it measured then, after
the first switch and also after cameracaptured was started again. In the run after that it was wrong after a change of the distance: with the lens at nearly
the same place (390 and 376) the pictures were 6.6% and 1.3% apart. What was shown was off by 2.9% at one switch to the near thing, and by about 5% at
three on the way back, because a switch that was left out of the learning was not remembered as the last one either. Now every comparison that found something
is, and how wrong the lens was before decides how much it counts. With the switches of that run the test on the Mac is off by up to 5.7% at the first switch
after another distance, which nothing can foretell, and by at most 0.7% after it. On the phone (2026-12-26) the next run had 18 switches at two
distances, 3.8% and 5.6% apart: after the first one, what was shown was right to 0.51% of what was measured then, but for the 2.9% where the distance changed.
The lines
`1x beside 2x` in the log have what was measured, what was shown and whether the lens was sure.

**The colours at the switch.** Each sensor sees red and blue in its own way, so each needs its own two gains for white. Every camera used to find them alone,
from the average of its own picture: slowly, from the same start after every start of cameracaptured, and with another result when it saw another part
of the scene. In a run on the phone (2026-12-26) a photo just after the first switch to 2x had red x1.78 and blue x1.79, and later the same camera
settled at x1.11 and x2.88. Now (`hal/CameraTint.h`):

- A rear camera takes over the gains of the one before, changed by what the phone's maker measured: how the four sensors see white in ten kinds of light
  (`scripts/camera_tuning.py` reads it from the tuning files, and it goes into `streams.plist`). In the warm light of three
  earlier runs that was within 4% of what the two cameras had settled at.
- What is left over is this phone's own, and is learned at the switches between 1x and either of the others: the brightness of two small pictures says where one
  lies in the other, and the middle of the differences in colour counts. A place without detail, the dark, or a phone that moves says nothing. It is kept
  in cameracaptured's preferences (`AsteroidsCameraTint`).
- What is taken over stays, whatever the new picture averages to. The average then only says how the light changes, and counts fully again over
  time: half of the difference is gone after some 15 seconds.
- A camera's first picture is balanced at once, and not over a second, if the last look at the colours is more than ten seconds old.

In the test on the Mac, with a scene whose middle is redder than the rest, the colours jump by less than 1 of 255 at every switch; without the
hand-over it is 21 at the first and 6 to 7 at the others. On the phone (2026-12-26) the first switch to 2x was off by 2% in red and blue, the first to
0.5x by 6% and 14%, and the ones after them mostly by less than 2%. The brightness is taken over in the same way: it was not at first, and the 2x picture was
clearly darker; since then it looked right. The lines `colours of camera N after M` in the log have what was measured and what was shown.

The tuning files (5 to 7 MB each) also have a colour matrix for each kind of light and brightness, the brightness and colour of the corners (17x13
points for each of the four colours), and tone curves. They can be read the same way and are **not used yet**: all four cameras share one general matrix,
nothing evens out the corners.

Once a stream has stopped, iOS puts away what its pictures go to. The plug-in handed over a picture that was still being drawn then; in a test on the Mac 9
of 66 came after the stop. That is probably why cameracaptured crashed once in cap17 (a message to an object that was gone, right after the ultrawide
stream had stopped). Now a picture is handed over only in the run it was drawn for, and the stop waits for one that is just being taken, for a second at most.
On the phone (2026-12-26) the ultrawide stream was then left four times without a crash.

### Focus

Only the main and the tele camera have a lens that moves. On the phone (2026-12-25) both lenses moved, and the search ended at the top of a clear curve:
a room at 394 to 399 with the main camera and at 513 to 521 with the tele camera, something else at 751 with the main one. A tap did not
search at first (see below); since the correction tap to focus works on the phone with both cameras.

- The kernel moves it at most 128 steps a picture, puts it at 512 at the start and back there before its power goes off. When the motor does not answer,
  the camera goes on without it (`lens ffff (error)` in the third `[camera]` row). `AppleCameraNext` tells where the lens was for a picture, and
  whether it moved then.
- The plug-in searches by contrast (`hal/CameraFocus.h`): wide steps around the last place, or along the whole way when it has none, then narrow ones
  around the best. The sensors' phase pixels and the maker's calibration (in the EEPROM) are not used. A search takes one to two seconds; the
  exposure stands still meanwhile, so a search waits until it is right, but not longer than 30 frames. The first one on the phone did not wait, and
  searched a dark picture for three seconds.
- The contrast is what the two greens of every four pixels agree on; the grain is in each alone and does not count. In little light a place gets up to three
  frames, and what is no clearer than the grain may make it is not taken for a result. Before (2026-12-30) the grain in a dark room hid the
  contrast of a lit telephone, and the lens stayed where a room is sharp. On the phone the search
  as it is now found its place five times out of five in normal light. In a dark room it still gave up the one time it was asked.
- It searches when a camera starts, when the picture has become another one and is still, and when iOS asks (`FocusNow`, a tap) in the part iOS names
  (`AFWindowParams`). `LockAFNow`, `ContinuousAutoFocusNow` and `ManualFocusNow` work too.
- For a tap CMCapture sends `LockAFNow`, the window and then `FocusNow`, the last only when the camera also has the property `AutoFocusNow`. Without it
  a tap locks the focus and is reported as done.
- A search that is left in the middle, by a switch to another camera, goes on from what it saw; back within ten seconds, a camera whose lens was right does
  not search at all. Searches that nobody asked for wait longer each time before something that does not stay the same (up to three seconds), and the light
  is counted without the exposure, whose change after a search was a reason for the next one. On the phone (2026-12-26) the tele camera searched for 17
  seconds nearly without a pause, started anew at every switch, and no photo could be taken. With the correction the log of a later run has no such chain.
- iOS seems to take no photo while `AFStatus` is 2. A search it did not ask for says so for 30 frames at most.
- CMCapture's own search is not used. It takes a search as ended when a frame's metadata has `FocusPeakSumArray`, an `AFStatus` other than 2, `AFStable`
  and the request's number as `FocusNowCommandID`. iOS counts lens positions from 0 (far) to 255 (near); that the motor's higher numbers are the
  near ones is an assumption.

Built with `CAMERA_DEBUG=1`, the log has a line for each search, with the contrast at every place it looked at.

Zoom is iOS's work: it takes the zoom a frame already has from the frame's `ZoomFactor` label, which the plug-in sets only for the tele camera, and
crops the rest itself.
A plug-in that cropped without the label would zoom twice.

`scripts/build-camera-plugin.py` makes 2 to 4 for the add-on's `firmware/camera/`, and `patches/xnu-12377/zzzzzzzzzr` shows them at the
system's paths. The settings are Apple's and not in this repository. Copy them once out of the mounted system image of 24A446:

    python3 scripts/build-camera-plugin.py --take /path/to/the/mounted/system

Without that copy the image is built without the plug-in, `camera=6` does nothing for iOS, and the app opens black.

What the plug-in says is in the kernel log (`[camera-log]`), and the `[camera] service` rows count frames and errors. Built with
`CAMERA_DEBUG=1`, the plug-in also writes cameracaptured's own errors there, and from 90 seconds after its start on it runs every camera for eight seconds.
`package/tests/camera_plugin.sh` tests it on the Mac, with the iPhone's list of picture formats.

The plug-in's interface and what iOS expects of it are from [Mrioosts/UniXNU-fuxi](https://github.com/Mrioosts/UniXNU-fuxi)
(`camera/FuxiIspCapture.m`, BSD-2-Clause-Patent).

### Photos

CMCapture's `BWPhotoEncoderNode` writes the file. Its HEIC pictures are coded by the VPU now (see the end of this list), and before by iOS's software encoder (VCPHEVC).
What follows was measured with the software encoder. On the phone (2026-12-26) photos were very slow: the pictures of
three came 16 and 18 seconds apart, and another one was followed by none until cameracaptured was started again. The preview, 12 megapixels drawn 25 times a
second, took three of the eight cores at the highest priority. Since then from a photo's picture until its file is closed the preview gets every third
frame, for eight seconds at most. In the next run the steps were timed, and no photo got stuck:

- 11 photos took 2.6 to 3.3 seconds from the picture to the closed file, nearly all of it in the encoder; the next photo waited for the one before.
- After a visit to the settings 11 more took 0.2 to 0.4 seconds. The files were also larger (410 to 840 KB instead of 90 to 210), so these were JPEG.
- How much the slower preview helps was not measured on its own.
- The rows `[camera-log] photo:` say when iOS brings the picture to the encoder, opens the file, hands the picture over and closes the file, in seconds from
  the picture.
- That was not the end of it: in the next runs the first photo was not saved for ten seconds and more, or never. The encoder's threads were ready to run but got no
  time: the preview kept the four fast cores busy, and without `armcpu-edge=1` no thread ever moves to the slow ones. With it (now in `board.toml`) all
  five photos of a run were saved in 1.4 to 3.1 seconds, also the one right after the app was opened.
- Settings, Camera, Formats, "Most Compatible" makes the app ask for JPEG. On a Mac a picture of this size took 0.03 to 0.06 s as JPEG and 0.3 to 0.5 s with
  VCPHEVC.
- With `video=5`, the default for iOS, the VPU codes the photos instead (see `README.md`; `vt-encode=0` goes back). Without `armcpu-edge=1` seven of seven were saved,
  in 0.5 to 0.6 seconds from the picture to the closed file, but the first three took 2 to 4.4. With it all six of a run took 0.4 to 0.85 seconds, also
  right after the start.

### Flash and torch

On the phone (2026-12-30) the torch took each of Control Center's levels, up to 150 mA, and seven photos in a row, at 1x and 2x, were lit by one flash each;
the first exposure worked out for the bright light was right each time. The chip reported no heat, low battery or fault. **Not seen yet**: the automatic
mode choosing not to fire, and the light during a video. In the dark one search for the focus found nothing in spite of the light.

The two lights beside the rear cameras hang on outputs 0 and 3 of the flash driver in the power chip PM7550 (SPMI SID 1, 0xee00) and always shine
together. The stock device tree allows 500 mA for each for good and 1500 mA for 1.28 s. `package/CameraLight.h` allows 150 mA for good and 600 mA
for 0.64 s, once a second; the chip's own timer ends a flash. It reads the chip's state each time: nothing when the battery is too low or the chip too hot,
half when it is warm. The lights go off when cameracaptured ends, when it has not asked for them for ten seconds, and at the start of the kernel. The first `[camera]` row says what they do.

- `flash = 1` in `board.toml` makes iOS offer the button in the app and the torch in Control Center. iOS sets the torch with the stream's
  property `TorchLevel`, from 0 to 1, also when no camera runs. The plug-in asks the driver again every two seconds, so that it looks at the heat.
- For a photo with the light iOS sends `FlashMode` = `ForceFlashOn` and expects one picture. The plug-in (`hal/CameraFlash.h`) first shines a little, until the
  exposure is right and, if the lens is not where it should be, a search has ended (three seconds at most). From what that light added it works out the exposure
  for the bright one, corrects it up to three times by what the sensor sees, and takes the first frame that is right, with its own white balance.
- `GlobalShutterFlag` = 1 in that frame's metadata makes CMCapture write into the photo that the flash fired.
- In automatic mode iOS fires when `NormalizedSNR` is below 16. The plug-in says 10 when the exposure is above 60% of the longest one, until it is below
  35%, else 25. That is a guess at some 40 lux.
- The temperature sensor beside the lights is not read.

## The image processor

The phone has hardware that turns raw pictures into finished ones (IPE and BPS, which Linux's clock driver calls OPE and BPS). A processor of its
own drives it (ICP), with a signed firmware. `icp=7`, the default for iOS since 2026-12-29, has IPE make the pictures of the Camera app's preview;
`icp=1` to `4` are tests at the start. The firmware, `CAMERA_ICP.mbn`, is the phone maker's and not in this repository; it is in
`proprietary-files.txt` and comes with the other files above. Without it, or with `icp=0`, the CPU makes the pictures.

- `package/IcpWire.c`: the conversation with the firmware. `package/IcpPicture.c`: a session with one of the picture processors, and the test
  picture for BPS. `package/IcpColour.c`: raw to colour with IPE. `package/IcpProbe.cpp`: the kernel's side, clocks, memory and the firmware's start.
- `package/tests/icp.sh` runs all but the last against a pretended firmware, which works through the orders as the hardware does.
- The `[icp]` rows of the boot log say how far it came, what the firmware answered and what it logged itself.
- The layouts are those of the firmware CICP.FW.7.0-00021 and differ from other chips' ones.

### The preview (`icp=7`, with `camera=6`)

The firmware starts beside a camera when that is opened and stops before its clocks go off. After three failures it stays off until the next start of the
phone. The plug-in (`processor_draw()` in `hal/CameraPlugIn.m`) puts the raw picture, already without black, with the gains of the white balance and
averaged against the grain, into memory it shares with the kernel, asks for a picture (`AppleCameraDraw` in `package/CameraService.h`) and copies the
result. When that is not possible just now it draws the picture itself. Photos are always drawn by the CPU.

IPE interpolates the missing colours, pulls the colours apart, puts them through the same curve as the CPU does, turns them into brightness and colour, and
makes the picture up to four times as large, or down to an eighth as large. What there was to find out:

- The hardware works in strips of at most 336 pixels, from the right, and wants a table that says for each what it reads, cuts and gives. The maker's
  software gets that from a library of its own; `icp_colour_strips()` writes it. The strips overlap by four pixels.
- When one strip gives an odd number of lines of a larger picture, the hardware waits for ever before the next.
- The largest value that goes to memory has to be set (255 for 8 bits). Next to a hard edge the enlarging step goes beyond white, and 256 was written as 0:
  bright edges had black lines.
- This phone's IPE has no white balance of its own.

On the phone (2026-12-29) a picture of 4032x3024 takes 9 to 15 ms with both processors at 600 MHz, and 1941 of them in one run came without an error. Before
that the CPU makes the frame half as large (6 to 10 ms) and averages it (8 to 12 ms). One after the other that took longer than a frame lasts, and the rear
cameras' preview had 19 to 23 frames a second. Now the next frame is made ready while the one before is drawn and handed over (`hand_over()` in
`hal/CameraPlugIn.m`): 29 to 30 for the main camera and 29 for the ultrawide one, once iOS's own work after the start was done. In the first minute it was
11 to 29 for the main camera and 16 to 23 for the tele one, which has not been measured later than that.

### The tests

- `icp=1`: power, clocks, the processor's registers, and whether the secure world knows the firmware. `icp=2`: also loads and starts it, then
  a hello and a ping. `icp=3`: also a small picture through BPS. `icp=4`: then one of the main camera's
  size, too. `icp-delay=N`: seconds after the GPU, 60 without it. Only with `camera=0`, since both use the same clocks.

The pictures are made in the code, 320x240 and 4096x3072, raw with 10 bits. In this phone BPS takes raw and gives raw (in other chips it gives finished colours),
so with all its corrections off the picture has to come out as it went in, and every pixel is compared. Without corrections the strips only touch.

On the phone the firmware is ready after 3 ms and answers both. Both pictures came back with every pixel
right (2026-12-29): the small one one to five milliseconds after the order, the large one (12582912 pixels) after 44 ms, with BPS at 300 MHz. The
firmware wants 1 MB for its command lists whatever the size, and it takes an order without any correction data. BPS has not had a camera's picture yet;
its corrections (bad pixels, the lens, grain) are not used. Three things were found on the way:

- The first start stopped the phone. The next one, with the processor's timer clock (0x20038) on, did not; the clock was not
  tried on its own.
- Without the clocks of IPE and BPS the firmware hangs at the first message, and its watchdog ends it ("ICP SS WD Timeout").
- The gate of the camera's bus was open each time without being asked.

## Video

The Camera app records 1920x1080 at 30 pictures a second, and the VPU codes them as HEVC (`video=5`; `vt-encode=1` leaves the VPU the photos alone).
Four things stood in the way:

- iOS films in HDR on this model unless told otherwise, and these cameras give 8 bits. The app found no such format and filmed in the photo's, 4032x3024.
- The step that scales a video asked for Apple's compressed picture memory, got none, and dropped every picture. The movies were empty.
- iOS sets the encoder up differently for a recording than for photos: properties, key pictures, and the last pictures at the end (`drivers/QcomIris/kernel/VtHost.cpp`).
- `hal/CameraHooks.m` told iOS that the missing scaler could make a picture 1/16 times smaller instead of 16 times. So iOS went through a picture of
  120x66 pixels, and the video had 1920x1080 pixels but no detail.

The first two are text fixups in `board.toml`. On the phone (2026-12-30) the last of a run's recordings had 53 pictures at an even 30 a second and
readable text, although it was filmed in the dark and the lens had not found its place. Not measured yet: how sharp a video in daylight is. The VPU took
about 21 pictures a second in 4K, so 4K is too slow. `package/VtRecord.m` codes drawn pictures as a recording does and says how much of their fine
detail is left.

## Missing

The microphones (so videos are silent), the sensors' full resolution, and the image processor's own means against grain and the lens's shadows.
