# KartPad-NX architecture

How the port is put together, and the constraints a change must keep. Build steps are in
[BUILDING-SWITCH.md](BUILDING-SWITCH.md); current status is in the [README](../README.md).

## Products

| Product | Source | What it is |
|---|---|---|
| Game NRO, base | `switch/`, staged runtime, local translation | `build/switch-fullapp/kartpad.nro` |
| Game NRO, Retro Rewind | same, plus the RR mod translation | `build/switch-fullapp-rr/kartpad-retro-rewind.nro` |
| MKW Launcher | `launcher/` | disc extraction, mods, profiles, saves, Miis, settings, updates; starts a game NRO |
| AIO builder | `aio/` | Windows program running the whole pipeline on a user's PC; writes the SD card folder |
| Web builder | `web/` | static site (GitHub Pages) + a server on the maintainer's PC running the same pipeline on an uploaded disc |

The game NROs contain translated Nintendo code and are local builds only
([DISTRIBUTION.md](DISTRIBUTION.md)). The public launcher is game-free; a local "payload" launcher
can carry both game NROs zstd-compressed in its RomFS and unpacks one to
`sdmc:/switch/mkw-launcher/.games/` before launching it with `envSetNextLoad`.

## From disc to NRO

```text
user's RMCP01 disc ──extract──> dvd_root on SD (sys/fst.bin, files/...)
main.dol + StaticR.rel ──translate (WiiCompiled recompiler)──> C++ shards + data initializers
shards ──transform (builder passes: ABI boundaries, optional CPU rewrites)──> build input
staged runtime + Aurora (+ switch/patches) ─┐
switch/src, switch/deko ────────────────────┼─ FullApp.cmake ──> kartpad_full.elf ──> NRO
Dawn Null, SDL3, libnx, deko3d ─────────────┘
```

Every game function is translated C++ compiled for AArch64; the game NROs contain no PowerPC
interpreter. Profiles are `base` and `retro-rewind`. The translated graph, data initializers and
generated native regions stay under `private/` and `build/`.

Retro Rewind's `Code.pul` is translated in too (`translate-mod`: the module image, its functions
and the base functions its hooks patch), so a new Retro Rewind version means a rebuild. The
builders take the newest version from Retro Rewind's own feed (`rr_from_feed` in
`aio/pipeline/kpnx_aio.py`) and fall back to the approved list if it doesn't build yet. Loading a
new `Code.pul` at runtime instead (a Kamek loader plus an interpreter for changed code) is in
progress in `switch/src/dropin/`, not part of the game build: [RR-DROP-IN.md](RR-DROP-IN.md).

The staged runtime and Aurora (`build/wiicompiled-fpscr`) are a working copy of upstream
WiiCompiled plus `switch/patches` ([switch/patches/README.md](../switch/patches/README.md)).
Edit the staged tree, then regenerate the patches; a clean re-stage loses anything else.

## Runtime

```text
translated game functions
        │ guest memory, guest calls (ppc_runtime.h, abi_bridge.h)
WiiCompiled runtime: OS/scheduler, DVD/NAND, AX audio, GX, input, network HLE
        │
Aurora GX state, shader generation, pipeline cache
        │ WebGPU API on Dawn's Null backend (object handles only)
switch/deko: native deko3d adapter (__wrap_wgpu* link-time wrappers)
        │
deko3d ──> libnx NWindow
```

### Guest memory

Translated code expects a flat 4 GiB guest space with coherent cached, uncached and physical
mirrors. `switch/src/runtime/guest_flat_memory_switch.cpp` reserves 4 GiB of address space with
libnx virtmem and backs MEM1/MEM2 with shared-memory objects in 4 MiB slices, each slice mapped
at all its mirrors. One large backing object fails on hardware with `KernelError_OutOfResource`.
The MEM2 arena spans both 32 MiB MEM2 slices (`SystemBridge::SeedLowMemDefaults`); a 32 MiB arena
made archive decompression stomp MEM1.

### Threads, fibers and TLS

