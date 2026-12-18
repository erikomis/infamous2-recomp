# Android (EXPERIMENTAL): inFAMOUS 2, NPUA80638

Started 2026-12-17, following the inFAMOUS 1 port's Android work (same
toolkit base, NoahBPeterson's fork at 770660a), which itself comes from the
Resistance 1, Resistance 2 and PES 2013 ports. Nothing here is in a release.

## The device

Lenovo TB390FU on USB: Snapdragon SM8735 (8s Gen 4, Adreno 825), Android
16, 12 GB, 8 cores. The same tablet the Resistance and inFAMOUS 1 ports use.

## How it is built

The APK is made on the Mac from the lifted C the Mac build already produced
(`recompiled/`, `spu/`, `lle/`, `lle_spu/`). The lift is the same on every
platform; only the compile is new.

Needs: the Android SDK (`build-tools`, `platforms;android-35`,
`platform-tools`), NDK r29 or newer, a JDK 17, and these sources in
`~/Library/Application Support/infamous2-recomp/deps/android/src`
(`INFAMOUS2_ANDROID_SRC=` moves it; on Erik's Mac it is a link to the
inFAMOUS 1 port's copy):

| Source | Version |
| --- | --- |
| SDL2 | 2.32.10 |
| glslang | 15.4.0, with SPIRV-Tools `33e0256` in `External/spirv-tools` and SPIRV-Headers `2a611a9` in `External/spirv-tools/external/spirv-headers` |

Then, from `infamous2-lle/`:

```sh
android/build.sh                 # build/android/port/libmain.so (+ libSDL2.so)
android/package_apk.sh --install # build/android/infamous2.apk, debug-signed, installed
android/push_data.sh             # the game, dev_flash, a COPY of the saves, RPCS3's patch.yml
```

`push_data.sh` needs the APK installed first (it copies through `run-as`).
`INFAMOUS2_APK_PLACEHOLDER=1 android/package_apk.sh --install` installs a
Java-only APK with the same package and key, so the copy can run while the
native build does. It reads `../infamous2/vfs` (only `dev_hdd0/game/NPUA80638`,
about 14 GB), never changes anything on the Mac, and keeps saves already on
the device unless `INFAMOUS2_SAVES_FORCE=1`.

The APK carries no game data and no keys, and is signed only with the
standard Android debug key.

Full builds and device runs go through the shared machine lock
(`mkdir /Users/Shared/r1sweep/slot.lock`, `rmdir` when done).

## On the device

Package `io.github.erikomis.infamous2recomp`, one activity
(`InfamousActivity`, SDL's `SDLActivity`) loading `libc++_shared`,
`libSDL2` and `libmain`. `infamous2_android.cpp` does what `run.sh` does on
the Mac, inside the app's internal storage (`/data/data/<package>/files`):

| Path | What |
| --- | --- |
| `vfs/dev_hdd0/game/NPUA80638` | the game folder (decrypted `USRDIR/EBOOT.elf`), `vfs/PS3_GAME` links to it |
| `dev_flash/` | the firmware files the game reads |
| `gamedata/dev_hdd0/home/00000001/savedata` | saves |
| `cache/spirv`, `cache/pipeguard`, `cache/vk_pipelines.bin` | shader caches |
| `log/game-last.log` | the run's log (also logcat, tag `inFAMOUS2`) |
| `env.txt` | optional `VAR=value` lines, they win over the defaults |

Read the log with
`adb shell run-as io.github.erikomis.infamous2recomp cat files/log/game-last.log`
or `adb logcat -s inFAMOUS2`.

Input: a controller (DualSense over Bluetooth or USB, or any pad SDL knows)
or the on-screen controls (TouchPad.java + infamous2_touch.cpp, taken from
the Resistance 2 port): an SDL virtual controller on the first free pad
port, hidden while a physical controller is connected. Left thumb: the move
ring, L1 Mirar (a tap toggles aiming), L2, the D-pad; right thumb: drag
anywhere free to turn the camera, R1 Disparar, X Pular, Square Golpe and the
rest by their PS3 glyph. Tap the eye (top centre) to hide/show them;
long-press it to edit the layout (position, size, opacity, camera speed,
toggle or hold for L1/L2).

## What differs from the Mac build

- Renderer: the toolkit's Vulkan backend (from the inFAMOUS 1 port) instead
  of Metal, over the same register-file draw engine.
- The light and SSAO jobs run on the GPU, as on the Mac. The Vulkan backend
  has its own `light_pass` and `ssao_pass` (the Metal shaders translated to
  HLSL and compiled on the device by glslang, like the guest programs), so
  `infamous2_android.cpp` sets run.sh's `PS3RECOMP_ENG_GPU_LIGHT` and
  `PS3RECOMP_ENG_GPU_SSAO`. On the SPU threads those two jobs would be most
  of a frame's CPU time on the tablet. The SPU reciprocal estimate the SSAO
  reproduces is done in 32-bit integers there (Metal uses 64-bit); checked
  bit for bit against the Metal version on 44 million inputs.
- 3D textures exist on Vulkan too (`texture_create_3d`, a third view kind
  next to 2D and cube), so the occlusion volumes get their 8x8x8 cone LUT.
- Metal-only picture options (MetalFX, frame generation, `PS3_RES_SCALE`'s
  Metal path) do not apply.

## What changed in the toolkit for it

Taken from the inFAMOUS 1 port's toolkit, 3-way merged onto ours (same
base): the Vulkan backend and its helpers (`rsx_present_thread.h`,
`rsx_tex_filter.h`, `rsx_vk_thread.h`, the SMAA source), the SPIR-V
translator changes, bionic fixes (`cellFiber.c` without ucontext,
`win32_compat.c` affinity, `ps3_execinfo.h`), and the CMake for SDL2 and
glslang on Android. Our draw engine now defines `RSX_BE_INFAMOUS_ENGINE`,
which the Vulkan backend keys on; the engine's extra ops (light/SSAO passes,
3D textures, frame generation, ranged VS constants) are NULL there, and the
engine checks each one.

