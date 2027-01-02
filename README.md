# iOS 27.2 on the Redmi Note 8 (`ginkgo`)

> **Issues and fixes are welcome.** Found a bug, have a question, or know how something should be fixed? Please
> open an [issue](https://github.com/hakios-ginkgo/hxnu-mainline-kernel/issues). Include your phone model, RAM,
> region, Android/firmware version, boot cmdline and the relevant log lines when reporting boot or hardware issues —
> leave out serial numbers, IMEIs, Wi-Fi names/passwords, `identity.json`, and Bluetooth/MAC addresses.

The stock iOS 27.2 (`24B119`) user space on the **Xiaomi Redmi Note 8** (`ginkgo`, Qualcomm Snapdragon 665 /
**SM6125**, Adreno 610, UFS), running on Apple's open-source Darwin kernel (XNU `xnu-12377.121.6`) with our own
boot loader and drivers.

**By default nothing is flashed (a RAM boot).** The loader goes into RAM through `fastboot boot` from a computer,
Darwin runs from RAM for one session, and a reboot brings the phone back to Android with its data untouched. The
root APFS image (`root26-darwin.apfs`) is carried as the payload's ramdisk.

Darwin runs with the iPhone12,1 / iOS 27.2 (`24B119`) user space. The current status and remaining work are below.

## What works

"Works" means seen working on the phone in a RAM boot, not only built.

| Area | State | Details |
|---|---|---|
| Boot | works | `fastboot boot` of the ginkgo loader/kernel/root APFS payload; about 3–3.5 minutes to the home screen. `loader_return_after=420` returns to the loader/recovery with the kernel log in `logdump` |
| Display | works | 828x1792 framebuffer scanout on the 1080x2340 panel; `display-scan` enabled in the ginkgo board config |
| Backlight | works | DCS panel backlight (`backlight=2`) in the ginkgo board config |
| Touchscreen | works | Dual-variant touch on QUP0 SE2 SPI: FocalTech FT8719 (Huaxing) first, with automatic fallback to Novatek NT36672A (`touch-spi`) via `darwin_touch_absent()`; edge-latched IRQ, 250 Hz polling |
| Buttons | works | PMIC power button (PM6125 PON) and volume-up/down; `buttons=1` |
| CPU | works | `cpufreq-epss` enabled; logs show both core groups at their frequency tables |
| GPU | works | Adreno 610 through the Metal plug-in's **sysmem** path: Apple's shaders compile/cache and the UI renders. The home screen renders cleanly with no black artifacts. Idle/menu reaches 50–60 fps |
| Stability | works | Normal sysmem run: **0 SMMU faults, 0 GPU hangs, 0 `Flattened representation` aborts** |
| Diagnostics | works | `metal_fps=1` (plus `=passes` / `=draws`), SMMU fault candidate logging, loader live log + logdump capture, `oem screenshot` |
| Other hardware / userland | not verified in this work | Wi-Fi, Bluetooth, cellular/modem, camera, audio, sensors, battery/thermal, DSU, apps and general Darwin userland were outside these tests |

## Metal

iOS's own Metal framework stays; what sits underneath is this port's:

- **The device.** The Metal plug-in (`metal/plugin/`, in `hxnu-metal-engine`) supplies `MTLDevice`: command buffers,
  render and compute encoders, buffers, textures, IOSurfaces and drawables.
- **The shaders.** Metal AIR bitcode is translated into Mesa NIR (`compiler/air`) and compiled for Adreno 610 by
  Mesa's `ir3` compiler, with results cached on disk.
- **The GPU work.** The engine writes PM4 command streams itself and submits them through the kernel's GPU driver
  (`DarwinGPU`). On the A610 the working path is **sysmem**.

Key A610 notes:

- **GMEM/binng is off on A610.** The A610 VSC/GMEM path still produces SMMU faults and black artifacts, so the
  plug-in keeps tiling off for that chip permanently. `metal_gmem=1` and `metal_gmem_draws=N` are ignored on A610;
  `metal_gmem_a610=1` turns GMEM back on for diagnosis only.
- **Clock.** The board default is 745 MHz; `a610_mhz=900` is a stable optional test profile, not the default.
- **Performance.** Heavy Liquid Glass transitions are still GPU-bound: Control Center / QS and opening apps run
  about 20–49 fps (median around 30 fps), with full-screen shader passes of 13–26 ms. A diagnostic run without
  framebuffer-fetch barriers did not make the passes faster and caused GPU hangs, so barriers stay enabled.
- **Diagnostics.** `metal_fps=1` logs per-process fps and GPU pass timings; `metal_fps=passes` and `metal_fps=draws`
  add pass/draw breakdowns. `metal_gmem_a610=1` is the diagnostic GMEM override.

## Not yet

- **A610 GMEM/VSC hardware binning:** still produces SMMU faults and black artifacts; disabled on A610.
- **Consistent 60 fps under heavy UI effects:** not reached on iOS 27.2. The remaining cost is the full-screen
  Liquid Glass shader passes (`variable_blur`, `glass_background`, `downsample_blur`, etc.) and background load.
  A lighter user space without Liquid Glass (e.g. iOS 18) or reducing/optimizing those passes would be needed.
- **Framebuffer-fetch barrier removal:** not viable; a diagnostic run without the barriers gave no speedup and
  caused GPU hangs.
- **900 MHz as default:** stable as a test profile, but the board default remains 745 MHz.
- **Non-GPU features / general userland:** Wi-Fi, Bluetooth, modem/cellular, camera, audio, sensors, battery/thermal,
  DSU, apps and general Darwin userland stability were not verified in this work.
- **DSU / untethered / dual boot:** not part of this port or not verified; the default is the RAM boot above.

## The phone it is developed on

This port is developed and tested on one phone, and parts of it are still fitted to that phone rather than read from
yours:

| | |
|---|---|
| Model | Xiaomi Redmi Note 8, `ginkgo` |
| SoC | Qualcomm Snapdragon 665 (`sm6125`) |
| GPU | Adreno 610, chip `0x06010000`, 132 KB GMEM, 16 VSC pipes |
| Display | 1080x2340 panel; iOS framebuffer 828x1792 |
| Storage | UFS (`ufs=2` in the boot arguments) |
| Kernel | HackiOS XNU `12377.121.6` |
| User space | Darwin 27.2 / iOS 27.2, build `24B119` (iPhone12,1 user space) |
| Boot | RAM-only via `fastboot boot` (loader + kernel + root APFS payload) |

What is fitted to this phone so far:

- The board description is `pexpert/boards/ginkgo/board.dts` and `soc.dtsi`: EPSS cpufreq, PMIC power/volume
  buttons, dual-variant SPI touch (FocalTech FT8719 first, Novatek NT36672A fallback), DCS backlight, display
  scanout registers (`intf1`, pipe, `ctl0`), GPU A610 profile, and the 828x1792/1080x2340 display configuration.
- The display framebuffer base is `0x5c000000` (`loader.fb-base`, as the loader reports: `display 1080 x 2340 at
  5c000000`).
- The GPU driver profile includes the A610 GMEM base (`0x00100000`) and the A610-specific chip parameters; the
  display/backlight and touch changes are in the kernel tree.
- The payload carries the ginkgo loader, kernel, APFS ramdisk and `cmdline`; the base image supplies the UEFI and
  device tree.

## Getting a package you can boot

There is no prebuilt release kit in this repository; build from your own copy of the iOS 27.2 (`24B119`) IPSW and
your ginkgo base image.

### What you need

Linux or Windows with WSL, an LLVM/clang toolchain able to build HackiOS XNU (with `XNU_CLANG_DIR` and `llvm-ar`),
Mesa build dependencies for `hxnu-metal-engine`, an unpacked iOS 27.2 (`24B119`) IPSW in `ios27/` (with
`root26-darwin-tree` and `root26-darwin.apfs`), a working ginkgo/UEFI base boot image (for example
`ginkgo-mu-ios27.img`), and a ginkgo phone that can enter fastboot (`adb reboot bootloader` or the key
combination). No release or Apple IPSW files are included here.

1. **Build the kernel (only if kernel sources changed).** Pass `XNU_CLANG_DIR` (and `PATH` with `llvm-ar`)
   matching your LLVM install:

   ```sh
   cd hxnu-mainline-kernel
   PATH=/usr/lib/llvm-20/bin:$PATH XNU_CLANG_DIR=/usr/lib/llvm-20/bin makedefs/build.sh -j$(nproc)
   cd ..
   ```

2. **Build the Metal plug-in** (`build.sh` also builds the static core with Mesa):

   ```sh
   cd hxnu-metal-engine
   PATH=/usr/lib/llvm-20/bin:$PATH ./build.sh
   cd ..
   ```

3. **Install the plug-in into the root tree and rebuild the APFS ramdisk.**

   ```sh
   cp hxnu-metal-engine/out/plugin/Gpu ios27/root26-darwin-tree/lib/DarwinMetal.bundle/Gpu
   chmod 755 ios27/root26-darwin-tree/lib/DarwinMetal.bundle/Gpu
   python3 hxnu-mainline-kernel/tools/apfs/mkapfs.py -z -o ios27/root26-darwin.apfs \
       darwin=ios27/root26-darwin-tree
   ```

   Keep `-z`: without it the APFS image grows to ~114 MB instead of ~31 MB.

4. **Make a boot image with your cmdline and ramdisk.** Use any working ginkgo/UEFI base image (for example
   `ginkgo-mu-ios27.img`) for the loader, UEFI and device tree; `tools/ginkgo-mkimg.py` replaces the payload's
   `cmdline`, and optionally `kernel` and `ramdisk`:

   ```sh
   CMDLINE='console_scale=1 bootcpu=4 cpus=8 ufs=2 root_apfs=ufs_system cpufreq=1 buttons=1 touchscreen=1 backlight=2 launchd_unsecure_cache=1 rd=md0 fbtrace=10 gpu=1 gpu_hang_dump=1 gpu_log=1 metal=1 metal_cpu=0 metal_fps=1 poster_collections=1 fb_scanout=1 fb_pace=0 fb_queue=1 fb_threads=6 out_mb=24 apfs_ubc_read=0 loader_return_after=420'
   python3 hxnu-mainline-kernel/tools/ginkgo-mkimg.py /tmp/ginkgo-sysmem.img \
       ginkgo-mu-ios27.img "$CMDLINE" - ios27/root26-darwin.apfs
   ```

   - Add `a610_mhz=900` for the 900 MHz test profile; 745 MHz is the board default.
   - Do not add `metal_gmem=1` or `metal_gmem_draws=1` on A610: the plug-in forces sysmem on that chip
     regardless of those arguments. `metal_gmem_a610=1` is the diagnostic override for the still-broken
     GMEM/VSC path.
   - `metal_gmem_binning=1` is harmless on A610 because binning is disabled along with GMEM.
   - `loader_return_after=420` keeps the kernel running for 7 minutes, then returns the phone to the
     loader/recovery with the log written to `logdump`.

5. **Boot and wait for the home screen.**

   ```sh
   adb reboot bootloader       # if the phone is in recovery, or hold the keys for fastboot
   fastboot devices
   fastboot boot /tmp/ginkgo-sysmem.img
   ```

   Wait until the menu is actually visible before judging FPS or taking a screenshot. Put `metal_fps=1` in the
   cmdline for per-process fps/GPU-pass logs; `metal_fps=passes` and `metal_fps=draws` add pass/draw breakdowns.

6. **Collect results.**

   - While the kernel is up, `fastboot oem log` followed by `fastboot get_staged log.raw` works early but can
     hang after ~200 s; after `loader_return_after` expires the full log is in the `logdump` partition. In
     recovery:

     ```sh
     adb devices
     adb exec-out 'dd if=/dev/block/by-name/logdump bs=1M count=4 2>/dev/null' > logdump.bin
     ```

     Read from the first `== KERNEL LOG ==` to the first following `== END OF LOG ==`; bytes after that can be an
     older log left in the partition.

   - Screenshot: `fastboot oem screenshot` then `fastboot get_staged ui.raw` (`fastboot getvar screen` reports
     `828 1792 3328`). Raw pixels are BGRX, 3328-byte stride; convert with PIL/numpy if needed.
   - Check the log for `SMMU fault`, `gpu hang`, `Flattened representation`, `a610`/`metal`, and the
     `Gpu[...] fps:` / `passes timed by the GPU` lines.

## What is here

| Path | What |
|---|---|
| `pexpert/boards/ginkgo/` | ginkgo board description: clocks, display scanout/backlight, touch, buttons, GPU A610 profile |
| `bsd/dev/board/gpu/` | Adreno 610 bring-up, GMEM/SMMU setup, GPU queue, SMMU fault logging |
| `iokit/Kernel/BoardGPU*`, `MiniIOMobileFramebuffer.cpp`, `MiniIOSurface.cpp` | GPU client/submission and display scanout stand-ins |
| `bsd/dev/board/input/` | Touch and button drivers: `fts.c` (FocalTech FT8719), `touch_spi.c` / `ft5x06.c` (Novatek NT36672A fallback), `buttons.c` (PMIC power/volume), `input.c` |
| `bsd/dev/board/video/` | backlight (`backlight.c`) and display-scan helpers |
| `boot/loader/` | UEFI loader (RAM boot, live fastboot log, logdump/screenshot support) |
| `gpu/` (`hxnu-metal-engine`) | Metal plug-in and Adreno GPU engine; A610 sysmem fallback lives here |
| `tools/ginkgo-mkimg.py` | build a ginkgo boot image with a chosen cmdline, kernel and APFS ramdisk |

## Not in this repository

- No file of iOS or of Apple's IPSW: the user space and root APFS image are assembled from your own copy.
- No firmware of Qualcomm's or Xiaomi's, and no serial numbers, IMEIs, MAC addresses, keys or credentials.
- Nothing is written to the phone's storage in the default RAM boot.

Experimental and not verified in this work: untethered/dual boot, DSU/permanent user data, compute DSP, and
non-GPU hardware features.

## Building and running

Quick reference from the directory that holds `hxnu-mainline-kernel`, `hxnu-metal-engine` and `ios27`:

```sh
cd hxnu-mainline-kernel
PATH=/usr/lib/llvm-20/bin:$PATH XNU_CLANG_DIR=/usr/lib/llvm-20/bin makedefs/build.sh -j$(nproc)
cd ../hxnu-metal-engine
PATH=/usr/lib/llvm-20/bin:$PATH ./build.sh
cd ..
cp hxnu-metal-engine/out/plugin/Gpu ios27/root26-darwin-tree/lib/DarwinMetal.bundle/Gpu
chmod 755 ios27/root26-darwin-tree/lib/DarwinMetal.bundle/Gpu
python3 hxnu-mainline-kernel/tools/apfs/mkapfs.py -z -o ios27/root26-darwin.apfs darwin=ios27/root26-darwin-tree
python3 hxnu-mainline-kernel/tools/ginkgo-mkimg.py /tmp/ginkgo-sysmem.img ginkgo-mu-ios27.img "$CMDLINE" - ios27/root26-darwin.apfs
fastboot boot /tmp/ginkgo-sysmem.img
```

The full cmdline, step-by-step install/test flow and log capture are in "Getting a package you can boot" above.

## Documentation

- [doc/README.md](doc/README.md) — the kernel tree's documentation index.
- [doc/building/building.md](doc/building/building.md) — build requirements and images.
- [doc/boot/boot-args.md](doc/boot/boot-args.md) — every boot argument the kernel reads.
- [doc/drivers/drivers.md](doc/drivers/drivers.md) — every driver, its part and its boot argument.
- The rest of the ginkgo status and cmdline is in this file.

## Credits

HackiOS XNU and its team (kernel port, loader, common drivers, user space and `hackios-metal` / `hxnu-metal-engine`),
Mesa (`freedreno`, `ir3`), Apple's open-source releases (`xnu` and friends), and Qualcomm's/Xiaomi's published Linux
kernel sources.

## Licenses

The XNU patch and files derived from it are under the Apple Public Source License 2.0 ([APPLE_LICENSE](APPLE_LICENSE));
the rest is under MIT ([LICENSE](LICENSE)), as file headers state. Third parties: [NOTICE.md](NOTICE.md).

This is an independent research project, **not affiliated with or endorsed by Apple Inc. or Xiaomi**; "Darwin",
"iPhone", "XNU", "Apple" and "Redmi Note 8" are named only to describe what the code works with.
