# Optimization plan (2026-11-12): what is left, ranked, with instructions

Written for whoever executes this next. Everything here was checked against today's tree
(`private/upstream-port/data/ws`, built 2026-11-12 from commit 8b4721a) and is **not** already in
`docs/RR-PERFORMANCE-2026-10.md`. Read that file's summary table first so you do not redo its work.

Numbers marked *measured* were measured offline today. Nothing here has run on hardware.

## Why these, and not something else

Races at stock clocks (1020 MHz) are bound by the game thread: 92-98% busy, ~75% of it translated
code. The GPU is idle (frame fence 0 ms) and the frame worker uses 20% of a core. So renderer and
GPU work cannot raise race FPS. Only game-thread CPU time can.

Why a small CPU saving is worth a lot. Mario Kart Wii runs one logic tick per elapsed 60 Hz retrace
and draws once per frame. Let `c` = game-thread ms per logic tick, `d` = game-thread ms per drawn
frame. While `c + d <= 16.67` the game holds 60. Above it, some frames carry two ticks, and the
drawn rate settles at about

    FPS = 60 * (16.67 - c) / d

With the observed heavy stretches (`c + d` = 18 ms, FPS 31-45) this gives `c` = 14, `d` = 4. At
those values **each 1 ms taken off a logic tick is worth about 15 FPS** until 60 is reached. This is
a model fitted to the logs, not read from the game's code. It explains the "65-69 or 31-45" split
the October doc describes, and it says to cut tick cost (translated code) before anything else.

## Ranked list

| # | Change | Layer | Expected | Risk | Size |
|---|---|---|---|---|---|
| 1 | Stop writing dead registers back at returns (ABI step A) | translator | -5% instructions in hot translated code, measured lower bound | low | small |
| 2 | Stop saving nonvolatile registers through the guest stack (ABI step B) | translator | another -8.5% (A+B: -13.4% instructions, -33% stores, -25% loads, measured upper bound) | medium-high | large |
| 3 | Socket calls off the game thread (online races) | runtime | 7.7% of the game thread online (57.5 of 750 samples/s) | medium | medium |
| 4 | Retrain the instrumented PGO profile, and fail the build on stale profiles | build | restores PGO for hot functions that silently lost it | low | small |
| 5 | Wider register-passing ABI on AArch64 (ABI step D) | translator | more functions skip `CpuContext` entirely; not measured | low-medium | small |
| 6 | Drop the return-address store for calls that never read it (ABI step C) | translator | ~3 instructions per call plus 4-6 per callee; not measured | medium | medium |
| 7 | Flat table for indirect calls | runtime | ~1% of the game thread | low | small |

Do them in this order: 4, 1, 5, 3, 7, then 6 and 2. Item 4 goes first because items 1, 2, 5 and 6
change every shard's text, which invalidates the profile again; retrain once more after the last
translator change you ship. Follow the owner's rule: fold changes into one build per hardware test.

## Status (2026-11-13)

| # | State |
|---|---|
| 1 | **Done in the translator**, `switch/patches/translator-kartpad.patch`. Offline, real translator output, 780 functions holding 52% of the base translated profile weight, no profile: instructions -3.0%, stores -8.4%, loads -7.5% (time-weighted). Not run on hardware. See "What item 1 turned into" below. |
| 4 | **Measured, not fixed.** 142 functions compile without their profile (`private/perf/pgo-stale-2026-11-12.log`), among them `HleFifoWrite` (hottest GX HLE function), `rr_overlay_80562888`, `func_80099D90`, `func_8009B5D0`. Fixing it needs a training session on the console. `private/perf/pgo_stale.py` counts them for any work folder. An in-build check is not possible while the shards compile with `-w`: clang drops the mismatch warning even with `-Werror=backend-plugin`. |
| 2, 3, 5, 6, 7 | Not started. |

## Status (2026-11-27): round 2, after a survey of the other Switch ports

Cumulative offline result against the 2026-11-12 shards (same 8 hot shards, 52% of the base translated
profile weight, no profile): **instructions -4.8%, stores -11.0%, loads -8.2%** (time-weighted).

Builds (in `private/perf/candidates`, each with its ELF and map): `rr-b1` (Retro Rewind perf, for
`/switch/kartpad-rr-perf.nro`), `base-b1` (vanilla, for `/switch/kartpad-vanilla-test.nro`), `rr-t4`
(Retro Rewind instrumented PGO training, "KartPad RR Train", for `/switch/kartpad-rr-train.nro`; it
writes `sdmc:/switch/kartpad/pgo/kp-*.profraw` at each race end and every 5 minutes). Deploy with
`private/perf/deploy.py TAG [NAME]`. The perf builds still use the 2026-10-31 profile (r1-rr), which
misses the functions this round and the 11-12 merge changed; merge rr-t4's profraw files with
`E:\tools\llvm19\...\llvm-profdata.exe merge -sparse` into a new `<name>.profdata`, point
`private/pgo/current-retro-rewind` at it, and rebuild.

| Change | Where | Offline | State |
|---|---|---|---|
| Item 1 (dead volatile write-backs at returns), above | `translator-kartpad.patch` | -3.0% instructions | rr-a1 ran one race on hardware, no crash |
| Item 6: return-address stores before calls to functions that only save/restore LR | `builder/elide-call-lr-stores.py` (AIO pass) | -0.8% instructions, -1.2% stores | built, not run |
| Part of item 2: r14-r31 that the callee preserves and never uses are not published before the call, and a preserving return does not write back what the body never published | `translator-kartpad.patch` (`GuestNonvolatilePreservationAnalyzer.AnalyzeWithConsumption`, `GuestNonvolatileConsumption`) | -1.0% instructions | built, not run |
| GX display-list scan cache takes lists up to 1 MiB (was 64 KiB); a list whose flattened copy exceeds 64 KiB is still not stored | `06-runtime-gx.patch` (`gx_dl.cpp`) | GX HLE thread | built, not run |

### How the nonvolatile change stays safe

- The invariant it keeps: at every return of a translated function, `ctx->gpr[N]` (N = 14..31) holds
  what it held at entry, whenever the function provably preserves N. So callers that do read
  CpuContext (Retro Rewind code with LR continuations, natives, the boundary guards) still see the
  right value; only the inside of a function lets CpuContext lag behind its locals.
- A caller skips publishing rN before a direct call only when the callee preserves rN (the b73
  preservation analysis) and does not *use* its entry value: arithmetic, an address, a compare, a
  store outside its own frame, an argument or return register, or handing it on unchanged to a
  callee that uses it. Saving to its frame and restoring is not a use. Indirect calls follow the
  EABI (as reload elision already assumes); natives use none except OSLoadContext.