In the port: a Vulkan branch in `main.cpp`, the guest space as an
`mmap(MAP_NORESERVE)` reservation, the guest on a 256 MB-stack thread,
`libmain.so` (`SDL_main`) instead of an executable, and `game_patches.cpp`
hashing with the toolkit's SHA-1 instead of CommonCrypto.

## State (2026-12-18)

- Boots, plays the menus and loads the pier save; playable with the
  on-screen controls (`TouchPad.java` + `infamous2_touch.cpp`, an SDL
  virtual pad, from the Resistance 2 port).
- Pier gameplay went from ~9 fps to ~13 fps with two Vulkan fixes:
  - VS constants bound by range (only the rows the program reads, plus the
    viewport tail), instead of three 8 KB copies per draw;
  - the light pass no longer releases the depth snapshot it was just
    handed (Vulkan caches one per depth target): that freed the copy every
    other frame and made the ground and shadows blink at half rate.
- Also in this commit, and on the Mac too: the lifter's inline guest stores
  (the SPU reservation check inline, the special cases still out of line)
  and NEON versions of vaddfp/vsubfp/vmaddfp/vnmsubfp, bit-identical to the
  scalar forms (20 M random inputs incl. NaN/Inf/denormals, NJ on and off).
  On Android the lifted code is built without the NDK's stack protector.
- Where a frame goes (PS3_FTRACE, simpleperf): the RSX thread (FIFO decode
  plus Vulkan recording) is busy the whole frame, the SPUs 70-80%, the PPU
  main thread ~40 ms.

## Still to do

1. 30 fps: the RSX thread first (per-draw Vulkan calls, the sub-submit every
   32 draws, descriptor binds), then the SPU side.
2. Check the light, SSAO and occlusion-volume passes against the Mac on the
   same frame.
3. Button labels for ○, △, R2, L2, R3 (only ✕, □, L1, R1 are named).
4. Movies (FFmpeg for Android, as Resistance).
