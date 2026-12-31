# perf.cfg keys

`sdmc:/switch/kartpad/perf.cfg` holds one `key value` per line (decimal or `0x` hex, `#`
comments) and is read once at startup. Without the file every key has its default.

- **opt**: an optimization switch. The runtime log shows each as `[opt] key=value (source)`.
  `opt_safe 1` turns every opt off except those the file sets explicitly.
- **setting**: a plain value.
- `profile tuned|legacy` (default `tuned`) selects the thread placement; `legacy` is the old
  placement, kept for A/B runs. Placement keys are documented at the top of
  `switch/src/perf_switch.cpp`.

92 keys.

| Key | Kind | Default | Read in |
|---|---|---|---|
| `audio_capture_s` | opt | `0` | `build/wiicompiled-fpscr/runtime/src/audio_backend.cpp:156` |
| `ax_accel_fast` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/audio/ax_internal.h:531` |
| `ax_bulk` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/audio/ax_mix.cpp` (`ResampleVoiceBulk`): decode and resample voices in blocks; 2 = compare with the old path |
| `ax_idle_pb_skip` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/audio/ax_mix.cpp:708` |
| `ax_mix_guest_help` | opt | `0` | `build/wiicompiled-fpscr/runtime/src/hle/audio/ax_mix.cpp:790` |
| `ax_mix_split` | opt | `hostedTicks ? 0 : 1` | `build/wiicompiled-fpscr/runtime/src/hle/audio/ax_mix.cpp:785` |
| `ax_tick_yield_busy` | opt | `0` | `build/wiicompiled-fpscr/runtime/src/hle/audio/audio.cpp:53` |
| `bg_compile` | setting | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/pipeline_cache.cpp:1717` |
| `blob_cache_lazy` | setting | `1` | `build/wiicompiled-fpscr/aurora-main/lib/webgpu/gpu_cache_switch.cpp:56` |
| `boot_dump_guestmap` | opt | `kartpad_opt("dump_guestmap", 0)` | `switch/src/runtime/guest_flat_memory_switch.cpp:430` |
| `boot_dump_memmap` | opt | `kartpad_opt("dump_memmap", 0)` | `switch/src/main_switch.cpp:498` |
| `boot_preload` | setting | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/pipeline_cache.cpp:1373` |
| `compile_workers` | setting | `tuned ? 2 : 0` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/pipeline_cache.cpp:1462` |
| `dsta_skip` | opt | `0` | `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp:2209`, `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp:2329` |
| `dump_guestmap` | opt | `0` | `switch/src/runtime/guest_flat_memory_switch.cpp:430` |
| `dump_memmap` | opt | `0` | `switch/src/main_switch.cpp:498` |
| `dvd_handle_cache` | opt | `1` | `build/wiicompiled-fpscr/runtime/include/hle/dvd_contract.h:365` |
| `dvd_readahead` | opt | `1` | `build/wiicompiled-fpscr/runtime/include/hle/dvd_contract.h:437` |
| `efb_async_readback` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/efb_ram_copy.cpp:220` |
| `flat_align` | opt | `1` | `switch/src/runtime/guest_flat_memory_switch.cpp:162` |
| `flat_tlb_probe` | opt | `0` | `switch/src/runtime/guest_flat_memory_switch.cpp:265` |
| `gfx_overlap_encode` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/aurora.cpp:1647` |
| `gpu_barrier_dedupe` | opt | `1` | `switch/deko/backend_commands.cpp:429` |
| `gpu_compression` | opt | `1` | `switch/deko/aurora/dk_objects.cpp:85` |
| `gpu_copy_sync` | opt | `0` | `switch/deko/backend_commands.cpp:260` |
| `gpu_depth_compression` | opt | `1` | `switch/deko/aurora/dk_objects.cpp:86` |
| `gpu_fence_prewait` | opt | `1` | `switch/deko/device.cpp:358` |
| `gpu_frame_trace` | opt | `0` | `switch/deko/backend_commands.cpp` (`trace_frame`) |
| `gpu_guard` | opt | `0` | `switch/deko/backend_commands.cpp` (`synchronous_operation`): 1 = the 5 ms course-transition GPU guard poll on every GPU operation (diagnostic) |
| `gpu_guard_until_race` | opt | `0` | `switch/src/transition_guard.cpp:90` |
| `gpu_handheld_460` | setting | `1` | `switch/src/perf_switch.cpp:332` |
| `gpu_l2_trim` | opt | `1` | `switch/deko/backend_commands.cpp:421`, `switch/deko/backend_commands.cpp:453` |
| `gpu_light_barriers` | opt | `0` | `switch/deko/backend_commands.cpp` (`barrier`) |
| `gpu_max_aniso` | setting | `4` | `build/wiicompiled-fpscr/runtime/src/main.cpp` |
| `gpu_resolve_snapshot` | opt | `0` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/common.cpp` |
| `gpu_skip_empty_passes` | opt | `1` | `switch/deko/backend_commands.cpp` (render pass End): a pass with no draw and no clear is skipped at replay, with its barrier |
| `gpu_steady_v9` | opt | `0` | `switch/deko/backend_commands.cpp:230` |
| `gpu_submit_kickoff` | opt | `1` | `switch/deko/backend_commands.cpp:1383` |
| `gpu_timing` | opt | `0` | `switch/deko/backend_commands.cpp:525` |
| `gpu_upload_defer` | opt | `1` | `switch/deko/backend_commands.cpp:1578` |
| `gpu_zcull` | opt | `0` | `switch/deko/device.cpp:704` |
| `guest_mask` | setting | `0x2` | `switch/src/perf_switch.cpp:192` |
| `gx_array_cache` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp` (`upload_array`): reuse an indexed vertex array uploaded earlier in the frame while its guest bytes are unwritten; 2 = also across GXInvalidateVtxCache |
| `gx_cfg_check` | opt | `0` | `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp:2252`: 1 = compare every reused pipeline state with a freshly decoded one |
| `gx_diag` | opt | `0` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_copy.cpp:169`, `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_dl.cpp:245`, `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_pixel.cpp:85` … |
| `gx_dl_reuse` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp:2661`: reuse a display list's uploaded vertices and draws |
| `gx_hle_drawdone_wait` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_stubs.cpp:67` |
| `gx_hle_frames` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_hle_thread.cpp:470` |
| `gx_hle_thread` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_hle_thread.cpp:466` |
| `gx_keep` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp:484`: keep arrays and display-list vertices on the GPU across frames |
| `gx_merge_run` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp` (`merge_draw_run`): append runs of same-opcode draw commands to the merged draw in batches |
| `gx_thread` | opt | `1` | `switch/src/main_switch.cpp:467`, `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_stubs.cpp:61` |
| `gxh_drawdone_defer` | opt | `0` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_stubs.cpp:68` |
| `gxh_publish_batch` | opt | `32` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_hle_thread.cpp:474` |
| `gxh_retire_batch` | opt | `32` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_hle_thread.cpp:340` |
| `gxh_tex_getter_direct` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/gx/gx_texture.cpp:732` |
| `gxw_abort_foreign` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/gx_worker.cpp:302` |
| `gxw_batch_kb` | opt | `32` | `build/wiicompiled-fpscr/aurora-main/lib/gx/gx_worker.cpp:451` |
| `gxw_levent` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/gx_worker.cpp:456` |
| `gxw_owned_batches` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/fifo.cpp:113` |
| `mix_prio` | setting | `0x2C` | `switch/src/perf_switch.cpp:517` |
| `monolithic_cache` | setting | `1` | `build/wiicompiled-fpscr/aurora-main/lib/webgpu/gpu.cpp:752` |
| `mp_60fps` | opt | `1` RR / `0` vanilla | `build/wiicompiled-fpscr/runtime/src/hle/vi.cpp` (`SetMultiFrame_HLE_8051af84`): 1 = 3-4 player races at 60 fps (game default 30); RR's logic catches up below 60, vanilla would slow down |
| `native_mtx_concat` | opt | `1` | `switch/src/native_matrix.cpp:29` |
| `native_mtx_vec` | opt | `1` | `switch/src/native_matrix.cpp:29` |
| `net_trace` | setting | `0` | `build/wiicompiled-fpscr/runtime/src/hle/net/network_core.cpp:124` |
| `opt_safe` | setting | `0` | `switch/src/perf_switch.cpp:493` |
| `port_menu` | setting | `0` | `build/wiicompiled-fpscr/runtime/src/settings_overlay.cpp:1661` |
| `prewarm_max` | setting | `-1` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/pipeline_cache.cpp:1560`, `build/wiicompiled-fpscr/aurora-main/lib/gfx/pipeline_cache.cpp:1564` |
| `prof_hz` | setting | `750` | `switch/src/prof_switch.cpp:311` |
| `prof_menu_seconds` | setting | `kDefaultMenuSeconds` | `switch/src/prof_switch.cpp:304` |
| `prof_menu_start` | setting | `20` | `switch/src/prof_switch.cpp:306` |
| `prof_race_every` | setting | `kDefaultRaceEvery` | `switch/src/prof_switch.cpp:392` |
| `prof_race_seconds` | setting | `0` | `switch/src/prof_switch.cpp:389` |
| `prof_race_start` | setting | `kDefaultRaceStart` | `switch/src/prof_switch.cpp:390` |
| `prof_roles` | setting | `192` | `switch/src/prof_switch.cpp:320` |
| `sdl_fast_param_checks` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/main.cpp:1306` |
| `shader_log_verbose` | setting | `0` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/pipeline_cache.cpp:1211` |
| `shader_trace` | opt | `0` | `switch/deko/shader_compile_trace.h:24` |
| `snd_core` | setting | `-1` | `switch/src/perf_switch.cpp:569` |
| `snd_heap_watch` | opt | `0` | `build/wiicompiled-fpscr/runtime/src/hle/os/os_host_thread.cpp:685` |
| `snd_host_parallel` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/os/os_host_thread.cpp:684` |
| `snd_host_thread` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/audio/ax_mix.cpp:774`, `build/wiicompiled-fpscr/runtime/src/hle/os/os_host_thread.cpp:653` |
| `snd_host_ticks` | opt | `1` | `build/wiicompiled-fpscr/runtime/src/hle/audio/ax_mix.cpp:774`, `build/wiicompiled-fpscr/runtime/src/hle/os/os_host_thread.cpp:664` |
| `snd_pin` | setting | `1` | `switch/src/perf_switch.cpp:572` |
| `snd_prio` | setting | `0x28` | `switch/src/perf_switch.cpp:527` |
| `texture_cmpr_bc1` | setting | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/texture_convert.cpp:686` |
| `texture_compact_intensity` | setting | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gfx/texture_convert.cpp:699` |
| `thp_drawdone_skip` | opt | `1` | `switch/src/thp_video_hle.cpp:40` |
| `uam_any_core` | opt | `1` | `switch/deko/shaders.cpp:181` |
| `worker_mask` | setting | `0` | `switch/src/perf_switch.cpp:199` |
| `ztex_skip` | opt | `1` | `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp:2208`, `build/wiicompiled-fpscr/aurora-main/lib/gx/command_processor.cpp:2328` |