The guest scheduler runs guest threads as host fibers: `switch/src/aarch64_fiber*` implement an
AArch64 callee-saved coroutine, wired into `fiber_manager.cpp` by `wiicompiled-switch-runtime.patch`.

Clang reads TLS through `tpidr_el0`; libnx's GCC soft-TLS uses `__aarch64_read_tp()`.
`switch/src/clang_tls_switch.c` copies libnx's TLS base into `tpidr_el0` in an early constructor
and in a `pthread_create` wrapper, which also gives every worker an 8 MiB stack (Tint needs it);
`pthread_join` frees it. `exit()` is wrapped to `_exit()`: the full C++/libnx teardown overflowed
the main stack on hardware. Thread roles and core placement are in `switch/src/perf_switch.cpp`.

### Console and logs

The libnx software console and the renderer share the default NWindow. `main_switch.cpp`
redirects stdout/stderr to `sdmc:/switch/kartpad/kartpad-runtime.log` **before** `consoleExit()`:
`consoleExit()` frees the framebuffer but output still reaches the console devoptab, and the
first print afterwards faulted.

### Game data

`sdmc:/switch/kartpad/data` holds the extracted disc (`sys/fst.bin`, `files/`, and the
`.kartpad-extraction-complete` manifest). The launcher normally extracts it;
`runtime_host_switch.cpp` can extract from a dump on the SD card when it is missing. Saves and
NAND live under `sdmc:/switch/kartpad/NAND`, settings in `Config.toml` and `perf.cfg`, caches in
`Cache/`, logs in `kartpad-runtime.log` and `Logs/`.

### Input

`switch/src/input_switch.cpp` reads up to four libnx pads and maps them to the Classic Controller
contract (`switch/include/kartpad/android/gamepad_contract.h`). `wiicompiled-switch-input.patch`
feeds it to the KPAD/WPAD HLE as Classic Controllers.

Input settings live in `sdmc:/switch/kartpad/controls.cfg`, edited from the port menu
(Controls). The file keeps only what differs from the defaults, one line each:

| Line | Meaning |
|---|---|
| `p<N>.<style>.<input> = <button>` | player N's physical input sends that Classic Controller button (`none`, `a`, `b`, `x`, `y`, `l`, `r`, `zl`, `zr`, `plus`, `minus`, `up`, `down`, `left`, `right`). Styles: `pro`, `pair`, `sideways` (one Joy-Con), `handheld` |
| `p<N>.<style>.steer = right` | steer with the right stick (not for `sideways`) |
| `p<N>.motion = on` | motion controls for player N, whatever controller they hold. Off by default. (`p<N>.sideways.motion = on` from the first builds is read the same way) |
| `p<N>.vibration = off`, `weak` or `strong` | how strongly player N's controller vibrates; `normal` without the line |

With motion controls on, the player's controller (Pro Controller, Joy-Con pair, handheld, or one
Joy-Con sideways) reaches the game as a sideways Wii Remote (`WPADProbe` reports a core remote,
`KPADRead` a core `KPADStatus` with the controller's accelerometer from
`hidGetSixAxisSensorStates`; a Joy-Con pair uses its right Joy-Con). Tilting the controller like a
wheel steers through the game's own Wii Wheel code, which also does tricks and wheelies on a
shake. The button mapping still applies: each Classic button becomes the Wii Remote button with
the same race use (A → 2 accelerate, B → 1 brake, R → B drift, L → +Control Pad items, X/ZR → A
look behind, +/−), the D-pad buttons (on one Joy-Con, the stick press) send a shake, and the stick
is the +Control Pad (menus; items in a race). There is no tilt deadzone or sensitivity setting:
the game applies its own Wii Wheel curve to the accelerometer.

Vibration is the game's own: `WPADControlMotor` switches player N's Wii Remote motor on and off, up
to once per frame, and a thread in `input_switch.cpp` turns that into the amplitude of the
controller's actuators. The game gives a Classic Controller none (the motor would be in the remote
the player isn't holding), so once StaticR.rel is loaded wpad.cpp swaps the `HasRumble` entry in the
vtable of `Input::WiiController` for a function that returns true. The console's own vibration setting still
applies on top.

## Graphics

