# Patches to upstream sources

The port builds pinned upstream trees with these changes. They are applied in this order, and
each step is idempotent: an already patched tree is detected and left alone.

| Order | Patch | Applied to | By |
|---:|---|---|---|
| 1 | `wiicompiled-switch-complete.patch` | WiiCompiled runtime + Aurora, when staging `build/wiicompiled-fpscr` | `builder/stage-runtime.py` |
| 2 | `wiicompiled-switch-runtime.patch` | staged runtime: libnx fibers, guest memory, entry point | `build-fullapp.sh patch` |
| 3 | `wiicompiled-switch-fullapp.patch` | staged runtime: Switch build arms, SD paths, NAND/DVD roots | `build-fullapp.sh patch` |
| 4 | `wiicompiled-switch-input.patch` | staged runtime: Classic Controller HLE over libnx HID | `build-fullapp.sh patch` |
| 5 | `runtime/` (see `runtime/series`) | staged runtime + Aurora: everything KartPad changed since 2026-09-23 | `build-fullapp.sh patch` |
| 6 | `translator-upstream.patch` | staged translator: changes ported from upstream WiiCompiled (dirty-register write-back, conditional linked branches) | `build-switch.sh`; `make-toolkit.py` applies it to a release's translator that lacks it and rebuilds Translator.Cli (.NET 8 SDK) |
| 7 | `translator-kartpad.patch` | staged translator, after patch 6: KartPad's own changes: returns skip the write-back of volatile registers no caller reads; r14-r31 a callee preserves and never uses are not published before the call, and a preserving return skips the write-back of what it never published; a direct call skips publishing the volatile registers and CR/CTR the callee never reads and the caller does not read afterwards (`GuestVolatileUseAnalyzer`; `crclr` and `mfcr` + `rlwinm` bit extraction count only the CR fields they really read); what code reads after an indirect call is kept only by functions whose address the image or code holds (`GuestAddressTaken`); state-free calls take up to 8 register inputs (AArch64 x0-x7, was 4); `ps_mr` is a pure helper. Diff against the translator with patch 6 applied. Off switches when translating: `KARTPAD_RETURN_TRIM=0`, `KARTPAD_NV_FLUSH_ELISION=0`, `KARTPAD_VOLATILE_FLUSH_ELISION=0`, `KARTPAD_STATE_FREE_INPUTS=4`, `KARTPAD_ADDRESS_TAKEN=0` | as patch 6 |
| - | `dawn-switch-complete.patch`, `dawn-abseil-switch.patch` | Dawn and its abseil, for the Switch Dawn Null build | `build-graphics.sh` |
| - | `sdl-switch-external-graphics.patch` | SDL3: the window is drawn by the game renderer; no EGL/GLES | `build-graphics.sh` |
| - | `sdl-switch-audio-queue.patch` | SDL3: AUDOUT double buffering and buffer ownership | `build-graphics.sh` |

`builder/integrate-deko.py` then connects the native deko3d renderer (`switch/deko`) to the
staged Aurora during `build-fullapp.sh configure`.

## runtime/

One patch per subsystem: platform, CPU semantics, OS and scheduling, storage, audio, GX HLE,
input, network, Aurora GX, Aurora graphics and caches, Aurora input. Each file is in exactly one
patch. They are diffs against the 2026-09-23 staged baseline (after patches 1-4), so they can
be reviewed one subsystem at a time.

The staged tree is the working copy. After changing it:

```bash
python3 builder/regen-runtime-patches.py          # rewrite runtime/*.patch and series
python3 builder/tests/check-perf-patch-replay.py  # baseline + series == staged tree
```

A new file must be added to a group in `regen-runtime-patches.py`; the script refuses files that
belong to no group.