- Natives that replace a translated function at link time (`__wrap_func_*`, e.g. the THP decoder,
  which checks its caller's r23-r30) are invisible to the translator, so the skipped write-backs are
  emitted as `// kp-nv: ctx->gpr[N] = rN;` and `elide-call-lr-stores.py` uncomments them before
  every call to a wrapped target. The same pass restores the return write-backs of any function that
  holds a boundary guard or such a call.
- Indirect calls keep publishing everything.
- Off switches when translating: `KARTPAD_NV_FLUSH_ELISION=0`, `KARTPAD_RETURN_TRIM=0`,
  `KARTPAD_LR_ELISION=0` (the builder pass). `KARTPAD_NV_DEBUG=<file>` lists why each function uses
  an entry value.

### What the other ports taught (and what is already here)

Surveyed: the ~575 ports listed in robzilla10001/SwitchPorts; read in depth the PowerPC
recompilations and Aurora ports (clones in `E:\tools\references\switchports\repos`, not in git):
nsmbw-nx and nsmbw-switch (WiiCompiled forks), spm-nx (WiiCompiled), SwitchWakerHD (Wii U static
recompilation), UnleashedRecomp-NX, sasrt-nx/rr6-nx/asura-nx (XenonRecomp/ReXGlue), mkdd-nx, sfa-nx,
SwitchWaker, nier-nx.

- **Already done here:** flat guest memory with block mappings, inline TLS (`-mtp` reads through
  `tpidr_el0`), `-fomit-frame-pointer`, PGO with a hot link order, CR liveness, static GQRs, natives
  for hot nw4r code, buffered logging, CPU boost by clkrst (not apm's FastLoad, which drops the GPU
  to 76.8 MHz), THP decode off the game core.
- **Taken this round:** return-address store elision (SwitchWakerHD `PPC_SET_LR`, XenonRecomp
  `skip_lr`), callee-aware write-back elision (SwitchWakerHD round 49), the 1 MiB display-list cap
  (nsmbw-nx).
- **Next, from the same sources** (each measured on hardware there):
  1. GXBegin vertex publish memo (nsmbw-nx `NEWER_PERFORMANCE.md`, "GX vertex publish"): KartPad's
     `PublishAuroraVtxState` still republishes 26 descriptors and up to 17 VAT entries on every
     begin, with no memo; nsmbw cut that path from 13% to 4% of its guest samples. Here it runs on
     the GX HLE thread, so it shortens the draw-done chain that binds the menus at stock clocks.
  2. Raw FIFO path caches (vertex size and first attribute per generation, direct packet stores).
  3. FIFO hand-off by buffer swap instead of a copy.
  4. A fresh instrumented PGO profile (nsmbw-nx: -14% on its heaviest level; SwitchWakerHD:
     +3-7.5% fps). A training build is on the SD card as `kartpad-rr-train.nro`.
  5. Item 5 (state-free budget 4 -> 8 inputs on AArch64): mkdd-nx's next step is the same idea
     ("register arguments for generated calls", ~874k context loads/stores a frame there).
- **Not useful here:** the guest base in x28 (KartPad's base is a `const` global, so clang already
  keeps it in a register; nsmbw and SwitchWakerHD measured ~2% from it on codegen without that),
  `async_copies`/`inlineWhenIdle` (nsmbw-specific code), Eden for testing (it does not implement
  `svcCreateSharedMemory`, which the guest memory mirrors need).

### What item 1 turned into

- Dropped at a plain return: r0, r5, r7-r12, f0, f2-f5, f7-f11, f13, CTR, when the function writes
  them. Kept everywhere: r6, f6, f12 (read after an indirect call somewhere), XER (every compare
  copies XER[SO]), CR. In the Retro Rewind build r12 is kept too (two hooks read it after an
  indirect call). 23,979 of 29,637 functions drop 316,755 write-backs in total.
- **The assumption "compiled code never reads a volatile register after a call" is false.**
  `func_807ECA8C` reads r6 after a virtual call on a path where the original source left a
  variable uninitialised. The analysis found it. Never trim without the analysis.
- A dropped store stays in the emitted file as `// kp-dead: ctx->gpr[N] = rN;`, on its own line.
  The mod translation (`translate-mod`) checks Retro Rewind's own code and removes the marker
  from the base functions it needs: three patched functions read r0 or f3 after calling a base
  function (a patch removed the instruction that set it). The log line is
  `[translator] Return write-back restored: ...`.
- Mod code itself is never trimmed. A function with a state-free variant is never trimmed.
- `ps_mr` was missing from `GuestHelperEffectCatalog.PureHelpers`, so every function containing
  one was a full fence. Fixed in the same patch (50 fewer fenced functions).
- Off switch: environment variable `KARTPAD_RETURN_TRIM=0` when translating.
- `private/perf/retranslate.py` retranslates an AIO work folder in place (`--build` compiles and
  links). `private/perf/shard_ab.py OLD NEW` compares two `build_shards` folders.
  `private/perf/native_leftover_reads.py` lists natives that read a dropped register after a
  guest call (none today).
- Not covered: the drop-in Retro Rewind loader (`switch/src/dropin`) interprets mod code at run
  time, where nothing can restore a marker. Build with `KARTPAD_RETURN_TRIM=0`,
  `KARTPAD_NV_FLUSH_ELISION=0` and `KARTPAD_VOLATILE_FLUSH_ELISION=0` for it.
- The instrumented profile keys functions by control flow, which dropped stores do not change.
  The `ps_mr` fix does change it for about 100 functions and their callers.

Not on the list because I looked and found nothing new and large: the deko3d renderer, shader
loading, audio mixing (the mix worker sleeps on a condition variable; its "16%" is inlined mixing),
guest memory mapping (already block-mapped), the display-list path on the GX HLE thread (upstream
already caches scans, classes and digests). A fourth CPU core is not available: the process gets
cores 0-2 from the homebrew loader, and `switch/src/perf_switch.cpp` already uses all three.

## Status (2026-11-27, later): round 3, volatile flush elision and item 5

Offline, against the round-2 shards (same 6 hot shards, no profile, time-weighted; saved in
`private/perf/abi-round2/{rr,base}-build_shards`):

| Build | Instructions | Stores | Loads |
|---|---|---|---|
| Vanilla | -7.1% | -9.3% | -3.9% |
| Retro Rewind | -2.8% | -7.6% | -4.1% |

What changed (`switch/patches/translator-kartpad.patch`, now 14 files):

- **Volatile flush elision** (`GuestVolatileUseAnalyzer`, `GuestVolatileUse`). 15,666 of 29,637 functions
  are fenced (an indirect call below them), so every call to them published every dirty register. Now a
  direct call leaves out r0, r3-r12, f0-f13, CTR and CR when the callee never reads them before writing
  (least fixed point over the call graph; indirect calls and fenced natives read only the EABI arguments
  r3-r10, f1-f8, cr1; mod-overridable callees read everything) and the caller does not read them after
  the call, or the callee definitely writes them. CR goes as a whole: skipped only when no field the
  caller wrote is read by the callee or live after. Off: `KARTPAD_VOLATILE_FLUSH_ELISION=0`.
- Two markers for a skipped publish: `// kp-nv:` holds whatever the callers read after this function
  returns; `// kp-nx:` holds only because no caller reads that register after the return (it rests on
  the return write-back table). translate-mod's check puts back `kp-dead` and `kp-nx`, never `kp-nv`;
  `builder/elide-call-lr-stores.py` puts all of them back before calls to link-time-wrapped natives.
- The mod check (`GuestReturnWriteBack.CheckModCode`) now follows demand through Retro Rewind's whole
  code (overlays, continuations, Kamek module) and through pass-through and tail calls. A continuation
  (`rr_continue_*`) returns for the base function it resumes, so its exit demand is that function's
  (base callers, mod callers, indirect). Restores that reach an indirect call go into one pass over all
  base files at the end.
- **Why Retro Rewind gains less:** its patched code reads r0 (2 sites), r5, r12 (2), f3, cr0 and CTR
  right after an indirect call, so every base function must publish those at its returns
  (`Return write-back restored in every base function: r0,r5,r6,r12,f3,f6,f12,cr0,cr1,cr5,cr6,cr7,ctr`).
  The round-2 Retro Rewind build trimmed some of them; that build was wrong at those sites.
  `KARTPAD_MOD_TRIM_REPORT=<file>` lists the mod sites and the continuation owners.
- **Item 5 (state-free budget):** `CxxLinearCodeGenerator.StateFreeInputBudget`, 8 inputs (x0-x7; PPC_FPR
  is an 8-byte union, not an HFA), was 4. State-free functions 299 -> 425 (Retro Rewind), call-site
  specializations 74 -> 196. Static instructions +0.5%, because each new state-free call keeps the full
  boundary as its cold fallback arm; the taken arm passes registers and touches no `CpuContext`.
  Off: `KARTPAD_STATE_FREE_INPUTS=4`.
- Tests: 654 pass (`GuestVolatileUseTests`, continuation demand, chain restore with both markers).
- Builds (`private/perf/candidates`, each with ELF and map): `rr-c1` -> `/switch/kartpad-rr-perf.nro`,
  `base-c1` -> `/switch/kartpad-vanilla-test.nro`, `rr-t5` (instrumented PGO training, "KartPad RR
  Train") -> `/switch/kartpad-rr-train.nro`; deployed 2026-11-28 04:51 UTC, verified by download-back
  hash. They supersede rr-b1/base-b1/rr-t4. The perf builds still use the 2026-10-31 profile, which
  misses every function these rounds changed: play rr-t5, then merge its profraw into a new profile.
  Not run on hardware yet.

## Status (2026-11-28): round 4, genuine CR reads and address-taken indirect demand

Offline, against the round-3 shards (`private/perf/abi-round3/{rr,base}`, same 6 hot shards, no profile):

| Build | Instructions | Stores | Loads |
|---|---|---|---|
| Vanilla | +0.29% (-0.65% unweighted) | -2.87% | -0.29% |
| Retro Rewind | -2.84% | -1.71% | -2.09% |

Vanilla's instruction line is clang inlining smaller callees: its hottest function (`func_800AB760`) grows
3,684 -> 5,324 instructions because its calls drop 112 -> 80.

- **CR reads are genuine** (`GuestVolatileUseAnalyzer.TransferLocal`, shared by the return-trim analysis).
  `crclr` (`crxor b,b,b`) and the other constant cr-logicals read nothing; CodeWarrior's 0/1-from-compare
  idiom, `mfcr rD; rlwinm rD,rD,n,31,31`, reads only the fields of the bits it extracts, also with an
  instruction or a float helper in between and across a fall-through into the next block. Base call sites
  that "read a register after the call" went 7,433 -> 290; the demand after indirect calls in both games
  lost cr1, cr5, cr6, cr7. Retro Rewind still demands cr0 after one virtual call (overlay 0x8056F7F0,
  block 0x80570454 branches on the callee's cr0), so its address-taken functions keep publishing CR.
- **Address-taken indirect demand** (`GuestAddressTaken`). What hand-written code reads after an indirect
  call only concerns functions an indirect call can reach: those whose address is an aligned word in the
  image outside every function's code (vtables, tables, data), or a constant some body builds (lis/addi,
  lis/ori, immediates). 15,235 of 29,637 functions. The return trimming, the exit liveness of the volatile
  flush elision and translate-mod's "every base function" restores (Retro Rewind: r0, r5, r6, r12, f3,
  f6, f12, cr0, CTR) now apply only to those and their pass-through chains. translate-mod adds the base
  functions the mod's image or bodies point at (83). The table carries the set (`addressTaken`).
  Off: `KARTPAD_ADDRESS_TAKEN=0`. What it cannot see: a function address computed by other arithmetic,
  or written into guest memory by the runtime.
- Tried and dropped: compares copying a constant 0 for XER[SO] (provable: nothing but context restores
  writes XER's top bits), but clang already removed those loads as dead, so the machine code did not
  change. The GX begin-publish memo stays open: it cannot be measured offline, and the game's own vertex
  setters re-dirty Aurora's state on most draws.
- Tests: 658 pass. `translator-kartpad.patch` regenerated (15 files) and checked against a fresh tree.
- Builds (`private/perf/candidates`): `rr-d1` -> `/switch/kartpad-rr-perf.nro`, `base-d1` ->
  `/switch/kartpad-vanilla-test.nro`, `rr-t6` (PGO training) -> `/switch/kartpad-rr-train.nro`; deployed
  2026-11-28 08:49-08:59 UTC, verified by download-back hash. They supersede rr-c1/base-c1/rr-t5 (kept as
  `.nro.previous`). Still on the 2026-10-31 profile; not run on hardware yet.

## Status (2026-11-29): fresh PGO, GPU barriers, GPU timing, item 7

- **PGO retrained (item 4).** Retro Rewind: the owner's rr-t6 session merged 2:1 with r1-rr into
  `private/pgo/s1-rr.profdata`; functions compiled without profile went 2,563 -> 3. Vanilla: two instrumented
  sessions in the patched Eden (`private/pgo/s1-vanilla.profdata`). The owner's first hardware session on the
  s1 builds (stock clocks): races hold 60 with the game thread at 76% mean, 92% peak; frame fence 0 ms, so
  single-player races are still CPU-bound.
- **Renderer work counters** (`switch/deko`, every 30 s): `work per present: render passes (Mpixel targets),
  draws, barriers (left out), uploads, copies`. The same scene gives the same counts on hardware and in Eden.
  Retro Rewind race: 25 passes (8.4 Mpixel), ~135-330 draws, ~75 barrier calls, 4 image copies.
- **Barriers.** Every pass begin/end, upload and copy recorded a full barrier that also invalidated the GPU
  L2. `gpu_barrier_dedupe` (default 1) leaves out a barrier when no GPU work was recorded since the previous
  one in the same list: 47% of race barriers. `gpu_l2_trim` (default 1) moves the L2 invalidation to one full
  barrier at the start of each command list (`list_start_barrier`, ~2-3 per frame): upload, vertex and
  uniform memory is CPU-uncached/GPU-cached and a list runs only after all its CPU writes, readbacks are made
  visible by flushing fences, and new shader code has its own invalidation. Eden does not model the L2, so
  only hardware can show a stale-data bug or the gain; set either key to 0 to compare.
- **GPU timing** (`gpu_timing 1`, off by default): timestamps around every render pass, read back once the
  frame's fence has signalled; `GPU time per frame: frame span, render passes; top passes`. This is what an
  upscaled or 2P session should record next, to find the passes that bind those modes.
- **Item 7, flat indirect-call table: tried and removed.** A 52 MB table over 0x80000000-0x81900000 checked
  first in `InvokeIndirectCpu`/`InvokeIndirectJump`. With it on, the Eden attract demo's game thread used 17.13%
  CPU against 16.35% off (4 alternating runs each, base-g7). Worse, the check itself, even switched off, cost the
  PGO profile of ~1,800 translated functions: the fast path is force-inlined into every indirect call site
  before IR-PGO instrumentation, so each caller's CFG hash changed (`private/emu/tools/pgo_stale_with.py`
  against s1-rr: 1,828 functions without profile with it, 17 without). **Any change to a force-inlined runtime
  helper (abi_bridge.h, ppc_isa_*.h, memory_access.h) can do this; run `pgo_stale_with.py` before keeping it.**
  The same check removed a single-float `psq_l` flat-read change (ppc_isa_quantized.h: ~150 functions) and
  `gx_raw_draw_bulk` (gx_fifo.cpp: `HleFifoWriteGeneral` and `GX_HLE_FIFO_WriteBurst`, both hot, lost their
  profiles). base-g10: 15 functions without profile, all small renderer wrappers changed this round.
- **Eden caveat:** since the Eden build of 2026-11-28 14:03, IMAD.HI shader translation is opt-in
  (`EDEN_KP_IMAD_HI`, left unset) and the player's driver and kart draw flat grey/white in every race, on
  pre-round builds too. Picture checks in this section cover tracks, HUD and menus, not character models.
- **Profiling in Eden works** (the patched Eden's per-thread CPU time; `prof_race_seconds`, `prof_roles`,
  `private/emu/tools/prof_inline.py` for inlined lines and `--callers` for call chains). Vanilla race, 90 s:
  - The GX worker spent **37-40% of its time blocked** on the deko object mutex (`kd::mutex`), first in
    `__wrap_wgpuTextureViewAddRef` from `GXCopyTex`, then (with AddRef lock-free) in `create_copy_bind_group`.
    The frame worker held that mutex while `frame_begin` waited for the GPU fence of the slot it reuses.
    `gpu_fence_prewait` (default 1, `swdk::frame_prewait`) does that wait before the mutex at the entry points
    that open a frame (queue submit, buffer and texture writes, present), on the thread that opens frames;
    `frame_begin` then finds the fence signalled. Eden race: GX worker lock time 40% -> 0%; Eden's frame rate
    does not move because its emulated GPU is the limit there. On hardware it matters wherever the GPU is
    (2P, upscaling): the GX worker keeps decoding the next frame while the GPU works.
    `gpu_addref_nolock` (default 1) also drops the mutex from texture, view and sampler AddRef: the caller
    owns a reference, and Dawn's and the shadow's counts are atomic.
  - Menus (Eden, `prof_menu_seconds`): the GX worker spent 33% in GPU fence waits, 78% of them in
    `QueueWriteTexture` (texture loads, `new_static_texture_2d`): with no frame open an upload opened the frame,
    which waits for the GPU to release the frame slot, while the GX worker held Aurora's renderer mutex, so the
    frame worker's seal waited behind it (13%). `gpu_upload_defer` (default 1): with no frame open the pixels go
    to staging at once and the GPU copy is recorded when the next frame opens (`kd::flush_deferred_uploads`
    from `kd::open`, which every recording path goes through first); not during the synchronous course
    transitions. Menus after: GX worker fence waits ~0%, frame worker lock wait 12.9% -> 0.2%; same pictures.
  - The rest of the GX worker: uniform staging and vertex pushes (memcpy 17%), `handle_draw` 6%,
    `push_offset_indices` 5%. The GX HLE thread is 82% idle in a race.
- **Vanilla profile s2-vanilla** (`private/pgo/s2-vanilla.*`, now `current`): s1-vanilla's two Eden sessions
  (1P race, attract/menus; 2026-11-28 build) merged with two new Eden sessions on an instrumented build of
  tonight's sources (`private/perf/candidates/base-t2/kartpad-train.nro`): a 2P VS race (11 min) and the
  scripted 1P race (21 min); raw files in `private/pgo/base-t2-eden`. Split-screen code paths now have counts,
  and the renderer wrappers changed this round match again: `private/emu/tools/pgo_stale_base.py` reports 1
  function without profile (`main`), against 13 with s1-vanilla. `.extbin`/`.order.ld` are s1-vanilla's.
  Switch back by writing `s1-vanilla` to `private/pgo/current` and `ws/private/pgo/current`.
- **2P race start crash, fixed** (`aurora-main/lib/gfx/efb_ram_copy.cpp`, `10-aurora-graphics.patch`). In Eden
  about half of all 2P VS race starts halted in `RaceCamera::UpdateCamValues` (nw4r `triangular.h:287`: acos of
  NaN; builds back to base-a1). The lens-flare depth probe (4x4 Z24X8, 64 bytes) is read back
  asynchronously and written to guest RAM frames after its copy; across the race-start scene restart the
  probe buffer's memory was reused for the new `RaceCamera`, and a late write put depth bytes (NaN as
  floats: the X byte is 0xff, as Dolphin's encoder also writes) into its second parameter block. Each async
  slot now remembers what it last wrote and writes again only if the guest memory still holds exactly
  that; otherwise it drops the result and the slot. Eden: 6 of 13 race starts halted before, 0 of 13 after
  (base-g6/g6dbg/g7). `efb_async_readback 0` resolves the probe on the lazy path instead. The runtime's
  crash hints now also print f0-f4 and f29-f31 (`system_bridge.cpp`).
- **Not done, on purpose:** the GXBegin vertex publish memo. In enqueue mode Aurora's setters do dirty VCD/VAT on
  every publish (`AuroraVtxDescDiffers` returns true, since the producer cannot read the worker's state), so each
  begin sends ~5 CP register writes, but the GX worker drops writes of unchanged values before decoding them
  (`cp_register_write_unchanged`, first line of `handle_cp`). What is left is ~47 setter calls on the GX HLE thread,
  which is 80-90% idle in single-player and 2P races (Eden profiles).

## Status (2026-11-29, evening): cold shaders at a new course's start

Issue #4's "black screen with music at the start of some Retro Rewind tracks" is in the owner's 11-28 hardware
log: 13.35 s without a present at an RR course start, 38 pipelines queued, each built in 0.4-1.5 s, `[gx_hle]
STALL: guest waiting 11.0 s in sync`. The first frame of a new scene takes its color EFB copies for the first
time, so Aurora treats them as persistent (`GXFrameBuffer.cpp`: not produced consecutively) and the frame
worker waits for every pipeline of those passes (`wait_pipeline_for_persistent_pass`) even with skip-unready
on. A cache-miss pipeline needs Tint on a pipeline worker and then uam, which runs on **one** thread at
priority 0x3B (`switch/deko/shaders.cpp`), so the stall is the sum of the course's new stages.

- **Seed refreshed** (`private/deko-training`, old files kept as `*.before-20261129.*`): the 10-28 seed plus
  Eden's own compiles (`private/deko-training/eden-20261129`: vanilla attract demos, 1P/2P races, RR races).
  DKSH 3258 -> 3427 shaders, 5558 -> 5972 stage records (same compiler id); recipes 4236 -> 4590 (new seed id,
  so consoles merge it again). 2026-11-30: plus the owner's console caches (`private/deko-training/pull-20261130`,
  every RR course played there): 3803 shaders, 7002 stage records, 5453 recipes (seed id 54da1b0ef4e0ebe9),
  20.3 MB of DKSH, ~60% of the 32 MiB code block. Previous files: `*.before-20261130.*`.
  Full RR coverage is not reachable this way: RR has no attract demo (10 min on its title compiled nothing),
  222 retro tracks need per-track menu navigation in Eden (~9 h), and at ~15-25 new shaders a track the seed
  would overflow the code block, which loads every seed shader at boot (`shader_cache.cpp`). That needs lazy
  seed loading first (seed entries start Compiled, `shader_usable` loads them; `NamedShader` copies an
  initialized `DkShader` today).
- **`shader_trace` (default 0)**: `ShaderCompileTrace` wrote the WGSL and three JSON phases to the SD card for
  every cache-miss stage, ~24 file operations a stage since the 11-29 `remove()` fix made its renames succeed
  (before, a failed rename turned it off after the first capture). `shader_trace 1` turns it back on.
- **`uam_any_core` (default 1)**: the compiler role pinned uam to core 2 with pipeline worker #0, whose Tint
  (0x2E) preempts uam (0x3B) there. uam now may run on every worker core (`kartpad_worker_core_mask`); at 0x3B it
  only takes idle time. Eden could not measure it: with the 10-28 seed and Eden's own caches moved aside, the
  scripted vanilla GP race built no pipeline at all (4 runs, `uam_any_core` 1/0), so the hardware log lines
  below decide.
- **Session journal batched**: compiled stages' records reach `sessions/*/stages.bin` with the 5 s batch
  (`save_usage`) instead of an SD write per record on uam's thread; `dksh_local.bin` is still written at once.
- GX worker copies, checked and left alone: in the Eden 2P profile `memcpy` is 37% of the GX worker's busy time,
  65% of it the per-draw uniform block into mapped GPU memory (`shader_info.cpp:770`) and 29% vertex pushes
  (`common.cpp:1562`). Each uniform starts with per-draw `vtxStart` and vertex-array offsets, so blocks never
  repeat; splitting per-draw from per-material data or trimming the 8-light array changes the shaders' GLSL,
  which invalidates the whole shader seed. Eden also overstates memcpy (it runs through the JIT).
- New log lines for the next hardware session: `shader misses: N stages; per stage: Tint X ms, uam wait Y ms`
  (pipeline workers) and `shaders: uam compiled N stages, Z ms each` (the uam thread), every 16.

## Status (2026-11-30): GPU work for 1.5x internal resolution at stock clocks

Goal: the settings menu's Resolution 1.5x (EFB 960x792) at a steady 60 in handheld, GPU at its stock 307 MHz
and memory at 1331 MHz (the owner's 11-30 log). At 1x a Retro Rewind race holds 60 with the frame fence at
0 ms, so the GPU was not the limit there. Eden at 1.5x (runs/gpu1-new): 29 passes on 20.7 Mpixel of
targets, 16 load-op clears (6.4 Mpixel), 5 image copies (5.6 Mpixel) per frame. Before this round the EFB had
no Maxwell compression, so every clear and every draw's colour/depth traffic was full-width DRAM bandwidth.

- **Render-target compression** (`gpu_compression`, `gpu_depth_compression`, default 1; `dk_objects.cpp`):
  `DkImageFlags_HwCompression` on the EFB's colour and depth (Aurora's "Render texture", "Depth texture",
  "Offscreen Color/Depth"). Copy targets stay uncompressed (written once, sampled). SFA-NX, which runs this
  same adapter, measured compression + Z-cull + a 460 MHz clock together at -2.5 to -3 ms of GPU pass time
  at 720p handheld.
- **Copies out of compressed targets are draws** (`backend_commands.cpp` `draw_copy`, `copy_fsh.glsl`): the
  copy engine reads compressed colour slowly (SFA-NX: a 2 ms stall) and compressed depth wrongly. Image ->
  image copies from a compressed source draw texel p + offset into the destination (any offset; copy
  destinations now carry `DkImageFlags_UsageRender`, which does not change a block-linear layout). Image ->
  buffer copies and the depth snapshot first draw into an uncompressed scratch image (`readable_copy`; depth
  becomes R32 float). Anything that still reaches the copy engine with compressed data logs
  `WARNING: ... by the copy engine`. Eden ran every copy through the draw path, with the same picture.
  `copy_fsh.dksh` was compiled by the project's patched uam (`E:\tools\build\uam`, deterministic scheduling)
  and added to `aio-prebuilt/dksh` with its hash; release toolkits need it too.
- **Z-cull** (`gpu_zcull`, default 0): the queue flag, with a zcull invalidation at every pass begin (deko3d
  keeps one zcull context, so culling only uses depth written in the same pass). Off until a hardware A/B:
  SwitchWakerHD saw depth-biased decals lose 4x8 tiles with it.
- **Work line** now counts load-op clears: `N clears (M Mpixel)`.
- Not done: the official 460.8 MHz handheld GPU profile (`apm` 0x92220008, retail, not an overclock; SFA-NX
  ships it as an option) is left out because the goal is stock clocks.
- Builds `rr-gpu1`, `base-gpu1` (`private/perf/candidates`).
- **Hardware, rr-gpu1 at 1.5x** (`private/perf/hw-gpu1-20261130`, stock 307/1331 MHz in races): races at
  30-44 fps, GPU-bound. GPU frame span 13-19 ms (render passes 11.6-15.5 ms): the main scene pass 6-10 ms,
  a second scene pass 2.3-3.6 ms, 11 copy conversions 0.9-1.2 ms, the presentation snapshot 0.26 ms, and
  1.2-3 ms outside passes (copies, present). No copy-engine fallback warnings. With widescreen the 1.5x EFB
  is 1408x792 (1.1 Mpixel), not 960x792.
- **Round 2** (`rr-gpu2`, `base-gpu2`), from an Eden frame trace (`gpu_frame_trace`, runs/gpu2-trace):
  - Aurora snapshotted the **whole EFB** before every converted copy that also clears, 5 a race frame
    (5.6 Mpixel), though render_impl records the conversion right after the pass and before the next pass's
    clear. `gpu_resolve_snapshot` (default 0) skips the snapshot; the conversion samples the EFB itself.
  - Copy conversions (`tex_copy_conv`) load instead of clearing their target: the unblended full-target
    triangle writes every pixel.
  - `gpu_frame_trace N`: one frame in N logs its passes (target, clears, draws) and copies, so the timing's
    "Render pass N" labels can be read. `gpu_timing 2`: one frame in 120 also times every draw (behind full
    barriers, for ranking) and the 30 s report lists the costliest draws (pass, draw number, fragment shader
    hash, vertices, blend/zwrite).
  - Aurora edits are recorded by `builder/regen-runtime-patches.py` (needs GNU `diff` on PATH; GitHub
    Desktop's git has one); it also picked up the tilt-steering settings rows earlier sessions left unrecorded.
- **Round 3** (`rr-gpu4`, `base-gpu4`; Eden 1.5x: same picture, 0 copies and 3 clears a race frame, was 16):
  - `gpu_max_aniso` (default 4): Aurora's `maxTextureAnisotropy` was never set, so it defaulted to 16 and
    GX_ANISO_4 textures were filtered at 16x (GX_ANISO_2 at 8x); the Wii's own maximum is 4x. No sampler in
    an Eden menu/TT run asked for anisotropy, so this guards tracks that do. The first sampler at each
    level is logged (`samplers: first with anisotropy N`).
  - `gpu_light_barriers` (default 0, for the hardware A/B): render pass begin/end barriers become
    `DkBarrier_Fragments` + texture invalidate; copy-engine operations keep full barriers, and the dedupe
    never lets a light barrier stand in for a full one. With `gpu_zcull 1` the pass-end barrier now carries
    the zcull flag too (otherwise each pass begin recorded an extra barrier: 68 a frame instead of 40).
  - `gpu_timing 2`'s per-draw marks use `DkBarrier_Primitives` (a 3D wait-for-idle): full barriers there,
    ~600 a sampled frame outside the ring flow control, hung Eden (the 2348-0006 mechanism on hardware).
  - The direct texture-object getters re-check against a full GX HLE drain every 1024th call after the
    first 256 (was every 64th); no log has ever recorded a mismatch (runtime `gx_texture.cpp`, patch 06).
  - PGO (`pgo_stale_with.py s1-rr`): 41 functions without profile, all small runtime ones (the renderer
    wrappers edited here, input and settings from the tilt work); they come back with the next retrain.
- **Next hardware session** (FTP): deploy rr-gpu4/base-gpu4; run A at 1.5x with `gpu_timing 2` and
  `gpu_frame_trace 3600` (two races, ideally one track); run B adds `gpu_zcull 1` and `gpu_light_barriers 1`
  (relaunch, same track). Read: frame span and per-pass time against the rr-gpu1 session, the time
  outside passes (the copies are gone), the costliest draws, and any zcull artifacts on decals/shadows.
- **Round 4: the fragment shaders** (Aurora `gx/shader.cpp`, patch 09; builds `rr-gpu6`). The seed's 2,319
  fragment shaders average ~300 Maxwell instructions (DKSH code size; native Switch games run 20-80), and
  ~2.8M fragments a 1.5x frame at that cost is ~11 ms at 307 MHz, the measured scene pass. The cause is the
  bit-exact TEV combiner: every stage wraps each input to 8 bits (`tev_overflow`), rounds it to an
  integer, lerps in integers and converts back. A two-stage test shader compiled by the host uam: 106
  instructions exact, 22 as float math (the same with integer registers between stages: 106, so keeping
  registers as integers does not help).
  - Wrap elision (exact): inputs already in [0, 1] skip `tev_overflow` (texture, raster, konst and constant
    inputs, registers a clamping stage wrote last; registers loaded from uniforms keep it). Eden cold
    compile: fragment code -20% on average (mean 2,711 vs 3,392 bytes over the first 520).
  - Fast TEV: a stage with normalized A/B/C, ADD or SUB, scale 1 and clamp is `clamp(d + bias +- mix(a, b,
    c))` in floats, within one step of 1/255 of the exact result. Shaders with a comparison stage stay
    exact (an equality test could flip), and so does the alpha of a shader with an alpha test (cutout
    edges stay where they were).
  - Every changed module gets a new stage key (XXH3 of its WGSL), so the seed's fragment shaders no longer
    match: the new ones come from booting the build in Eden with the boot preload compiling every recipe
    (no course needs driving: recipes are the complete list), then `deko-training.py pack-dksh` of the seed
    and Eden's `dksh_local.bin`. ~25 min in Eden (uam ~0.3-0.5 s a shader, one thread).
  - Done 2026-12-01: Eden's cold boot compiled all 9,535 recipes (1,189 s; 2,119 new fragment shaders, no
    vertex shader changed); first 358 new fragment shaders: code mean 1,842 vs 3,392 bytes (-46%), median
    1,536 vs 3,328. Seed now 8,507 shaders / 39.5 MB / 25,140 stage records (`*.before-20261201.*` kept;
    Eden inputs in `private/deko-training/eden-20261201-gpu6`). With Eden's local cache emptied the build
    compiled nothing and preloaded in 46.6 s, as before. Pictures against rr-gpu4 (runs/pic-gpu4, pic-gpu6):
    the static course select differs by 1-2 steps on 22% of pixels and by nothing above 32; race frames
    95% identical, the rest on moving things (smoke, timer, minimap icon). Builds `rr-gpu6s`, `base-gpu6s`.
- **Hardware, rr-gpu4 at 1.5x** (`private/perf/hw-gpu4-20261201`, stock clocks, `gpu_timing 2`): races 34-38
  presents/s, GPU frame span 14.1-15.6 ms (max 23-24), still GPU-bound. Time outside render passes 0.3 ms
  (rr-gpu1: 1.3 ms: the copies are gone); copy conversions 0.98 ms (1.16). A sampler at anisotropy 4 was
  created on the console, so the 16x default did apply somewhere. Costliest draws (barrier-inflated):
  full-screen blended quads of 1.25 ms each, two or three in the scene pass, and one of 1.27 ms in pass
  10; two big meshes (720 and 924 vertices) at 1.6-2.0 ms; Aurora's copy clears drawn as full-target
  triangles at 0.46 ms each, three a frame; in menus one background quad at 2.73 ms and two at 1.27 ms.
  (A 3,712 s "STALL" in the log is the console sleeping mid-race: the next frame ran on at 39 FPS.)
- **Round 5** (`rr-gpu7`, `base-gpu7` = gpu6 + this): Aurora's copy clears (`clear::render`, patch 10) are
  hardware clears of the rectangle (`kartpad_deko_pass_clear`; deko3d sets `ClearBufferFlags::Scissor`, so
  clears respect the scissor), not a full-target draw writing depth through frag_depth. Eden: 8 of a race
  frame's 11 clears are these; race frames 96.7% identical to rr-gpu6, the rest moving things.
- **Hardware, rr-gpu7 at 1.5x** (`private/perf/hw-gpu7-20261201`, CPU 1020 / GPU 307 / EMC 1331 MHz the whole
  session): **225 of 236 race seconds at >= 58 FPS**, 4.5% of race frames late, 4 seconds below 50 (race
  starts and loads). GPU frame span 8.4-10 ms (rr-gpu4: 14-16), scene pass 3.4-4.8 ms (7.9-8.9), the
  second scene pass 1.7-2.7 ms (3.0). No draw costs more than ~0.85 ms; the full-screen quads went from
  1.25 to 0.43-0.5 ms; no copy-clear draws remain. Menus: most seconds 55-59 FPS (was ~48). The console's
  own recipe database holds 50 recipes the seed lacks (64 stages compiled once at the first boot; preload
  13.3 s).
- **A/B, same build** (`private/perf/hw-gpu7b-20261201`): `gpu_zcull 1` + `gpu_light_barriers 1` gave race GPU
  spans of 9.2-9.5 ms against 8.4-10 ms without, and the scene pass on matching windows read 4.2-4.4 ms
  against 3.4-3.7: no gain, so both stay off. Late race frames 3.5% vs 4.5% is within the noise of
  different track stretches (and `gpu_timing 2`'s sampled frames are themselves late, one in 120).
  perf.cfg on the console is now `gpu_timing 1` only.
## Status (2026-12-07): Eden at Switch speed, PGO refresh

- **Eden Switch-speed mode** (patched Eden `src/core/arm/dynarmic/arm_dynarmic_64.cpp`, `private/emu/eden-kp.patch`):
  `EDEN_KP_CPU_MIPS=N` (or per core `EDEN_KP_CPU_MIPS_C<n>`) turns on dynarmic's instruction counting in
  multicore mode and makes each emulated core run about N guest instructions per microsecond: the JIT
  returns every 25,000 instructions and the core waits for the host clock (idle gaps start a new window,
  debt is capped at 2 ms). Eden runs KartPad's code ~2x faster than a 1020 MHz A57, so CPU-bound frames
  never showed there. `eden-par.ps1 -CpuMips N` / `-CpuMipsCores 'c1=320,c0=650,c2=650'`.
  - Calibration against console logs (`private/emu/tools/stage_summary.py`, ms per drawn frame): race
    profile `c1=320,c0=650,c2=650` gives guest 11.1 (console 9.2-11.8), GX HLE 4.3 (3.8-6.1), GX worker 7.0
    (5.1-6.8), frame worker 2.2 (3.3-4.3). One rate cannot fit every thread: instruction counting
    over-charges high-IPC code (KartPad's native layout code in menus, memcpy, spin loops), so menus need
    `c1=700` (guest 5.5 vs 4.4-4.7). The frame worker stays fast in Eden in both: on the console it writes
    CPU-uncached GPU memory.
  - Eden still overstates syscall costs (wakes, SDL calls): weigh profiles by the console's counts (e.g.
    GX HLE wakes: console ~500-900/s, Eden ~2,400/s).
- **PGO refresh `s2-rr`**: `s1-rr` (console rr-t6 2:1 + r1) merged with two Eden sessions on the training
  build of the current sources (`rr-t8`): menus + Time Trials, and a Grand Prix with 11 CPU racers and the
  kart accelerating (`runs/keys-train-gp.txt`). Functions without profile: 41 -> 1 (`main`).
  Profraw in `private/pgo/rr-t8-eden-{tt,gp}.profraw`.
- `get_present_aspect_ratio` on the Switch uses the per-thread cached window size (Aurora `window.cpp`):
  `SDL_GetWindowSizeInPixels` went through SDL's property table, whose newlib rwlock unlock is a kernel call.
- Menus at stock clocks still run ~48 FPS (frame p50 21 ms with every thread 23-39% busy): the frame-end
  `GXDrawDone` (`func_80219FB0`) serializes guest, GX HLE thread and GX worker, as the October doc found.
  Eden's menu profile (runs/gpu3-menuprof): 88% of the guest's waits are that call. Not changed here.
- **The Eden A/B cannot judge PGO**: the throttle counts instructions, so a better layout or IPC does not show
  (s2-rr vs s1-rr in `runs/ab-rr-gpu8-gp` / `ab-rr-gpu7-gp`: noise). PGO is judged on the console only.
- **Where the menu frame goes (console hw-gpu7b, still open)**: the title/movie seconds run at 21.4 ms a frame
  with every thread idle: guest 16%, GX HLE 23%, GX worker 14%, frame worker 8%. The guest waits ~950 ms/s
  for the GX HLE thread, which is "busy" ~1080 ms/s but spends only ~20 ms/s in its worker syncs. So ~850 ms/s
  of that thread is blocked somewhere that was never counted. It is not the GPU: the span is 9.1 ms a frame
  at 307 MHz, frame-slot fence waits are 0.01 ms, acquire 2.55 ms. It is not EFB readbacks (no synchronous
  readback caller) and not the deko lock (present acquire runs outside it). The suspects left are the
  frame-worker joins: GXCopyDisp's DONE join on the HLE thread, end_frame's DONE join, the drains' SEALED
  join. Eden does not reproduce it: there, done-wait and sealed-wait stay 0 in menus.
- **New counters** (perf_diag `[stages]`, from rr-gpu9): `fw cyc=… seal/begin/prep/enc ms/s` is the frame
  worker's own time per phase. `done-wait` / `sealed-wait ms/s n=` are the producers' waits on its DONE /
  SEALED phases. `gpu-wait ms/s n=` is deko's blocking frame-slot fence waits (memory.cpp `slot_prewait`,
  `frame_begin`). `acquire ms/s presents=` is the swapchain acquire time (device.cpp `frame_present`). The
  next console menu run with `prof_menu_* / prof_roles 195` and `prof_inline.py … 7 --callers` names the
  blocked call.
- **Texture work**:
  - A changed static texture source is hashed once, not twice (`gx.cpp` SourceDigest).
  - A source that changes at every write (movie planes) is hashed twice per nine changes. After two changes
    in a row, 7 writes count as changes unhashed, then one digest, then one compare. This is never stale,
    since a skip only re-decodes.
  - On deko3d, single-level I4/I8 textures upload as R8 and IA4/IA8 as RG8, sampled through a view swizzle
    (`texture_convert.cpp` `compact_intensity_*`, perf.cfg `texture_compact_intensity`, default 1). That is
    2-4x less decode output, upload and GPU memory. Palettes and mipped textures keep RGBA8 (arb_mip_check
    reads RGBA8). I8/IA8 rows are copied with memcpy. Eden menus render the same (runs/prof-menu-gpu9).
- **GX HLE thread, vertex state publish**: each raw-FIFO draw and lyt quad calls GXSetVtxDesc 26 times and
  GXSetVtxAttrFmt up to 21 times (`gx_stream_common.h` PublishAuroraVtxState). Every call asked the
  out-of-line `worker::enqueue_mode()`, then `fifo::in_display_list()`. That was ~8% of the thread's Eden
  menu samples. `enqueue_mode` / `on_worker` are now inline (`gx_worker.hpp`; the flags moved to
  `worker::detail`, constinit). The setters test the already-known "differs" flag before
  `in_display_list()`. This changes the CFG of every caller, so 31 functions went stale against s2-rr
  (`private/perf/pgo-stale-gpu9c.log`).
- **PGO `s3-rr` / `s3-vanilla`** (now `private/pgo/current*`): s2 merged 1:1:1 with two Eden sessions on
  training builds of the final sources. Profraw in `private/pgo/t9-eden`: RR menus + Time Trials and a
  Grand Prix on rr-t9 (eden-par Inst 1, `runs/keys-train-a.txt` / `keys-train-gp.txt`); a vanilla race on
  base-t9b (`run-eden.ps1` with `train-vanilla-keys.txt`) and a 2P race (`run-2p.ps1`). The vanilla race
  must use run-eden (the main install). In eden-par's Inst 1 copy, the 4th A press at the title quit the
  game. s2's .extbin/.order.ld are kept. The build reads profiles only from
  `private/upstream-port/data/ws/private/pgo/` (copy the files there and set its `current*`). Against
  rr-gpu10, only `main` lacks a profile (`private/perf/pgo-stale-gpu10.log`).
- **Eden menu profile rr-gpu10 vs rr-gpu9** (`runs/prof-menu-gpu10b`, same keys, throttle and window;
  the overlapped run `prof-menu-gpu10` doesn't count):
  - Mean 54.1 vs 53.7 fps.
  - GX HLE thread busy 30% vs 43%. `enqueue_mode` is gone; `GXSetVtxDesc` 1.6% vs 2.9%;
    `HleFifoWriteGeneral` 2.6% vs 4.0%.
  - Guest ring waits 12% vs 21%.
  - On the GX worker, `convert_texture` fell from 4.4% to 2.1%, but 56% of the worker's `memcpy` was the
    RawCopy decoder calling libc once per 8-byte tile row. Full rows now copy at a compile-time size
    (`texture_convert.cpp` DecodeTiled).
  - The remaining worker XXH3 is about half `cached_pipeline_state` (already live-stage only) and 40% the
    source digest.
  - Builds: rr-gpu11 / base-gpu11. In the gpu11 Eden menu run (`runs/prof-menu-gpu11`), worker `memcpy`
    fell from 4.2% to 1.8%, texture conversion plus copy from 6.3% to 4.4%, and mean fps rose to 54.5.
    Menus and the race rendered correctly.
- **Menu stall found (hw-gpu11, `private/emu/tools/runs/hw-gpu11-menu`): the GPU started every frame late.**
  - In the 46–52 fps menu seconds the chain is: guest ring wait 930 ms/s → HLE `done-wait` 830 ms/s → frame
    worker `gpu-wait` 940 ms/s (slot fence from two frames back). Meanwhile the GPU timing span was only
    11–13 ms per frame.
  - deko3d's `dkQueueSubmitCommands` only queues work; the GPU sees it at a flush. Nothing flushed after the
    frame worker's encode, so each frame's passes waited for the presenter's `dkQueuePresentImage` at
    `presentAt` (VI boundary + 6.5 ms).
  - Frame time ≈ GPU span + ~8 ms in every phase: 7.0 ms → 60 fps, 10.8 → 50.9, 11.2 → 52.8, 12.8 → 46.6.
    The 1.5x races (8–10 ms) were right at the edge.
  - Fix (rr-gpu12): `__wrap_wgpuQueueSubmit` flushes the queue after the submit. A/B with
    `gpu_submit_kickoff 0`.
  - **Correction (hw-gpu12, 2026-12-08): the "+8 ms" was a unit error.** The GPU timing reports are GPU
    ticks, not ns (`dkTimestampToNs`: ×625/384); every GPU ms logged before rr-gpu14 is 1.63× too small.
    Real spans: menus 12.8 → 20.8 ms (GPU-bound at 307 MHz, which is the 21.4 ms frame), races 9.6 → 15.6,
    title 7.0 → 11.4. The kickoff still helped: hw-gpu12 races are steady 60 after the countdown; menus did
    not move (GPU-bound). rr-gpu14 converts (`timing_read`, `draw_timing_read`) and times the present
    acquire wait and present pass.
- **Round 6: fast TEV for register inputs** (rr-gpu14, `gx/shader.cpp`, patch 09). The hot menu draws
  (hw-gpu7 page 0x69: `fs=c7bd1b57`/`2e35c082` 1.1–1.6 raw ms each, `4a0d597a` ×6) are full-screen
  single-texture layers: stage 0 = `lerp(C0, C1, tex)`. Register inputs were "not normalized", so the stage
  ran the exact integer combiner (ALU-bound at 307 MHz over 1408×792). Of the 12,015 fragment modules
  in Eden's capture, 9,331 still had an exact stage, mostly clamped scale-1 (21,912 ops) and scale-2 (3,550).
  - A clamping ADD/SUB stage is now fast for any inputs and scale: register inputs keep their 8-bit wrap
    (it lands them in [0, 1]), then `clamp((d + bias +- mix(a, b, c)) * scale)` in floats.
  - A non-clamping ADD with D = zero, no bias, scale 1 or ½ cannot leave [0, 1], so it counts as clamping
    (fast, and its register stays normalized, which drops the next stage's wrap).
  - Unchanged: comparison shaders and alpha under an alpha test stay exact.
  - Seed rebuilt from an Eden cold boot (`runs/gpu14-cold`), packed then pruned to the stage keys that boot
    looked up (fragment stage records no session used, and shaders nothing references): 9,788 -> 5,895
    shaders, 39.5 -> 28.2 MB; fragment code mean 2,955 -> 1,730 bytes; Eden warm preload 46.6 -> 37.9 s with
    nothing compiled (`runs/pic-gpu14s`; pictures match rr-gpu7 apart from animation timing).
  - rr-gpu15: registers still holding their uniform value are read pre-wrapped. `shader_info.cpp` uploads
    every loaded register a second time, 8-bit wrapped (`tevprev_w`, `tevreg{n}_w`, after the plain ones),
    and A/B/C inputs reading an unwritten register use that copy: no per-pixel `tev_overflow` of uniforms
    (the menu-layer shaders were still 1,536-1,792 bytes after gpu14, mostly those wraps). Seed rebuilt the
    same way from `runs/gpu15-cold` (2,960 compiles; the uniform block changed the vertex GLSL too, so stale
    vertex records are pruned as well): 5,895 shaders, 12,634 stage records (exactly the recipes' keys),
    26.7 MB; fragment code mean 1,633 bytes. `builder/deko-seed-prune.py SEED_OUT seed local stages.bin`.
    rr-gpu15s / base-gpu15s: Eden boots compile nothing (preload 38 s), pictures match rr-gpu14s apart from
    animation timing (`runs/pic-gpu15s`, `runs/base-gpu15s-check`). Deployed 2026-12-09.
- **Handheld GPU profile** (rr-gpu16, owner's choice 2026-12-09): `perf_switch.cpp` sets Nintendo's 460.8 MHz
  handheld profile (apm `0x92220008`: CPU 1020 / GPU 460.8 / EMC 1331.2, a retail configuration) once, at the
  first clock use. Skipped when the handheld profile is not the default `0x00020003` or the GPU already runs off
  its stock rate (another tool set it); never re-applied, so sys-clk profiles override it; restored at exit;
  docked untouched. `gpu_handheld_460 0` turns it off. The 1 Hz `clk MHz` report shows the result.
- **Open: intermittent Eden device loss at vanilla's title → menu transition** (`runs/base-gpu11-check`,
  second A press, 235 s; base-t9's exit at 242 s is likely the same).
  - Not reproduced in four more runs: `runs/base-gpu11-c0/c1/c0b/c1b`, two each with
    `texture_compact_intensity` 0 and 1.
  - The compact upload path pads rows to 256 bytes, and `format_info` covers R8/RG8. The NEON index copy
    does not alias.
  - Suspect an Eden issue, possibly the unimplemented IMAD.HI shaders, but watch the first console boot of
    gpu11 at the title → menu step.

## Shared setup for the translator items (1, 2, 5, 6)

- Translator source (C#, .NET 8): `<work>/ws/build/wiicompiled-fpscr/translator`, where `<work>` is
  an AIO work folder. Today's is `private/upstream-port/data`.
- SDK: `E:\tools\dotnet-sdk-8`. Build: `dotnet build src/Translator.Cli/Translator.Cli.csproj -c Release`.
  Tests: `dotnet test tests/Translator.Tests` (77 test files). Add a test for every rule you add.
- The repository's copy of translator changes is `switch/patches/translator-upstream.patch`
  (applied by `builder/build-switch.sh` line 204 and `aio/toolkit/make-toolkit.py` line 224). Your
  change is not kept unless that patch is regenerated to include it. Read how commit 8b4721a
  produced it before you regenerate; do not hand-edit the patch.
- To retranslate: delete `<work>/state/translate-base.done`, `translate-retro-rewind.done`,
  `build-base.done`, `build-retro-rewind.done`, then rerun the AIO command in `HANDOFF.md`
  ("First build").
- Never hand-edit translated shards. The scripts below edit copies only to estimate a change.

### Measuring a translator change offline

`private/perf/abi_exp.py` compiles one hot shard (`shard_761772529f5935cadaa1a31d`, holds
`func_80074770` and `func_8006E6F0`) with the build's exact flags and counts instructions:

    aio\out\python\python.exe private\perf\abi_exp.py compile base nopgo
    aio\out\python\python.exe private\perf\abi_exp.py compile A nopgo
    aio\out\python\python.exe private\perf\abi_exp.py compile AB nopgo
    aio\out\python\python.exe private\perf\abi_weight.py private\perf

`A` and `AB` are regex edits that imitate items 1 and 2. They are estimates, not correct code.
Pass `nopgo`: with the profile on, an edited function no longer matches its profile and inlining
changes, which hides the effect. Today's result (154 profiled functions, weighted by `r1-rr.prof`):

| variant | instructions | stores | loads |
|---|---|---|---|
| A | -4.9% | -14.0% | -11.5% |
| A+B | -13.4% | -33.2% | -24.8% |

After a real translator change, compare the retranslated shard the same way (`compile base nopgo`
on the old and the new work tree). Your real result for item 1 should be at or above A's, because
the regex misses write-backs that follow a blank line.

Why stores matter more than their sample share suggests: a Cortex-A57 has one store port, so a run
of 20 stores takes 20 cycles whatever else the core could do.

### What the generated code does today (the evidence)

Across the base shards (29,637 functions) the emitted C++ contains 482,420 `ctx->gpr[N] = ...`
stores, 67,904 `ctx->fpr` stores and 533,310 `ctx->gpr` loads, against 206,459 real guest heap
accesses (`FlatRead32` + `FlatWrite32`). There are about 76,000 call sites.

Of the non-leaf functions, 9,280 have the contract `gpr_read=0xFFFFFFFF gpr_write=0xFFFFFFFF ...
fence=1` (see the `// RECOMP_GUEST_ABI` comment above each function). The cause is in
`Translator.Core/Analysis/GuestAbiContractAnalyzer.cs`: an indirect call sets
`RequiresCompleteContext` (line 173-176) and reads `FullState` (line 316-320), and both spread to
every caller through `boundaryFlags |= callee.BoundaryFlags` (line 166-167). The game is C++ with
virtual calls everywhere, so nearly every function that does real work is treated as "may read and
write every register".

Look at `func_80074770` in
`<work>/ws/private/self-build/translation/build_shards/base_common/shard_5b42b207248e03bb9468d66c.cpp`
(line 39754). Its return block (label `loc_80074C08`) reloads r25-r31 and LR from the guest stack,
then stores r0, r1, r3-r12, r25-r31, cr and ctr to `ctx`: 21 stores. Its contract says only r3 and
r4 are return values (`gpr_return=0x00000018`).

---

## 1. ABI step A: no write-back of dead registers at returns

**Done 2026-11-13; read "What item 1 turned into" above first.** The text below is the original
plan. Where it differs from what was built, the status section is right: the safety analysis is
`Translator.Core/Analysis/GuestReturnWriteBackAnalyzer.cs`, it works per register and not per
function, and it does not follow a callee's own entry reads (varargs prologues and context saves
read every argument register, which marks everything).

**What.** At a return, a translated function stores every dirty register to `CpuContext`. Under
the PowerPC EABI the caller can use only r3, r4 and f1 afterwards (plus r1 and the nonvolatile
registers, which must be unchanged). r0, r5-r12, f0, f2-f13, CTR and XER are dead. The C++ compiler
cannot remove those stores because `ctx` is visible to the caller. The translator can.

**Where.** `Translator.Core/CodeGen/CxxLinearCodeGenerator.RegisterResidency.cs`:

- `AppendExitFlush` (line 639) calls `AppendFlush(sb, pad, ResidencyBoundarySync.Full, leavesFrame: true)`.
- `AppendFlush(..., sync, leavesFrame)` (line 429) emits a store for each dirty register in
  `sync`'s flush masks.
- `ResidencyBoundarySync` (line 508) holds the masks.

**Steps.**

1. Find every caller of `AppendExitFlush`. It serves two kinds of exit: a plain return, and a tail
   dispatch (a jump to another function, which reads r3-r10 as arguments). Only change the plain
   return. Leave tail dispatches and anything that is not an `IrReturn` exactly as they are.
2. Add a "return sync" value of `ResidencyBoundarySync` whose flush masks are: GPR r1, r3, r4,
   r13-r31 (and r2); FPR f1, f14-f31; CR yes; CTR no; XER no. Keep CR in this step. Use it for
   plain returns.
3. Keep the blank-line rule you see at line 434-442: where a store is dropped, emit an empty line,
   so line numbers stay the same.
4. Add the safety analysis, and make it decide per function. A function keeps the old full
   write-back if any of these holds:
   - it is in `modOverridableCallTargets`, or is listed in
     `base_translation_mod_awareness.json` (a Retro Rewind hook patches it or returns into it);
   - it is an LR-continuation target or uses the conservative residency mode (`_conservative`);
   - some call site of it, in the base game or the mod translation, reads one of the dropped
     registers after the call before writing it. Use `GuestStateLivenessAnalyzer.cs` for the
     liveness at each call site. Hand-written assembly helpers do this; compiler-generated code
     does not;
   - it can be reached by an indirect call **and** any indirect call site in the program reads a
     dropped register after the call. Compute this once for the whole program. If you cannot tell
     which functions are indirect targets, treat every function in the dispatch table as one.
5. Print how many functions were trimmed and how many kept the full write-back, and why. Expect the
   kept set to be small (assembly runtime helpers). If it is more than a few hundred, stop and find
   out why before building.
6. Leave the caller side alone. After the call the caller reloads the volatile registers from
   `ctx`; it now reads stale values for the dropped ones, which no code uses, and the compiler
   deletes loads whose value is unused.

**Check.**

- `dotnet test` passes, with a new test: a function that writes r5 and r3 returns with a store for
  r3 and none for r5; the same function listed as mod-overridable keeps both.
- Retranslate. In the new shard, `func_80074770`'s return block stores r1, r3, r4, r25-r31, cr and
  nothing else.
- `abi_exp.py compile base nopgo` on the new tree against the old: weighted instructions down by 4%
  or more.
- Both games boot, a full Grand Prix and the award scene complete, one online race completes.
  Vanilla must be tested too, not only Retro Rewind.
- Run once with perf.cfg `eabi_verify 5` (it checks r1, r2, r13-r31 around indirect calls). It must
  report no violation.

**If something breaks.** A wrong value appears in a caller that read a dropped register. Add that
callee to the kept set through rule 4; do not widen the default.

**Second half of A, optional and separate.** Callers also store r0, r11 and r12 before calls to
`fence=1` callees, because `ResidencyBoundarySync.FromCalleeContract` flushes everything a fenced
callee "may read". No EABI callee reads them. Doing this needs a third state in the dirty tracking
(not flushed, not reloaded, marked dirty after the call), so do it only after the first half is
proven on hardware.

## 2. ABI step B: nonvolatile registers stay in host registers

**What.** Each non-leaf function saves the nonvolatile registers it uses (typically r25-r31) to its
guest stack frame and restores them before returning, as the original code did. Around that, the
caller stores them to `ctx` before the call, the callee loads them from `ctx`, and the callee
stores them to `ctx` again at return. For a function using seven of them this is about 45 host
instructions per call, including byte swaps, and it only moves values that the host compiler
already keeps safe in its own callee-saved registers. `GuestNonvolatilePreservationAnalyzer.cs`
already proves which functions return these registers unchanged, and callers already skip the
reload after such calls. The save, the restore and the `ctx` traffic are still emitted.

**Rule to implement.** For a function `F` and a nonvolatile register `N` where the analyzer proves
that `F` returns `N` with its entry value by saving it to a slot in `F`'s own frame and restoring it
from that slot:

1. Do not emit the save store to the guest stack.
2. Replace each restore load with a copy from a local that holds `N`'s entry value.
3. Do not store `N` to `ctx` before a call unless that call is one after which `N` is reloaded
   (`ReloadGprMask` without `ExemptReloadGprMask`), or the callee is not an EABI function: a mod
   hook, a mod-overridable target, an LR-continuation, or one of `NonEabiNativeTargets`.
4. At return, store `N` to `ctx` only if rule 3 stored it somewhere in `F` (then `ctx` no longer
   holds the entry value and must get it back). If `F` never stored `N`, `ctx->gpr[N]` was never
   touched and nothing is emitted; the entry load is then unused and the compiler deletes it.

**Conditions for `F`.** All exits are plain returns. Not mod-overridable, not hook-patched, not an
LR-continuation target. The save slot is written once, from the entry value, and read only by the
restores. `F` does not call `setjmp`/`longjmp` or `OSLoadContext`. If any condition fails, emit `F`
as today. The two forms can be mixed freely: an old-style callee that loads a stale `ctx->gpr[N]`
only saves and restores that stale value, and no conforming caller reads it.

**Why it is safe.** A conforming caller never reads `ctx->gpr[N]` after a call it proved
preserving; it keeps its own value in a host local, which the host ABI preserves. The frame's
back-chain word and LR slot are still written, so stack walks still work.

**Why it is risky.** `switch/src/*_boundary.h` exist because preserved registers were once found
corrupted around some calls and the first producer was never identified. This change touches the
same mechanism. Do it only after item 1 has run clean on hardware, behind a translator option that
defaults off, and enable it for the 300 hottest functions first (the list is
`private/pgo/r1-rr.order.ld`), then for all.

**Check.** As item 1, plus: `eabi_verify` clean over a full Grand Prix; the `AB` variant's numbers
are the target (weighted instructions -13% against today's tree, stores -30%); course changes,
the award scene, the globe scene, the license menu models and a THP movie all work, since those
are where the boundary guards sit.

## 3. Socket calls off the game thread

**What.** In online races the game thread itself runs `poll` (35.5 samples/s), `sendto` (13.8) and
`recvfrom` (8.2): 57.5 of 750 samples per second, 7.7% of the thread, about 1.3 ms per frame at 60
FPS. Each is a blocking IPC round trip to the system's socket service. By the model above, 1.3 ms
is the difference between 60 and the mid-40s in a heavy stretch.

**Where.** `runtime/src/hle/net/network_socket.cpp` line 475 (`sendto`) and 514-525 (`recvfrom`),
`network_core.cpp` line 328 and 381 (`poll`). `network_deferred.cpp` already runs blocking socket
work on another thread and parks the guest thread; reuse its thread and its queueing. Switch
changes to these files belong in `switch/patches/runtime/08-runtime-net.patch` (regenerate with
`builder/regen-runtime-patches.py`; it needs GNU diff on PATH, see the memory note in `HANDOFF.md`).

**Steps.**

1. For UDP sockets only. Leave TCP and SSL as they are.
2. A network thread (worker cores, never core 1) loops on `poll` over the open UDP sockets with a
   short timeout and reads every ready datagram into a per-socket queue, with its source address.
3. Guest `recvfrom` takes the next datagram from the queue. Empty queue returns what a non-blocking
   socket returns today (`EWOULDBLOCK`); a blocking guest socket falls back to the existing path.
4. Guest `poll` answers "readable" from the queue's state and "writable" as true for UDP, without
   a system call.
5. Guest `sendto` copies the datagram to a send queue and returns its length; the network thread
   sends it. Keep order per socket.
6. Closing a socket drains and frees its queues under the same lock.
7. Put it behind a perf.cfg key, default on, so one line turns it off.

**Check.** A full online race and a room with friends work; the profile's `poll`/`sendto`/
`recvfrom` samples on the guest thread are near zero; latency is not worse (the thread polls at
1 ms or wakes on data). Disconnect and reconnect still work.

## 4. Retrain PGO, and make stale profiles visible

**What.** `private/pgo/r1-rr.profdata` was recorded on 2026-10-31. The translator patch merged on
2026-11-12 changed the shards. The build passes `-Wno-profile-instr-out-of-date -w`, so a function
whose shape changed silently compiles with no profile at all. Measured today on one hot shard: 4
functions dropped, three of them hot (`func_80071160` 8.7 million counts, `func_8006BD60` 4.7
million, `func_8006D640` 2.4 million). Vanilla still uses a sample profile from 2026-10-27.

**Steps.**

1. Count the damage: `aio\out\python\python.exe private\perf\abi_exp.py pgo` prints the mismatches
   for one shard. Extend it to loop over all shards, or add the same two warning flags to one build.
2. Count with `private/perf/pgo_stale.py [WORK]` after a build (15 minutes, all shards). Do not
   try to make the build itself report it: the shards compile with `-w`, and clang then drops the
   mismatch warning even under `-Werror=backend-plugin` (tested).
3. Retrain as `docs/RR-PERFORMANCE-2026-10.md` describes under "Instrumented PGO": build with
   `KARTPAD_PGO_INSTRUMENT=ON`, play races on several tracks and the menus, merge with
   `E:\tools\llvm19\...\llvm-profdata.exe merge -sparse`. Needs the owner and the console.
4. Do the same for vanilla (it has never had an instrumented profile).
5. Retrain again after items 1, 2, 5, 6 land. One training session per batch of translator changes.

**Check.** The mismatch count for the new profile on the build that uses it is 0.

## 5. ABI step D: use AArch64's argument registers

**What.** The translator has a "state-free" form that passes guest registers as real C++ arguments
and never touches `ctx`. `CxxLinearCodeGenerator.StateFreeAbi.cs` line 139-140 allows it only for
at most 4 inputs and 2 outputs. The comment at line 162 gives the reason: Windows x64 has four
argument registers. AArch64 has eight integer and eight floating-point argument registers and
returns two integers in registers.

**Steps.**

1. Make the budget a target property. For the Switch build: up to 8 integer inputs (count `ctx`
   itself if the form passes it), up to 8 FPR inputs, outputs unchanged at 2. Keep 4/2 for other
   targets. Find how the translator is told the target; if nothing tells it, add a CLI option and
   pass it from `builder/translate-profile.py` and `aio/pipeline/kpnx_aio.py`.
2. Print how many functions qualify before and after. Today 3,689 call sites use the form.
3. Do not use `__regcall` or `preserve_none`; the comment at line 142 records a crash from that.

**Check.** Tests pass; the count rises; `abi_exp.py` on the new tree shows fewer `ctx` stores; a
Grand Prix runs.

## 6. ABI step C: skip the return-address store

**What.** Every call site emits `ctx->lr = 0x8xxxxxxx;` (52,626 of them: two instructions to build
the constant and a store). The callee copies it to its guest frame and back at return. Almost no
callee looks at the value.

**Rule.** Skip the store at a direct call when the callee only saves and restores LR. Keep it when
the callee or anything it can reach by tail jump reads LR for another purpose, when the callee is
mod-overridable or an LR-continuation target (Retro Rewind hooks return to LR + N;
`builder/fix-rr-lr-skip-calls.py` depends on `ctx->lr`), at every indirect call, and at every call
to a native. In the callee, the save and restore of LR through the guest frame can go when no call
site needs it, by the same reasoning as item 2.

Do this last among the translator items. It interacts with the Retro Rewind hook handling that
caused the Grand Prix end crash in October.

## 7. Flat table for indirect calls

**What.** Each virtual call runs about 20 instructions before the branch: a thread-local read, a
multiply hash, a multiply-add to index a 24-byte entry, a compare, a second load, a second
thread-local read and compare (`InvokeIndirectCpu`, `runtime/include/abi_bridge.h` line 946; memo
at line 382-423). There are about 11,600 such sites. The memo probe is ~1.8% of translated samples.

**Steps.**

1. Add a table of `void (*)(CpuContext*)`, one entry per 4 guest code bytes, for
   0x80000000-0x81900000 (base code, `StaticR.rel`, Retro Rewind's `Code.pul`): 52 MB. The heap has
   about 1 GB unused. Fill an entry where today's code would set a memo `fastEntry`, and nowhere
   else. Leave every other entry null.
2. Fast path: `index = (target - 0x80000000) >> 2`; if in range and the entry is not null and the
   current context check passes, call it. Otherwise call `InvokeIndirectCpuSlow` unchanged.
3. Clear or never fill the table while `FastEntriesAllowed` is false (the indirect profiler and
   `eabi_verify` rely on every call reaching the slow path).
4. Keep `g_indirectRawDispatchMemo` for the slow path's own use.

**Check.** Disassemble a `bctrl` site: no `mul`, no `umaddl`, one table load. The indirect-call
profiler and `eabi_verify` still see calls when switched on.

---

## Rules that still apply

From `HANDOFF.md`: no Nintendo code or translated output in git; never hand-edit generated code;
never `PPC_NATIVE_OVERRIDE` an indirect-dispatch target; do not remove the boundary guards; do not
commit unless the owner asks, and never add an AI co-author line. One race cannot show a change of
a few percent: judge by the offline instruction counts above and by game-thread samples per logic
tick (`$env:TEMP\tickcost.py` in the October notes), not by FPS in a single race.
