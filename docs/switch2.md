# Switch 2 (Ounce): what a port needs

> **Final state (December 2026, the project is archived).** The port builds against OunceVK and runs on a Switch 2 with
> kaiHEN. The Russian edition was played on a console: 1920x1080 output, no frame cap of 30 (29-48 FPS in play at CPU
> 1101 / GPU 561 MHz). Not checked: the English edition, gyro aiming (libounce reports acceleration only, see below),
> touch, long sessions and the disc change. The Switch 2 quality settings are in `app/masseffect-switch2.toml`;
> `show_fps = true` there shows the frame rate.

Issue #8 asked for Switch 2 support through the [ounce devkit](https://github.com/ouncebrew/ounce-devkit). This page
began as the plan, written from the devkit's documentation and from the places in this tree that assumed a Switch 1;
the later sections record what was built and measured. Words you do not know are in the [glossary](glossary.md).

## What the devkit gives

| Part | What it is | Licence |
|---|---|---|
| [libounce](https://github.com/ouncebrew/libounce) | libnx with changes for the Switch 2. A libnx Makefile includes `$(DEVKITPRO)/libounce/switch2_rules` instead of libnx's rules; CMake uses `source $DEVKITPRO/switch2vars.sh` and `aarch64-none-elf-cmake` (toolchain `libounce/cmake/Switch2.cmake`). `-lnx` then links libounce. | ISC |
| [OunceVK](https://github.com/ouncebrew/ouncevk) | NVK (Mesa) with a Switch 2 backend: Vulkan 1.4 through `VK_NN_vi_surface` on the default `NWindow`, as on the Switch 1. One static `libvulkan.a`, only the `vk*` symbols global. Installed in `$DEVKITPRO/portlibs/switch2`. | Mesa (MIT) |
| [kaiHEN](https://github.com/ouncebrew/kaihen) | The homebrew environment on the console: hbmenu and hbloader are started by holding R on a native game. | GPL-2.0 |

Install: devkitPro pacman, then `sh install.sh` of ounce-devkit (adds the `[ounce]` repository with `libounce`,
`ouncevk`, `libkaihen`), or its Docker image (`devkitpro/devkita64` plus the devkit). The compiler is devkitA64,
unchanged, the same one this port already uses.

## What in this tree assumes a Switch 1

In order of how much work they are.

1. **The graphics driver.** The NRO links our own NVK build (`mesa/`, mesa-switch 26.2.3 plus
   `mesa/mesa-switch-masseffect.patch`) through `REXGLUE_SWITCH_NVK_SDK` (`sdk/cmake/rexglue_switch.cmake`,
   `tools/build_nro.sh`). On the Switch 2 it is replaced by OunceVK from `portlibs/switch2`.
   - The app reaches into the patched driver only through **weak** symbols (`nvk_switch_draw`, `nvk_switch_set4`,
     `vk_switch_preload_pipeline` in `masseffect_native_draws.cpp`) and checks them for null, so it links and runs
     without them: per-draw shortcuts and set 4 by differences are then off. OunceVK keeps Mesa's other symbols local,
     so they stay null.
   - The `NVK_SWITCH_*` environment variables (`masseffect_app.h`) are ignored by a driver without the patch.
   - Most of the patch is for the Switch 1 GPU (Maxwell GM20B: NAK latencies of its shared memory, ZCULL trace, branch
     flattening on Maxwell). The Switch 2 GPU (T239) is an Ampere, which upstream NVK supports itself. Port only what
     measurements on the Switch 2 ask for; the two pieces that are not GPU-specific are the WSI recovery of a poisoned
     `NWindow` and the GPFIFO tail reservation (`mesa/README.md`), check first whether OunceVK needs them.
2. **The build.** Done: `SWITCH2=1 tools/build_nro.sh` (see "Building the Switch 2 NRO" below).
   `-DREXGLUE_SWITCH2=ON` in `tools/switch/cmake/switch-devkitA64.cmake` takes libounce instead of libnx, puts
   `portlibs/switch2` before `portlibs/switch`, uses libounce's CPU flags (`switch2_cpu.mk`, Cortex-A78C) and defines
   `__SWITCH2__`; `sdk/cmake/rexglue_switch.cmake` then links OunceVK's `libvulkan.a` (`$DEVKITPRO/portlibs/switch2`).
3. **Clocks.** `sdk/src/ui/switch_apm.cpp` requests the Switch 1 performance configurations (`0x92220007`/`0x92220008`,
   GPU 460.8 MHz handheld) and the CPU boost mode. These ids are Switch 1 values: with `__SWITCH2__` the APM requests and
   the boost mode compile to nothing (done), until the Switch 2's own configurations are known.
4. **Cores and threads.** The tuning assumes 3 application cores (`masseffect_exclusive_core`,
   `masseffect_native_pipelines_prewarm_threads`, the core masks in `sdk/src/ui/switch_perf.cpp`). Find out how many
   cores a homebrew process gets on the Switch 2 (`svcGetInfo` core mask) before changing them; with more cores, the
   ring thread and the UE3 render thread no longer need to share one.
5. **Settings** (done, tested on a console 2026-12-10, Russian edition: 29-48 fps in play at CPU 1101 / GPU 561 MHz;
   the game thread is the busiest, 70-89 % of a core, with 6 cores available to the process). `app/masseffect-switch2.toml` is the Switch 2 variant of
   `app/masseffect.toml`, with every quality cut of the Switch 1 removed: the game's own 1280x720 (the most the EDRAM
   layout allows), FXAA (the game's 2x MSAA shows black polygons through models), up to 60 fps
   (`masseffect_present_interval = 1`), full shadows, no small-object culling or effect budget. The window is 1920x1080 handheld and docked (`sdk/src/ui/window_switch.cpp`), so FSR
   upscales 720p to 1080p. Copy it to the console as `masseffect.toml`.
6. **Input.** Joy-Con 2 and the Switch 2 Pro Controller go through libounce's HID; the gyro aiming in
   `sdk/src/input/switch/switch_input_driver.cpp` uses the libnx six-axis API, check that libounce reports the same.
7. **Packaging.** The installer page and `tools/build_nsp.sh` make a Switch 1 forwarder NSP. kaiHEN starts NROs from
   hbmenu (hold R on a native game), so the first Switch 2 release can be an NRO only. The build workflow has a
   `switch2` input (off by default) that adds `masseffect-nx-switch2.nro`, `masseffect-nx-rus-switch2.nro` and
   `masseffect-switch2.toml` to the draft release; they are installed by hand over the Switch 1 NRO in `sdmc:/switch/masseffect-nx/`. The installer
   page (a `switch2` NRO per edition in `installer/config.js` and an "NRO for Switch 2" choice) waits for a build that
   has run the game on the console.

## Order of work

1. Install the devkit, build its `examples/vulkan-clear` and run it on a Switch 2 with kaiHEN. **Done 2026-12-10**
   (libounce 20261127, ouncevk 20261123.1, libkaihen 20261201.1): the colour cycles, the log says
   `Swapchain: 1280x720, 3 images`. Build it from a path without spaces: the devkit rules break on one.
2. Add the `switch2` build target (items 1 and 2) and build the NRO against OunceVK with the clock requests off.
   **Build target done 2026-12-10**; the NRO itself is built where the game's generated code is (the build runner).
3. First console run: does it start, does `vkCreateInstance` succeed (`sdk/src/ui/vulkan/vulkan_instance.cpp`), the
   swapchain on the `NWindow`, the title screen. The logs are the same as on the Switch 1 (docs/measuring.md).
4. Then cores, resolution and the driver patch, each measured.

## Probe

`tools/switch2/probe` is a small NRO that checks on the console what the port relies on, without the game: firmware
and applet type, memory and address space regions, which syscalls the loader hints, which cores take a thread, the
port's own guest memory core (`sdk/src/core/guest_memory_switch.cpp`, built in unchanged) with the runtime's 4.5 GB
window and nine views and aliasing checks through them, the Vulkan device (driver, extensions, features, the formats the
renderer creates, memory heaps, queues) and the six-axis sensors while the console is turned. It writes
`sdmc:/switch/masseffect-switch2-probe.log`.

First run, 2026-12-10 (firmware 20.0.0, kaiHEN, started from hbmenu as an application):

- **Guest memory is blocked.** The loader does not allow `svcMapProcessCodeMemory`, `svcSetProcessMemoryPermission` or
  `svcMapProcessMemory` (nor `svcQueryPhysicalAddress`); only `svcSetHeapSize` and `svcMapPhysicalMemory` of the
  checked ones. The guest memory core builds the 360 address space from several views of one memory with exactly these
  calls, and the probe died in its first commit. On the Switch 1 the port has them through title takeover. The port
  cannot run under kaiHEN until either kaiHEN allows these calls or guest memory gets another way to alias views. The
  kaiHEN RO service only offers JIT aliases (read-only views of executable code), which is not that. The probe now
  skips this test when the calls are not allowed.
- **Memory.** 9024 MB in total, and the loader's heap override gives almost all of it to the heap at start (9020 MB
  used): the port's 1 GB `__nx_heap_size` does not apply.
- **Cores.** Threads start on cores 0-5 (core mask 0x3F); 6 and 7 are refused. The port is tuned for 3.
- **Vulkan** (third run; the on-screen console has to stay closed until Vulkan is set up, it holds the GPU): "Switch 2
  GPU (NVK model 0x808)", Vulkan 1.4, NVK Mesa 26.2.2, 137 device extensions. Every extension the renderer asks for
  (`sdk/src/ui/vulkan/vulkan_device.cpp`) is there except `VK_EXT_shader_stencil_export` and
  `VK_EXT_fragment_shader_interlock`, both optional (without interlock the EDRAM goes through host render targets).
  All the core features it checks are present (geometry shader, independent blend, BC textures, stores and atomics,
  dynamic rendering, demote to helper). Of the formats the code names, only `R5G5B5A1_UNORM_PACK16` and
  `D16_UNORM_S8_UINT` are unsupported; the main renderer (`sdk/src/graphics/vulkan`) uses neither. One memory heap of
  8880 MB with device-local, host-visible coherent and host-cached types; a graphics+compute queue and two
  compute/transfer queues, 64-bit timestamps.
- **Gyro.** The handheld six-axis sensor starts and runs (about 200 samples a second, acceleration about 1 g), but the
  angular velocity reads exactly 0.000 throughout: real gyro data is never exactly zero, even at rest. Through the
  Switch 1 six-axis API, libounce reports acceleration only, so gyro aiming needs another source on the Switch 2.
  The Pro Controller and Joy-Con handles gave nothing because only the handheld style was connected.

```sh
cd tools/switch2/probe && make DEVKITPRO=/opt/devkitpro    # from a path without spaces
```

## Guest memory on the Switch 2

What the probe found under kaiHEN (runs 1 to 6, 2026-12-10), and what the port does about it:

- **No aliasing.** The loader allows syscalls 0x01-0x29, 0x2C, 0x2D, 0x32-0x36 and 0x80. Nothing that maps one memory
  at two addresses (`svcMapProcessMemory`, `svcMapProcessCodeMemory`, code memory 0x4B/0x4C, shared memory 0x50).
  `svcMapPhysicalMemory` is listed but needs a system resource homebrew does not have (0xFA01 in the NFSU Switch 2
  port, which hit the same wall and carves its guest window from the heap).
- **No exceptions.** A data abort never reaches `__libnx_exception_handler` (tested with a handler that only writes a
  file): the kernel ends the process. So nothing may fault on purpose: no lazy commit, no MMIO by fault, no write
  watching by protection.
- **What works.** The loader heap is 8880 MB. A 4.5 GB block cut off its front in `__libnx_initheap`, 2 MB aligned,
  leaves malloc (and with it OunceVK, whose single memory heap is malloc's) the rest; 2 GB `malloc`s still succeed.
  `svcSetMemoryPermission` works on those heap pages. Zeroing 256 MB takes 15 ms.

The design, all under `__SWITCH2__` (the Switch 1 build is unchanged):

1. **One copy of every mirrored range.** The window keeps the layout of today (mapping offsets: virtual 0x00000000,
   xex 0x80000000, physical 0x100000000), but only the canonical ranges hold data. Every guest address is folded to its
   canonical host offset by its top byte (`rex_s2_fold[addr >> 24]`, added where the other ports add
   `REX_PHYS_HOST_OFFSET`):

   | guest range | is | host offset |
   |---|---|---|
   | 0x00000000-0x7EFFFFFF, 0x80000000-0x8FFFFFFF | itself | addr |
   | 0x7F000000-0x7FFFFFFF | physical 0 (GPU writeback; MMIO, see 3) | addr + 0x81000000 |
   | 0x90000000-0x9FFFFFFF | the xex range | addr - 0x10000000 |
   | 0xA0000000-0xBFFFFFFF | physical | addr + 0x60000000 |
   | 0xC0000000-0xDFFFFFFF | physical | addr + 0x40000000 |
   | 0xE0000000-0xFFFFFFFF | physical + 4 KB | addr + 0x20001000 |

   The generated code reaches memory only through the macros of `sdk/resources/templates/codegen/pch_h.inja`
   (`lwarx`/`stwcx`, `dcbz` and vector loads through `REX_RAW_ADDR`); the hand-written natives have their own copies
   (`app/src/native/me_hot_compat.h`, `me_audio_dsp.h`); host code goes through `Memory::TranslateVirtual`. All of them
   fold. The D-form split (`REX_ADDR_D`) is off on the Switch 2, as on Windows and macOS.
2. **The mirror ranges are closed.** `svcSetMemoryPermission(Perm_None)` on 0x7F000000-0x7FFFFFFF and
   0x90000000-0xFFFFFFFF of the window: an address that was not folded ends the process at the access that missed,
   instead of reading a stale copy.
3. **MMIO without faults.** Every plain load and store to 0x7Fxxxxxx takes a branch to the MMIO handler (registered
   ranges, as `REX_MM_*` do) and otherwise to the folded physical memory.
4. **Commit is zeroing.** The guest memory core for the Switch 2 (`sdk/src/core/guest_memory_switch2.cpp`, same
   `RexGm*` interface) maps nothing: a commit zeroes the pages that were not committed before (a bitmap over the
   canonical pages), a decommit forgets them. Protection is only recorded (`RexGmQueryProtect` answers what was set),
   never applied: a watched page cannot fault. The native renderer watches no memory; the SDK's own GPU path
   (`shared_memory.cpp`, `primitive_processor.cpp`) then sees no CPU writes to watched ranges, a known limit.
5. **The heap carve.** `app/src/me_packaged.cpp`'s `__libnx_initheap` calls `RexGmSwitch2CarveHeap` before malloc
   is set up: 4608 MB for the window (2 MB aligned), the rest for malloc and OunceVK.
6. **Host code.** `Memory::TranslateVirtual` / `TranslateRelative` fold; `HostToGuestVirtual` answers, for a page of
   the physical copy, the 0xA0000000 / 0xC0000000 / 0xE0000000 view that committed it. Native helpers that read guest
   memory through `base + address` use `RexGuestHost(base, address)` (`rex/system/switch2_fold.h`), and
   `PhysOff` in `me_hot_common.h` is the fold. Guest loads and stores are not volatile, as `tools/pch_no_volatile.py`
   makes them on the Switch 1.

Probe run 6 (2026-12-10) built `guest_memory_switch2.cpp` and the access macros unchanged and checked them on the
console: all 15 checks pass. The carve leaves malloc 4269 MB (2 GB `malloc` ok). `svcQueryMemory` shows the mirror
ranges at perm 0 and the canonical ones RW. Stores through one mirror read back through the others
(0x80/0x90, 0xA0/0xC0/0xE0, 64-bit across 0xBF/0xDF). 0x7F accesses reach the MMIO hook. A recommitted page reads
zeros and a committed one is kept. A write to a "read-only" page does not fault. Committing 256 MB takes 15.7 ms. The
fold costs 16% on a load-only loop (64 M loads: 135.5 ms folded, 116.9 ms plain), less in real code. Not tested yet:
the game itself (it needs the generated code and the game files on a Switch 2).

## Building the Switch 2 NRO

Same inputs as the Switch 1 build (docs/building.md: third-party sources, `tools/codegen.sh` with your disc), but no
Mesa SDK:

```sh
SWITCH2=1 tools/build_nro.sh                 # English: out/nx-switch2/masseffect-nx.nro
SWITCH2=1 tools/edition.sh ru build          # Russian: out/nx-ru-switch2/masseffect-nx-rus.nro
```

The first run builds the Docker image `masseffect-nx-build-switch2:<commit>` (devkitpro/devkita64, devkitA64 updated
as libounce needs, glslang, and the ounce packages from ounce-devkit's `install.sh` at `OUNCE_DEVKIT_COMMIT`). The
generated game code is the same for both consoles, so no new codegen is needed. On the console the files go where the
Switch 1 ones go (`sdmc:/switch/masseffect-nx/`), and the NRO is started from hbmenu (hold R on a native game).

Without Docker, with devkitPro and the ounce devkit installed on the machine, configure `app/` with
`-DCMAKE_TOOLCHAIN_FILE=tools/switch/cmake/switch-devkitA64.cmake -DREXGLUE_SWITCH2=ON` (the
`REXGLUE_SWITCH_NVK_SDK` default is then `$DEVKITPRO/portlibs/switch2`).

A Switch 2 with kaiHEN is available for the console runs (December 2026). The shader package does not change: it holds SPIR-V,
which OunceVK compiles for its GPU.