Aurora keeps its WebGPU renderer. Dawn runs its Null backend, so WebGPU calls create real Dawn
objects but no GPU work; the `__wrap_wgpu*` functions in `switch/deko` (list:
`wrap-symbols.txt`) intercept the calls that matter and execute them with deko3d. See
`switch/deko/backend_internal.h` for the adapter's parts, locking and resource lifetimes.

Shaders: Aurora generates WGSL per pipeline; Tint translates it to GLSL; the UAM compiler
(`switch/uam`, one compiler thread) compiles it to DKSH. Three caches avoid recompiling:

| Cache | Key | Where |
|---|---|---|
| native stages (`dksh_local.bin`, journaled) | WGSL hash + stage + entry, compiler id | `sdmc:/switch/kartpad/Cache/deko/` |
| pipeline recipes (`pipeline_cache_deko.db`, SQLite) | Aurora `PipelineConfig` hash | `sdmc:/switch/kartpad/Cache/` |
| RomFS seeds: DKSH and recipes recorded from earlier sessions | as above | `romfs:/deko/`, copied to the SD when their id changes |

At boot every recorded recipe is rebuilt in the background in first-use order (prewarm), so
pipelines seen before do not compile while playing.

## Audio

The AX HLE mixes guest voices; SDL3's Switch audio backend (with
`sdl-switch-audio-queue.patch`: double-buffered AUDOUT, buffer ownership) plays them. The mix runs
on a hosted guest sound thread.

## Guest-call boundaries

A few guest calls need preserved registers republished around them (scene, archive, menu-model
and globe-scene boundaries; headers in `switch/src`, injected by `builder/inject-*.py`). They are
guards for observed corruption whose first producer is not yet identified; do not remove them
without that evidence. Never `PPC_NATIVE_OVERRIDE` an indirect-dispatch target such as
`0x8015df4c`: startup aborts with "Stale generated indirect dispatch winner".

## Launcher

`launcher/source` is split into `app` (loop, input, overlay), `screens`, `ui`, and services in
`data` (saves, licenses, Miis, settings, mods), `disc` (extraction), `payload` (unpack, launch) and
`net` (signed updates: `source/net/README.md`). Screens call services; services own files.

Mods: folders in `sdmc:/switch/kartpad/mods/` are listed in the Mods tab and switched on per game
(`config.json` `mods`). Before a launch the launcher writes that game's enabled folders to
`Config.toml` `[paths] overlay_roots`; the runtime's Riivolution layer (`riivolution.cpp`,
`dvd.cpp`) mounts each as a disc-shaped overlay, or applies its `riivolution/*.xml`, above the
disc and Retro Rewind. File replacement only: memory and code patches aren't applied.
A Riivolution pack's options are chosen on the mod's screen and saved in the pack's own
`riivolution/config/RMCP.xml` (Riivolution/Dolphin's choices file, which `riivolution.cpp` reads);
a pack with none gets every option on except those whose files include a `.dol`/`.rel`.
Mods of loose files ("My Stuff", anything without its own XML or a disc layout) are never written
to: the launcher writes one `sdmc:/switch/kartpad/riivolution/KartPadNX Mods.xml` (that folder is
then the overlay root, so externals reach `mods/` and `mods-generated/`) mapping each enabled
folder by file name, later patches winning. Files that belong inside archives are injected by
`data/mod_builder.cpp` before the launch: `.szs` members matched by name (narrowed by folder
names such as `Driver/`), character `.png` icons converted to the archive's TPL, BrawlBox
`.brwsd`/`.brbnk` exports replaced in `revo_kart.brsar` (appended, tables repointed), and
Wheel Wizard / Pulsar patch files (`<name>.<Archive>.szs` holding only changed members, `.delete`
entries, `<name>.revo_kart.szs` for the sound bank, loose `<member>.<Archive>`). The patched
copies go to `sdmc:/switch/kartpad/mods-generated/<game>/` and are rebuilt only when a mod file
or a base archive changes (`inputs.txt`; `build-log.txt` lists what went where). New mod folders
are switched on for both games the first time the launcher sees them (`config.json`
`known_mods`).
