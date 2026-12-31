---
title: Performance optimization plan
sidebar_label: Performance optimization plan
---

# Performance optimization plan: fix/amberlith-and-oot-rendering

Source: code review on 2026-11-30 of the 44 commits on `fix/amberlith-and-oot-rendering` that are not on `nx2-experimental`.
Three reviewers each covered one area: NVN/VTX-HLE, shader recompiler and pipelines, and core video_core/Vulkan.
The impact ratings below come from the initial review. Tier 1 measurements are recorded after the checklist.

- **Verified:** I read the code and confirmed the finding.
- **Reported:** a reviewer found it, but I have not re-checked it.

Desktop defaults to GPU accuracy **High** (`src/common/settings.h:585`). So every `Settings::IsGPULevelHigh()` branch applies to desktop users by default.

## Tier 1: cheap, low risk, large expected gain

- [x] **Viewport depth range in every graphics pipeline key.**
  - Where:
    - `fixed_pipeline_state.cpp:317-328`, dirty-tracked at `:157` (from `a6e78383ad`).
    - Copied into `RuntimeInfo` at `vk_pipeline_cache.cpp:379` and serialized at `stage_cache.cpp:472`.
  - Problem: only `EmitSetFragDepth` (`emit_spirv_context_get_set.cpp:548`) uses the range. Yet every distinct non-[0,1] range rebuilds the fragment SPIR-V and the pipeline, even for shaders that never write depth.
  - Fix: zero the field unless the fragment program writes depth (`info.stores_frag_depth`). The stage hashes are refreshed just before `state.Refresh`, around `vk_pipeline_cache.cpp:1101`.
  - Better fix: pass min/max as a push constant, or use `VK_EXT_depth_clamp_control` dynamic state where it is available.
  - The shader header identifies fragment depth writers. Other pipeline keys omit the range, including when reading existing cache records.
- [ ] **Alpha-test reference is not rounded at High accuracy.**
  - Where: `fixed_pipeline_state.cpp:388`.
  - Problem: this reintroduces one pipeline per frame of each alpha-tested fade. The deleted comment put that at about 84% of one title's runtime pipelines.
  - Preserve the full reference as a push constant. The fragment shader compares its floating-point alpha before render-target conversion, so 1/255 rounding can change which fragments pass even for an 8-bit target.
  - Related: `BlitImageHelper::DrawTexture` (`blit_image.cpp:859`) also keys on the raw `alpha_reference`.
  - Deferred pending the push-constant change.
- [x] **VRAM budget queried on every bindless draw.**
  - Where: `nvn_bindless.cpp:714-724`.
  - Problem: each call costs 2× `vkGetPhysicalDeviceMemoryProperties2` and 3× `vmaGetHeapBudgets`. These run before the `prime_count`/`prime_bytes` early return. While priming is paused at the VRAM budget (8 GB AMD), they run on every bindless draw indefinitely.
  - Fix:
    - Move the sub-budget early return ahead of the queries.
    - Cache budget and usage per `flight.seq`.
    - While paused, skip the queries until the next submission.
  - Priming samples memory lazily once per submission. It accounts for subsequent cache growth and planned uploads using the cached sample.
- [x] **`getenv` per instruction.**
  - Where: `ampere/instruction.h:53` (`LowerExtended()`), called twice per ULDC (`control_flow.cpp:185`, `:189`, `:1249`, `:1305`). `ResolveTensorMode` is called per HMMA (`control_flow.cpp:1015`, `translate/impl/tensor.cpp:17`).
  - Analysis reads `LowerExtended` once per program. Tensor validation and translation share the cached environment override.

### Tier 1 measurements

- **OoT in Fast mode.** The same uncapped Kokiri Forest scene averaged 47.8 FPS over 1,200 steady frames in each build (20.915 ms before and 20.923 ms after). Both runs queued 1,004 pipelines from the same warm cache at startup. Neither logged a runtime graphics pipeline build over 2 ms.
- **Mario Kart World in Fast mode with VTX-HLE.** The warm baseline held about 60 FPS in the course sequence. The updated build hit repeated five-second NVN event timeouts, including on a retry that loaded 752 cached pipelines. The runs did not provide comparable frame-time or pipeline-count measurements. Neither reached bindless texture priming, so this route did not measure the effect of caching VRAM queries.
- **Accuracy.** Amberlith 1.2.0 in Accurate mode matched all 868 prior results (854 passes and the same 14 failures). All 111 Ampere and memory-tracker tests and all four targeted Vulkan Amberlith and NVN bindless tests passed.

## Tier 2: review of accuracy trade-offs from `e723c9fa05`

- [x] **Drop hot-page tracking for emulated GPU buffers.**
  - The earlier 1.2 ms/frame estimate included once-per-frame upload reuse, which can miss CPU writes between draws. Uploading on every use preserves those writes and incurs extra copies.
  - In OoT at High accuracy with the emulated Vulkan GPU and the speed limit disabled, the last 600 gameplay frames averaged 33.54 ms (29.8 FPS) with normal tracking and 55.81 ms (17.9 FPS) with hot pages. Both runs started without compatible disk pipelines. Frame captures confirmed the same Kokiri Forest scene.
  - A separate emulated GPU test reported a drop from about 52 FPS to 30 FPS or lower with hot pages enabled. Removed the experiment, including its switch. Uploads restore normal tracking even for repeatedly written pages.
- [ ] **Keep synchronous readback for GPU-modified textures at High accuracy.**
  - `texture_cache.h` waits when it finds a downloadable GPU-modified image. Compute writes, DMA, and aliases can leave such images dirty without binding them as render targets.
  - `forced_flushed` is a policy flag. It can be set before a download completes and can outlive a later write. `BindRenderTarget` queues preemptive downloads on binding changes, so testing the current bindings cannot establish that guest memory contains the latest contents.
  - A safe asynchronous path needs to prove that the relevant image generation has been copied back, including every overlapping image that contributes bytes to the read.
- [ ] **Defer GPU-side comparison of pending reports.**
  - `HostConditionalRenderingCompareValues` waits for pending host reports and synchronizes buffer-cache writes before Maxwell's CPU comparison. A pending report may have no corresponding buffer-cache dirty range.
  - The existing Vulkan resolve shader compares two 64-bit operands at offsets 0 and 16 of one buffer and emits a 32-bit predicate. The query lookup maps the operands separately. The GPU path needs proven mappings and report widths, ordered writes from both caches, and valid storage for the predicate. Report rewrites, invalidated reports, short reports, and drivers that skip GPU report publication also need coverage before replacing the fallback.

## Splatoon Raiders present pacing

On the emulated GPU, Splatoon Raiders waits for the current frame at present by default. The game reuses semaphore acquire packets and frame data that suspended GPU channels can still need. GPU splitting stays enabled; `--set EDEN_NX2_FRAMES_AHEAD=1` overrides the title default for testing.

On a GeForce RTX 4060 Laptop GPU, the first Frye tutorial dialogue averaged 14.29 FPS with synchronous Vulkan presentation and 14.24 FPS with async presentation over matched 18-second windows. GPU utilization was 99–100%, and both captures retained the corrected lighting. The presentation worker did not improve steady performance in this scene.

A Vulkan timestamp capture in the same scene measured 63.45 ms in 180 copies of a 6400×6400 image, out of 67.42 ms for the frame. The 180 render passes of that size totaled 0.43 ms.

At 1× resolution, Vulkan can refresh a feedback snapshot of a large single-level, single-layer color attachment using the bounding rectangle of consecutive scissored writes. The texture cache uses a full copy whenever it cannot verify that the rest of the snapshot is current.

Draws with every color channel masked off do not modify their color attachments. The texture cache preserves the corresponding image generation and reuses an unchanged feedback snapshot, while clears and actual color writes still invalidate or update it. In a later raid on an RTX 4060 Laptop GPU, a saved-scene comparison at 1× and Fast GPU accuracy improved from 31.2 ms per frame to 16.6–19.2 ms over warmed-up 300-frame samples. A short movement and screenshot check passed; this does not establish performance or visual correctness throughout the raid.

The opening raid transition writes to a 6400×6400 atlas twice between feedback reads. Tracking both writes let 8,191 of the first 8,192 snapshots in the diagnostic run use a partial copy. On the same 1× Mailbox route, the largest frame interval during the atlas burst fell from 2.14 s to 0.25–0.50 s across two runs with the fix. Earlier loading stalls are separate.

Vulkan gives Raiders' 6400×6400 single-level `R16_FLOAT` ink mask full backing even when its guest allocation is sparse. This keeps painted grass visible after the shot's splash clears. The mask has about 78 MiB of texel data before allocation padding; other textures keep their usual backing policy.

With that change, the matched 18-second tutorial window reached 19.74 FPS, up 38% from 14.29 FPS. Median GPU utilization fell from 100% to 39%. The screenshot retained the corrected lighting (mean luma 0.6586 in both runs), and the logs recorded no frame-ahead presents or fence timeouts. This benchmark covers the opening tutorial.

The remaining ~20 FPS plateau in the hidden Wayland test was host presentation backpressure. Changing only Vulkan VSync to **Mailbox** on the same Wayland backend raised the matched 18-second window to **60.02 FPS**. The emulator's 100% speed limit, 1× resolution, emulated GPU, and current-frame fence stayed in effect. The Mailbox screenshot retained the corrected lighting (mean luma 0.6598). X11 with Immediate presentation also held 59.95 FPS.

The per-game recommended settings for Splatoon Raiders offer **VSync: Mailbox**. Apply it in the recommended-settings dialog or set it in the game's graphics properties. Mailbox keeps synchronized presentation and falls back to FIFO on surfaces that do not support it. The recommendation does not change resolution, GPU accuracy, or frame generation. These measurements cover the opening tutorial on an RTX 4060 Laptop GPU running Linux; later raids were not measured.

## Splatoon Raiders one-time level bakes

Raiders renders lighting probes and other level data with depth-tested draws into color targets that have no earlier output, then samples the result for the rest of the level. With asynchronous shaders and a cold pipeline cache, those first draws were skipped while their pipelines translated. The bake kept recycled allocation contents, and the scene stayed blown out and tinted (reported as a discoloration after entering a raid, with ink unusable until the level was re-entered).

Vulkan now waits for a Raiders draw into such a target instead of skipping or deferring it (`PipelineCache::OneTimeColorDraw`), including when another draw already queued the translation. The check covers every active color attachment, including attachments mapped to a slot other than zero. Background disk-cache replay follows the same rule: when a required pipeline is still building there, the draw builds it on the runtime path rather than being skipped. This can temporarily duplicate pipeline compilation and make a level entry take longer.

The entry to Alphreydo Buried Ruins sublevel 1 at 1× reproduced the fault with a fresh `XDG_CACHE_HOME`: the first gameplay frame was white and magenta instead of the dark green ruins. Disabling asynchronous shaders (zero skipped draws) rendered it normally, and the final build rendered the same cold entry normally. The other raids were not re-timed.

## OoT at 60 FPS on the emulated GPU

The uncapped Fast-mode Kokiri Forest run at 1× resolution averaged **21.09 ms (47.4 FPS)** over 900 steady frames on a Ryzen 7 9800X3D and RTX 4070 SUPER. It used the emulated Vulkan GPU, Default fence behavior, and no frame generation. The median of the one-second present p90s was 23.07 ms. Reaching a 16.67 ms average requires saving **4.42 ms per frame**. Stable 60 FPS also requires reducing the tail.

The back thread used **18.18 ms of CPU time per frame** and the front used 12.29 ms. Front and back overlap. The present fence returned as soon as the back thread completed the last list. The graphics card reported 57% median device-wide utilization (54–60% in the selected window). Both runs queued 1,040 disk pipelines at startup and the steady windows contained no slow runtime builds. These measurements put emulated GPU command processing on the critical path in this scene.

The detailed runs with `--set EDEN_NX2_GPU_PROFILE=1` and `--set EDEN_NX2_SAMPLER=1` averaged 36.86 ms. The timers materially changed throughput. Use their counts and zone rankings as leads and collect benchmark times with both disabled. The back profile processed about 4.5 million ring entries and 106,000 draws per second. Its largest named zones were ring replay and engine methods. Buffer setup, handle reads and image-view resolution also accounted for substantial time. The front spent much of its wall time waiting at semaphore acquires, which overlaps the back's work.

1. **Start with command replay.** Instrument ring batches and method IDs with per-window counters. `GpuSplit::BackLoop` decodes commands and checks for pending waits and hooks between entries. Extend existing ordered state and constant-buffer batching to cover a frequent sequence identified by the counters. Preserve draw begin/end, shadow registers, upload offsets, and the publication points used by fences and semaphore waits. Compare the same guest command stream in verification mode before using the fast path.
2. **Measure draw preparation.** Count which geometry bindings, uniform uploads, and texture handle groups repeat across draws. `GraphicsPipeline::ConfigureImpl` already reuses descriptor payloads after preparing them. The opportunity is to avoid repeated preparation when the inputs are provably current. Track mapping and write generations, preserve per-draw side effects, and cover same-frame CPU and GPU writes before reusing a result.
3. **Check the remaining synchronization and GPU cost.** Break down why `Puller` still drains the back for semaphore acquires. Extend the existing writer proofs only for cases those counters show are common. The current frame fence protects OoT from the guest overwriting data that the back thread still reads. Earlier-frame release caused one-frame flashes. If host GPU work becomes limiting, use GPU timestamps on the heavy passes, including the native anti-aliasing pass.

Use the same save, camera, Fast settings, and warmed route for each A/B. Compare real presents, frame-time tails, and back-thread CPU time. Check Amberlith and repeat a camera pan or scene transition in OoT to catch temporary rendering errors. The NVN mirror-pool and staging work applies to VTX-HLE.

### Constant-buffer replay experiment

`--set EDEN_NX2_REPLAY_STATS=1` counts replay entries and methods every ten seconds without timing individual calls. In steady Kokiri Forest gameplay the back thread replayed 6.2–6.4 million constant-buffer groups per window, averaging 1.9 words each. It also ran about 15 million groups of non-executable register writes per window.

The revised constant-buffer path reads existing batches directly from the ring. It removes the two temporary arrays used to unpack methods and arguments and preserves the same batch boundaries and per-word fallbacks. In a matched A/B with the counters off, 1,200 steady frames averaged 20.74 ms before and 20.09 ms after. GPUBack CPU time averaged 17.59 ms before and 17.60 ms after. A slow window in the baseline contributed substantially to the frame-time difference. This pair did not establish a replay speedup. Profile the more frequent non-executable register runs before extending the optimization.

### Non-executable register runs

Extending dirty-flag coalescing to non-contiguous register runs left GPUBack CPU time effectively unchanged. The experiment accumulated duplicate dirty flags when no draw was pending and used the existing per-write path when a deferred draw could observe intermediate state. Four runs of the same binary on the warmed Kokiri Forest route used emulated GPU, Fast accuracy, GPU split mode 2, native resolution, uncapped presents and frame generation off. Each run contributed 900 steady frames.

| Run order | Existing replay | Coalesced replay | GPUBack CPU, existing / coalesced |
| --- | ---: | ---: | ---: |
| Existing first | 48.79 FPS | 47.54 FPS | 18.35 / 18.38 ms |
| Coalesced first | 48.24 FPS | 48.76 FPS | 17.78 / 17.79 ms |
| Pooled | 48.51 FPS | 48.15 FPS | 18.07 / 18.09 ms |

On emulated GPU in Accurate mode, all 868 Amberlith case results matched the ordered-batch baseline, with 854 passes and the same 14 failures. The fast path was removed because it did not reduce GPUBack time in OoT. The replay tests now cover both ring encodings, pipeline dirty state, and deferred draw ordering.

Measure draw preparation next. In `GraphicsPipeline::ConfigureImpl`, count how many handle reads revisit the same GPU page across stages and draws. If reuse is high enough, measure keeping page translations across draws while validating the memory manager and map serial and reading fresh handle values each time.

### Lichii-inspired draw and synchronization trials

The Kokiri Forest A/Bs used Fast, emulated GPU split mode 2, default fences, 1× resolution and uncapped real presents. Each arm used the same saved scene and warm shader cache, and contributed 900 steady frames after discarding its first gameplay window. The p90 column is the median of the one-second present p90s.

| Trial | Baseline FPS | Trial FPS | GPUBack CPU, baseline / trial | Present p90, baseline / trial |
| --- | ---: | ---: | ---: | ---: |
| Reuse direct sampled texture bindings | 48.44 | 47.01 | 17.68 / 18.12 ms | 22.45 / 22.95 ms |
| Check unresolved greater-or-equal acquires on GPUBack | 49.87 | 47.41 | 17.34 / 18.24 ms | 21.90 / 23.18 ms |
| Retain learned preflush marks | 49.87 | 48.90 | 17.34 / 17.43 ms | 21.90 / 22.39 ms |

- `EDEN_NX2_SAMPLED_BINDINGS` reuses resolved views and samplers for direct sampled handles by default. It checks the current handle and the exact TIC/TSC bytes, and falls back on remaps, view invalidation, or images that still need preparation. `--set EDEN_NX2_SAMPLED_BINDINGS=0` restores full resolves and `--set EDEN_NX2_SAMPLED_BINDINGS=verify` runs the full path and logs differences. The implementation uses the exact-byte approach in [Lichii's sampled texture memo](https://github.com/zortos293/Lichii/blob/321c257d7f540536bedcdbab07746582b4969ee7/src/video_core/texture_cache/texture_cache.h).
- `--set EDEN_NX2_DEFER_ACQUIRE=1` parks the waiting channel and checks the value at its original ring position on the back. This measures the cost of deferring the drain with Eglantine's existing writer tracking. [Lichii's QMD view](https://github.com/zortos293/Lichii/pull/1821) additionally reconstructs compute releases on the front and can let the channel proceed immediately when the value is proven.
- `--set EDEN_NX2_READBACK_STATS=1` measures reactive readback waits. The sampled steady baseline spent 2.1 ms of guest wait and 1.5 ms in synchronous GPU flushes per second. Keeping marks with `--set EDEN_NX2_PERF_OFF=preflush_aging` reduced the sampled flush time to 0.9 ms per second, with similar frame times. That leaves little room for [Lichii's asynchronous readback](https://github.com/zortos293/Lichii/pull/1028) to recover in this specific scene.

Contiguous packed depth/stencil downloads use a device-local conversion buffer before transfer to host-visible staging memory. Other layouts and GPU-buffer destinations retain their existing conversion path.

The two drafts are opt-in. The timings give priority to reuse that avoids work earlier in draw preparation, such as a write-tracked delta that can skip rereading the descriptor records.

The final OoT verification run logged over 680,000 binding hits with matching view and sampler IDs. Accurate Amberlith with sampled binding reuse enabled matched all 868 reference cases, with 854 passes and the same 14 failures. All 141 targeted unit tests passed, including descriptor-table invalidation and GPU split write tracking.

## Mario Kart World GPU thread split

With GPU accuracy **Low**, Mario Kart World uses the GPU thread split. It is worth about 29% in races: the same Mushroom Cup route measured **38.9 FPS** with the split against **30.2 FPS** on one thread (RTX 4060 Laptop, 1×, Low, Default fences). Crown City free roam measured about 20 FPS either way, so the split costs nothing there.

The split could wedge while free-roam content streamed: the host GPU went idle and the timeline stopped being signalled, which reached the device-loss report. The scheduler's submit path was reachable from threads that do not own it (the fencing and present threads' `Wait` path, and `FlushDeferred` from query waits), so a flush could record its submit closure into a chunk the back had already ended. `Scheduler::Wait` and `FlushDeferred` now ask the owner to submit and wait on the timeline; `IsSubmitted` follows dispatched ticks rather than the allocated tick. A ten-chunk Crown City drive stayed at ~20 FPS with no lost device.

The one-thread fallback tried earlier (`fix/mkw-one-thread`) is not needed: it cost the race gain and did not change warm free-roam throughput.

An explicit submit request wakes GPUBack even with an empty command ring.
Deferred flushes record the tick to wait for before the scheduler advances to
the next command buffer. Waits for ticks already dispatched to the Vulkan
worker skip the wake request, allowing GPUBack to keep batching deferred work.

On the Linux RTX 4060 Laptop GPU, a 780-frame Mario Bros. Circuit replay
measured 19.3 guest presents/s with FIFO and 36.9 with Mailbox. Both runs started
after the race HUD appeared and used docked mode, 1× resolution, Low accuracy,
and the emulated GPU path. The sampled median frame time dropped from 50.6 ms
to 26.1 ms. The Mario Kart World preset recommends Mailbox; surfaces without
Mailbox support use FIFO.

### Mario Bros. Circuit at high refresh rates

The 1.9.0 tests used a Ryzen 7 9800X3D and RTX 4070 SUPER on Linux. On the
emulated Vulkan GPU, handheld mode at 1× produced 1920 × 1080 main passes.
The separate render target selector belongs to VTX-HLE. Use Low GPU accuracy,
Default fences, automatic frame queueing, Immediate VSync, Auto pacing and
no frame generation. These runs used the split GPU thread, warm shader caches,
the experimental dynamic FPS setting and the optional 1.9.0 High Refresh
add-on. Keep the 30 FPS mode off.

For throughput, set the standard speed limit to 400% and count guest presents
over the first ten seconds of acceleration. Start at GO in Mushroom Cup,
50cc Grand Prix. In Time Trial, let the stationary grid settle before starting.
Compare the same route, save, inputs and compiler settings. The Clang 23 builds
used native tuning, ThinLTO and the same profile for both revisions. GCC 16
used Release without LTO. The baseline was `c2856fd730`.

| Scene and compiler | Baseline FPS | Optimized FPS |
| --- | ---: | ---: |
| Grand Prix, GCC | 89.3, 84.1 | 113.3, 110.8 |
| Grand Prix, Clang PGO | 96.3, 93.8 | 134.6, 134.6 |
| Time Trial, GCC | 118.6 | 157.8 |
| Time Trial, Clang PGO | 125.3, 123.2 | 184.8, 181.2 |

At 275% the solo run averaged 165 real presents/s. The race timer advanced
13.71 s over 13.64 s of driving. Check that timer whenever changing patches.
The built-in dynamic FPS setting alone can speed up gameplay. An extended
Grand Prix drive with Smart Steering averaged 136.4 presents/s over 92.57 s.

At 165 FPS the budget is 6.06 ms. Two additional traces over the first eight
seconds of the crowded start measured 5.75 and 5.87 ms per present in GPUBack
replay, plus 0.67 ms each waiting on the Vulkan timeline outside replay.
The reciprocal of these combined costs gives 156 and 153 FPS if every other
gap disappears. These bounds depend on this scene and those costs staying
fixed. Further gains require reducing or overlapping that work. The first
second alone spent 6.29 and 6.39 ms in replay.

For follow-up runs, check mapped buffer uploads against concurrent guest writes.
Both builds reported overlaps, with more flagged in the optimized run.
Split register comparisons matched in 35,521 baseline and 43,073 optimized
checks. Those comparisons do not verify buffer contents.

The Mushroom Cup intro spans 23.70 s of video timestamps. With both timing
patches at 275%, the decoder completed it in 7.22 s before the movie pacing
fix and 23.61 s afterward. The same movie took 10.37 s at 100% with neither
patch before the fix. Compare the first and end-of-stream `nx2:vdecsvc` log
timestamps for the 2560 × 1440 stream. The movie dimensions are independent
of the gameplay render resolution.

For the remaining input issue, press Plus during a race, navigate with the
D-pad, open settings with X, go back with B and resume with A. Check each
transition separately. With both patches the 60 FPS run accepted all 44
presses. At the 165 FPS setting after the movie fix, all six directional
presses worked, but only four of seven Plus presses opened pause, two of
seven B presses returned from settings and four of six A presses resumed.
The built-in patch alone accepted all 42 presses in a separate high-refresh
run, with accelerated gameplay. Check shutdown separately after stopping
and starting the game twice in Qt. One such run reached the forced thread
termination timeout on the second stop.

### Mario Kart World on a Radeon 610M

Target: 60 FPS at 1× resolution on the Ryzen 7 9800X3D's integrated Radeon 610M
(two RDNA2 compute units at 2.2 GHz, shared DDR5-6000), Linux, RADV from Mesa
26.3.2. The settings were Mario Kart World 1.9.0 handheld, 1× (1920 × 1080 main
passes), Low accuracy, Default fences, FXAA and ScaleForce. The scene was the
Mario Bros. Circuit start grid in 50cc Grand Prix with the kart not moving,
measured over two 12-second windows once the field had left. Under load the GPU
stayed 100% busy at 2.2 GHz with memory at 3000 MHz, and `eden-cli` used about
two CPU cores, so these runs measure GPU time.

On this Mesa version RADV's Wayland and X11 presentation crashes on the iGPU;
plain `vkcube --gpu_number 1` crashes too. Lab runs need
`MESA_VK_WSI_DEBUG=buffer`.

| Configuration | FPS |
| --- | ---: |
| FXAA + ScaleForce (before the crop fix) | 28.7, 30.4 |
| ScaleForce, no AA | 33.4, 36.3 |
| Bilinear, no AA | 38.2, 39.7 |
| FXAA + ScaleForce, AA limited to the drawn area | 34.5, 36.4 |
| Bilinear, no AA, `RADV_PERFTEST=pswave32` | 36.4, 38.3 |
| Bilinear, no AA, `RADV_PERFTEST=nggc` | 32.7, 36.9 |
| Bilinear, no AA, 0.5× | 60.0 (game cap, GPU about 70% busy) |

`--set EDEN_NX2_GPU_PASS_TIMING=1` at 1× without AA (39 FPS) measured per frame:
19.1 ms in render passes, 14.0 ms of which in about 12 passes on the
1920 × 1080 colour and depth targets. It also measured 0.7 ms of game compute,
0.5 ms of texture copies, 2.2 ms of other work outside passes, and 0.45 ms of
presentation. At 0.5× the render passes took 7.8 ms. That splits the 1× pass
time into about 15 ms that scales with pixel count and about 4 ms that does not.
FXAA ran on the whole 3840 × 2160 present image although handheld shows only its
top-left 1920 × 1080. It cost about 4.3 ms a frame, and limiting it to the
drawn area brought presentation from 5.5 to 2.1 ms.

60 FPS at 1× is out of reach on this GPU. The game's own render passes need
19 ms, above the 16.7 ms frame budget, even if every other GPU cost were zero.
For scale, the 610M has 0.56 TFLOPS of FP32 against about 1.7 for the Switch 2
GPU in handheld mode. The work in the remaining 1× frame is the game's
geometry and shading at 1080p. The driver options tried did not reduce it. At
0.5× the same scene reaches the game's 60 FPS cap.

The AMD changes in the Dozer, Orchid and SmileyTatsu forks do not change this.
Dozer's RDNA2 commit (`0570cc2efc`) is already here apart from
`VK_AMD_memory_overallocation_behavior` and a query-copy wait for AMD's own
drivers. Orchid's AMD commits fix shuffle and demote behaviour on AMDVLK and the
Windows driver. SmileyTatsu's are upstream. Their CPU-side work cannot help a
GPU-bound iGPU.

## Tier 3: NVN hot paths (mostly MKW)

- [ ] **Raw-global draws re-check whole mirror pools on every draw.**
  - Where: `nvn_draw_descriptors.cpp:2221-2230` (from `47fc62888e`), plus whole pools pushed to `UploadRanges` at `:2326`.
  - Problem: each check re-snapshots `gpu_dirty` under `dirty_mutex`.
  - Fix:
    - Cache a per-pool "clean" result keyed on `(flight.seq, cpu_write_gen, mirror_raw_write_epoch, gpu_dirty gen)`.
    - Break out of the per-range loop at `:2212` once `need` is true.
  - Status: Verified that the loop exists; the cost is Reported.
- [ ] **Bulk SyncSparse and giant untile wait on the GPU after every 32 MiB chunk.**
  - Where: `nvn_exec.cpp:3151-3320` (the `FlushAndWait` at `:3318`) and `:4052-4190`. A fresh 32 MiB host buffer is also allocated on each call.
  - Fix:
    - Alternate between two persistent staging buffers.
    - Wait only on the signal from two chunks back.
    - Put the final chunk on `flight.keepalive`.
  - Watch for host-visible heap pressure, which is why the flush was added.
  - Status: Verified that `FlushAndWait` is called after every chunk.
- [ ] **`TryCopyMirrorRangeToArena` does costly checks before the cheap one.**
  - Where: `nvn_draw.cpp:2822-2832`.
  - Fix: test `MirrorNeedsUpload` first, and carry its result into `plan.ranges` so `PrepareOutsidePass` doesn't recompute it.
  - Status: Reported.
- [ ] **`MirrorNeedsUpload` re-arms pages one at a time.**
  - Where: `nvn_exec.cpp:1702`. Each page takes `read_trap_mutex` and does one mprotect.
  - Fix: arm contiguous runs in one call.
  - Status: Reported.
- [ ] **O(n²) overlap check in `UploadRanges`.**
  - Where: `nvn_exec.cpp:1898-1915`.
  - Fix: sort by `(pool, begin)` and compare only neighbours.
  - Status: Reported.
- [ ] **Counter-report checks now also run outside passes, including every compute dispatch.**
  - Where: `nvn_draw_descriptors.cpp:2127-2146`. The `reports_begin`/`reports_end` filter mixes offsets from different pools.
  - Fix: keep the bounds per pool.
  - Status: Reported.

## Tier 4: smaller wins

- [x] **CPU block-linear subrect copies.**
  - Software blits and DMA copies move aligned 16-byte runs in either direction
    for pixel sizes that divide 16 bytes. Partial runs still copy per pixel.
- [ ] **Rectangle normalization on every graphics Color2D sample.**
  - Where: `emit_spirv_image.cpp:502-518`, enabled by `runtime_rectangle_sampling = true` in `vk_pipeline_cache.cpp:659` and `:757`.
  - Problem: every sample pays for a size query, a divide and a select.
  - Fix: branch on the push-constant bit, or emit the check only when the texture type is unknown or bindless.
  - Status: Verified.
- [ ] **`use_array_instance_id` in the pipeline key.**
  - Where: `fixed_pipeline_state.h:245`, `vk_pipeline_cache.cpp:1086-1102`, `draw_manager.cpp:127-138`.
  - Problem: the bit flips between the first and later instances, so each pipeline is built twice and the state refresh runs again.
  - Fix: mask it when the vertex shader doesn't read InstanceId, or move it to a push constant.
  - Status: Reported.
- [ ] **Unused key fields.**
  - `default_tessellation_levels` holds raw floats (`fixed_pipeline_state.cpp:280`); use a push or specialization constant.
  - Status: Reported.
- [x] **Unused sample masks split Vulkan graphics pipelines.**
  - Runtime cache keys and keys read from disk ignore the sample mask when both
    color and rasterization use one sample. Mixed-sample draws keep their masks.
- [ ] **Indexed quads with primitive restart run `QuadIndexedPass::Assemble` and then discard its output** in favour of CPU-generated indices.
  - Where: `vk_rasterizer.cpp:1640-1711` and `:1884`.
  - Fix: skip the assembly, or handle restart in `vulkan_quad_indexed.comp`.
  - Status: Reported.
- [ ] **Dynamic states recorded on every draw without change tracking.**
  - `SetDepthClampRangeEXT` at `vk_rasterizer.cpp:4060-4075`.
  - `SetPrimitiveRestartIndexEXT` at `:1329-1347`.
  - Status: Reported.
- [ ] **`AccelerateDMA::BufferCopy` gives up whenever any image overlaps the destination.**
  - Where: `vk_rasterizer.cpp:3997` and `texture_cache.h:2318-2339`.
  - Fix: fall back only for GPU-modified images that the copy does not fully cover.
  - Status: Reported.
- [ ] **Shader passes.**
  - `ValueNumberingPass` runs twice (`maxwell/translate_program.cpp:451`, `:460`), and each run rebuilds the dominator tree and runs `IdentityRemovalPass`. Reuse the tree, reserve the maps, and run `IdentityRemovalPass` once.
  - The trivial-phi fixpoint in `SsaRewritePass` is O(phis²) (`ssa_rewrite_pass.cpp:520-561`); replace it with a worklist.
  - Status: Reported.
- [ ] **JIT: FRSQRTE on the default-accuracy AVX path.**
  - Where: `emit_x64_vector_floating_point.cpp:1761-1771`.
  - Problem: it does `stmxcsr`/`ldmxcsr` on every execution. The F16C fast paths are also disabled whenever FPCR.DN is set.
  - Status: Reported.
- [ ] **Miscellaneous.**
  - Diagnostic mutex plus `std::set` on hot paths (`nvn_draw_descriptors.cpp:2371`, `nvn_exec.cpp:5286`).
  - `shared_ptr` returned by value per dispatch (`shader_cache.cpp:270-290`, `:354-372`).
  - `ComputePipelineLayoutCache::Get` holds its lock while creating layouts (`vk_descriptor_pool.h:104-116`).
  - `NativeProgramKey` hashed three times (`shader_environment.cpp:604`, `:611`, `:632`).
  - The HintCold page walk runs on the render thread (`hle_runtime.cpp:144`).
  - `SetDescriptorSlot` adds and releases a pool ref on unchanged slots (`recorder.cpp:1492`).
  - Status: Reported.

## Order once accuracy work is done

1. Tier 1. Then count runtime pipeline builds before and after, in OoT and MKW.
2. Keep normal page tracking. Revisit GPU-side report comparison if a profile shows material time in pending-report waits.
3. The NVN mirror-pool cache and staging reuse, measured in MKW.
4. Tier 4 as time allows.

## Texture alias and empty-draw skips

`TextureCache::SynchronizeAliases` returns without walking an image's alias list while no alias was modified after that image (`ImageBase::newest_alias_tick`), and direct draws with no vertices, or with no instances outside task/mesh pipelines, are skipped before pipeline, buffer and descriptor setup. `--set EDEN_NX2_ALIAS_TICK_SKIP=0` and `--set EDEN_NX2_SKIP_EMPTY_DRAW=0` restore the full paths for A/B runs. On the Donkey Kong Bananza opening tunnel route, the skips raised median game FPS from 22.72 to 24.90 and presents/s by 8.8% over two interleaved trials.


## Fast and delta draws

Draws that follow a draw of the same pipeline with only light changes in between keep the previous draw's views, samplers and texture-buffer bindings while resolving every buffer again; everything else bumps a serial and takes the full path. `--set EDEN_NX2_FAST_DRAW=0` restores full resolves for A/B runs and `--set EDEN_NX2_FAST_DRAW_VERIFY=1` resolves delta candidates in full and reports pipeline/view/sampler mismatches. On the Donkey Kong Bananza opening tunnel route, the verify run checked 430,189 draws with zero pipeline, view or sampler mismatches.

After a state change, a draw may take the views of its own pipeline or of the previous one. It does so only if every sampled image is current (`GraphicsPipeline::DeltaImagesCurrent`). A render target drawn in between can share memory with a sampled image but have its own Vulkan image, and only the full path copies one to the other. Tears of the Kingdom draws each mip level of its bloom texture as such a target: the bloom went missing whenever dynamic resolution made the targets wider than the mip levels. `EDEN_NX2_FAST_DRAW_VERIFY=1` does not show this, because it resolves every draw in full. `EDEN_NX2_FAST_DRAW_STATS=1` counts these draws as `outdated images`.

The fast-draw parameter table covers registers that are dynamic state on the active device (extended dynamic state, vertex-input dynamic state and, when enabled, extended dynamic state 3 blend/enable states) and viewport, scissor, blend-color, line-width, stencil-reference and query state. Vertex attribute changes keep the serial only while the constant flag and type class stay compatible. Native mesh pipelines take delta draws, while emulated mesh pipelines keep the mesh blocker. Pipelines whose sampled bindings come from handle programs, including storage-backed handle programs, re-evaluate each handle program against the current cbuf and memory inputs and reuse the delta draw while its handle result stays the same; direct handle words are rechecked in host memory. `--set EDEN_NX2_FAST_DRAW_STATS=1` logs per-second fast-draw totals and the methods that broke the reusable draw every ten seconds without enabling the profiler.

`--set EDEN_NX2_GPU_PROFILE=1` or `full` keeps the original profiling mode that disables fast paths; any other value such as `--set EDEN_NX2_GPU_PROFILE=light` collects the same per-zone counters and reports while keeping the production fast paths enabled.

Sampled-binding reuse now keys on descriptor-table refreshes and validates each entry's table bound id, TIC/TSC bytes and view, so deleting unrelated images or re-resolving descriptors no longer discards reusable bindings; reuse also refreshes each image's LRU mark. Buffer bind memos persist across frames until the buffer, mapping serial, memory epoch or tracked region changes, while usage tracking still refreshes on each submit tick. Uniform-bank checks remember their result per `(stage, slot, bank)` within a frame. Maxwell state runs read a packed dirty-flag pair table, update dirty words locally, and constant-buffer runs apply the same flag updates while replaying batched words. `--set EDEN_NX2_GPU_PROFILE=light` additionally reports Maxwell state-run time, buffer-update sub-zones and sampled-memo miss reasons.
Report-semaphore registers and the `clear_report_value` and `render_enable.mode` query methods stay on the fast-draw path. Release and report-only queries record their guest write range, so a delta draw whose handle buffer overlaps a report resolves in full while unrelated draws keep reuse. In OoT at Hyrule Field on the RTX 4060 Laptop, `EDEN_NX2_FAST_DRAW_VERIFY=1` reported a window with 6,613 verified delta candidates and zero pipeline, view or sampler mismatches (baseline windows reported up to 6,034); the three-repeat low-accuracy benchmark medians were 32.45 versus 35.23 presents/s with 38–42% spread across repeats, within run-to-run noise, and the Kakariko Village screenshot pair matched.
## Native submission at render-pass boundaries

Native submissions end early at a natural render-pass boundary once half the native draw budget has been used. A boundary is a point between render passes, a pass with dirty render targets while recording it, or a compute dispatch that closes its pass. The full-budget submission and the existing waited and idle submit paths are unchanged, and legacy and Android submission schedules keep their budgets. The unit test `Native submissions flush at a pass boundary from half the budget` covers the half-budget condition.

## Opt-in GPU render follower

Use the launch argument `--set EDEN_NX2_RENDER_FOLLOWER=1` to start a third GPU thread, `GPURender`, on the Vulkan split. It owns the scheduler, texture cache, query cache and guest descriptor queue. A **lend** runs a call on that thread and waits for its result. A **post** queues a packet in order and lets the back thread continue. The follower and unlent draws are both off by default.

Use `--set EDEN_NX2_RENDER_UNLEND=1` with the follower to post eligible direct draws. The back thread captures buffer commands and descriptors in `GraphicsPipeline::BackHalf`. The render thread applies the register changes, resolves image views, plays buffer commands and records the draw. It uses `DrawMeshTasksEXT` for native mesh shaders. For emulated mesh shaders it prepares the output buffers and records the compute prepass and direct or indirect draw. Unsupported draws still use a lend.

Use `--set EDEN_NX2_VERTEX_BIND_CHECK=1` to check vertex reads during buffer arena playback. The benchmark runner converts declared switches under `env` to `--set` arguments.

These diagnostic switches default to on within their parent feature.

| Set to zero | Effect |
| --- | --- |
| `EDEN_NX2_RENDER_OWNS` | Disable render-thread ownership and unlent draws and clears. |
| `EDEN_NX2_RENDER_RING` | Allow only one outstanding packet. |
| `EDEN_NX2_RENDER_PLAYED` | Disable separate engine and render progress tracking. |
| `EDEN_NX2_RENDER_WAITS_E` | Use render progress for all front waits. With separate progress enabled, selected list, semaphore and macro waits can use engine progress once earlier guest writes have played. |
| `EDEN_NX2_RENDER_UNLEND_MESH` | Keep mesh draws synchronous when other draws are unlent. |
| `EDEN_NX2_RENDER_UNLEND_FAST_DELTA` | Disable reuse of the last pipeline lookup for unchanged draw keys. |

The render-view phase adds a per-engine register view (`src/video_core/nx2_render_view.*`) fed by dirty-word deltas. `Maxwell3D` notes written register indices from its regular, fast-block, constant-buffer replay and constant-buffer-bind paths, and HLE draw macro words are compared at each packet; a seeded packet copies the full register file once, later packets carry changed watched words, changed constant-buffer bindings, engine hint/macro mode changes, draw values and forwarded dirty flags (index buffer and vertex-buffer 0..31 flags stay on the back, vertex-buffers and the rest are forwarded). `EDEN_NX2_RENDER_VIEW_VERIFY=1` (off by default) has every `PrepareDraw` send a packet to `GPURender` (`GpuSplit::LendRender`, inline when the follower is off) and compares the resulting `Maxwell3D` copy with the engine (`ViewWords`, `ViewFlags`, `ViewDraw`, `ViewPools`, `ViewValues`) and the values a draw builds from that view (`VerifyRenderViewBuild`: pipeline key/program registers, render-target registers, TIC/TSC pools and constant-buffer bindings, and the dynamic state). Flag comparison is skipped while unlent clears consume view flags; set `EDEN_NX2_RENDER_UNLEND_CLEAR=0` to include `ViewFlags` in verification.

With the follower enabled, direct clears (`clear_surface`) are posted as unlent clear packets by default (`EDEN_NX2_RENDER_UNLEND_CLEAR=0` disables them). After the same back-side trace, work flush, guest-memory flush and camera-motion note as the inline path, the back packs the render view with events, posts an `UnlentClear` packet and goes on running state methods; `GPURender` applies the packet, points the texture cache, query cache and state tracker at the view, and records the clear body off the back. Clears stay on the back when any diagnostic/trace/capture/logging/upscale-trace mode is active, for partial-channel colour clears, partial stencil clears or invalid colour attachments, and for HLE multi-layer clear macros; a posted clear also drains any pending GPU sync request before returning. Shutdown logs count unlent clear packets and clears that stayed lent.

Posted reports mark pending address ranges before entering the queue. Overlapping reports remain pending until the last callback lands or the report is dropped. A missing mapping at recording retires the posted range. Immediate and deferred writes check the original backing of both the value and its optional timestamp under the device mapping lock. If either destination changes, neither write goes through. The `[query_cache]` tests cover removal, replacement of either page, successful delivery across separate pages and a CPU reset after delivery. A query flush can write a final value to guest memory even when `SemiFlushRegion` returns false. `MustFlushRegion` can consult the buffer cache directly when the texture page filter rules out an overlap.

Forced releases and frame maintenance use synchronous lends. A forced release can precede an immediate guest-memory access, even when no new cache flush is due. The fence manager runs delayed callbacks inline only when the worker is waiting, the queue is empty and no flush or forced GPU completion is needed. The back thread closes buffer batches in order. During asynchronous playback the render thread maps captured stamps and leaves the current open stamp for the next ordered batch. Frame maintenance can advance that clock while the back thread is parked.

The tests cover ring ordering, wrap, wakeups, lends, posted clear ordering, acquired release holds, overlapping reports and delayed fence callbacks (`[nx2_render_follower]`); render-view packet/dirty-word/flag forwarding, HLE word tracking, key-word changes, clear-eligibility guards and default-off equivalence (`[nx2_render_view]`). An Ocarina of Time Hyrule Field smoke run with `EDEN_NX2_RENDER_FOLLOWER=1` logged `736,735 packets, 563,803 overlapping entries, 733,825 joins; unlent clear packets 35,124, clears lent 0`; its start frame matched the foundation smoke frame (0% magenta, 0% black, correlation 0.9568).

An interleaved ABBA comparison on the warmed fast low suite (`EDEN_NX2_RENDER_FOLLOWER=1`, one repeat per case per run, RTX 4060 Laptop) against the G1 foundation binary did not show a speedup: OOT Hyrule Field presents/s was 16.82 then 31.99 on the foundation and 14.98 then 30.75 on this branch; OOT Kakariko Village was 29.82 then 29.66 on the foundation and 29.16 then 28.95 on this branch. Host loads ranged from 2.5 to 11.0 and the 16.82/14.98 Hyrule pair was a host outlier; the first foundation attempt was discarded after one case presented 5 of 660 frames under load. Clears went unlent in every run (`35,326`/`40,339`/`37,193`/`40,166` clear packets, `0` lent for the four branch case runs); start frames stayed free of magenta/black (mean luma 0.573-0.584 Hyrule, 0.528-0.530 Kakariko; same-case branch/foundation correlation 0.93-0.99 across capture timing). Keeping all forwarded flags on the back conservatively makes the next draw refresh render-target/dynamic state again, so this slice is a safe overlap foundation rather than a demonstrated OOT speedup.

A live verify-only Hyrule Field run (`EDEN_NX2_RENDER_FOLLOWER=1 EDEN_NX2_RENDER_VIEW_VERIFY=1 EDEN_NX2_RENDER_UNLEND_CLEAR=0`) compared `1,334,405` draws with every view/build check at 0 (`ViewWords`, `ViewFlags`, `ViewDraw`, `ViewPools`, `ViewValues`, `BuildPipeline`, `BuildImageViews`, `BuildDynamic`, `BuildDescriptors`, `BuildRenderTargets`) and its start frame matched the foundation frame (0% magenta/black, correlation 0.961).

## DMA writes that cover a whole tiled surface

When a multi-line Maxwell DMA copy from pitch-linear memory covers every pixel
of a single-layer, block-linear destination, `MaxwellDMA::CopyPitchToBlockLinear`
swizzles the data into a write-only destination span (or a scratch buffer when
the destination is not one host span) and invalidates the old image, instead
of reading and flushing the existing GPU-written destination first. The old
read could download a whole GPU texture before overwriting it. On the Donkey
Kong Bananza opening tunnel route this raised median game FPS from 27.89 to
43.51 and presents/s from 27.79 to 43.90 in an interleaved run.

Single-line DMA between pitch-linear and block-linear page kinds retains the
existing 16-byte contiguous GOB runs. A partial run now stops at the tiled
16-byte boundary and at the requested transfer length, preserving surrounding
bytes for unaligned starts and lengths.

## Smart BC classification of single-plane ASTC blocks

`Tegra::Texture::ASTC::ClassifyChannels` checks each ASTC block's endpoint modes to choose the smallest stand-in format. Single-partition blocks only depend on the low 17 block bits, so the classifier now looks them up in a per-block-size table and keeps the bit-level path for multi-partition, dual-plane and error blocks. On the Ocarina of Time Hyrule Field route, the first smart BC scan window dropped from 1.96 s to 1.48 s, and a single run raised presents/s from 18.42 to 19.43 and lowered route elapsed from 16.10 s to 15.35 s.

## Page-tracked texture uploads skip coherency hashing

`UploadStorage` hashes the whole guest image and samples 256 lines so later checks can tell whether the CPU changed it. When the page tracker covers the upload range, the storage is registered and its pages are armed before the upload, so the initial hash and sample are redundant: the generation baseline already marks the uploaded bytes, and any later CPU write breaks that trust. The storage records this state instead of hashing; a check that loses trust forces one conservative upload. On the Ocarina of Time Hyrule Field route this removed the upload log's `hash` time for the tracked textures (smart BC scan: about 2.6 s of hashing before, 0 after). The nvn memory coherency tests pass.

## NVN buffer span tracking

An earlier version keyed chunk spans and large spans by buffer serial after
profiling showed that parallel buffer finalization stalled on the recorder
span lock. On the OOT Hyrule Field route, HLE presents/s rose from 25.00 to
29.34 and median game FPS from 27.54 to 33.74 (route elapsed 130.6 s to
127.2 s). The current recorder uses sharded chunk vectors with a
[first-chunk index](#removing-nvn-buffer-spans).

## NVN mesh-task indirect conversion inside the pass

`DrawContext::DrawMeshTasksIndirect` used to end the draw pass and run the compute mesh-indirect converter whenever a draw needed converted task parameters. `MeshIndirectGpu::RecordGraphicsConvert` now records a discarded point-list vertex draw inside the open render pass, writing the converted commands and draw parameters before the mesh-task draw. The compute path remains for draws with no open render pass or with debug tracing enabled. The converter is keyed by render pass, colour attachment count and sample count; the new unit test `NVN mesh indirect: in-pass graphics conversion writes commands and parameters` checks command and parameter output, and the OOT Hyrule Field route render-pass break count roughly halved with a visually unchanged scene.

The compute fallback handles one 1D indirect record per dispatch. Each record owns a driver bank. The clamp shader writes the GPU-provided first group to that bank, including zero after a nonzero draw, and applies the draw-count and group limits independently. The compute barrier makes the bank visible to uniform reads before the task or mesh dispatch. Within that dispatch the draw index is zero. Native multi-draw still uses the graphics draw index and its parameter table.

The `[mesh-indirect]` tests read back the dispatch, draw and driver parameters on Vulkan. The `[mesh_fallback]` tests also check that the compute entry point omits the graphics-only `DrawIndex` input. Three-dimensional indirect records remain unsupported on the compute path.

## Whole-subresource join upload skip

`TextureCache::JoinImages` already omitted the guest upload when a single alias copy wrote every level and layer. `MarkSubresourcesWrittenWhole` now accumulates coverage across compatible GPU-written overlap copies and skips the upload when their combined copies cover every subresource. Compressed, rescaled, sparse, unbacked and mismatched-format copies remain on the upload path. Tests cover layer accumulation, partial coverage, format/type mismatches and excluded flags. On the Ocarina of Time Hyrule Field route (Low, background, warm shader cache, three runs each) median presents/s rose from 36.30 to 36.77 (+1.3%) and median frametime fell from 26.60 to 26.12 ms; Kakariko Village measured 32.75 -> 33.07 presents/s (+1.0%, within the run spread). Start/end captures of both scenes matched, and a diagnostic run logged four multi-image join skips in Hyrule Field.

## NVN scaled and format-converted texture copies

`Recorder::CopyTextureToTexture` clamped copies to the source region size, ignored differing destination region sizes, and selected blit/copy formats from each storage image rather than the texture's view format. Kirby Air Riders' character-select background is a 2048x1152 -> 2560x1440 `LINEAR_FILTER_BIT` copy between RGB10A2 texture views over an RGBA8 storage image, so it left the destination's right and bottom edges unwritten and read the source as the wrong format. The recorder now blits same-format regions and uses the compute shader `nvn_scaled_copy.comp` when a texture view format differs from its storage format or from the other texture, sampling the source view into a storage view of the destination with linear or nearest filtering and relaxing image format lists first. Tests cover upscaling, an offset partial destination region, downscaling, cross-format conversion and a view-format override over shared storage; the Kirby VTX-HLE character-select capture's pure-white fraction fell from 0.285 to 0.040 (emulated 0.044) and its background matches the emulated GPU capture.

## Batched front register runs and upload dispatch

Both command parsers tell the Maxwell front end when the caller owns
the input words, including for non-incrementing method runs. A complete
macro can borrow words from a submitted snapshot or a single argument
passed by value. It copies arguments from a live guest mapping before
running. The `[native_macro_front][mme_dma]` test exercises a FIFO that
grows during execution and compares registers with the ordinary native
macro path. Batched writes now check the executable, DMA and program
register flags in a single table lookup.

On the Ryzen 7 7840HS and RTX 4060 Laptop, an A-B-B-A Hyrule Field
comparison on `638458393d` ran five camera sweeps per trial with the
default emulated GPU, Low accuracy, 1x resolution, BC compression and
warm multithreaded ScarletNX AOT. The prototype covered the optimized
parser, single-argument macros and packed flags. The final version also
passes ownership through the generic parser used during verification.

| Path | Presents/s | Steady presents/s, run 1 | Steady presents/s, run 2 | Median game FPS |
| --- | ---: | ---: | ---: | ---: |
| Original | 34.72 | 36.61 | 38.43 | 36.93 |
| Prototype | 36.41 | 38.14 | 38.68 | 37.96 |

Across both runs the steady rate rose from 37.50 to 38.41 presents/s.
The difference in the second pair was small and page faults varied.

Direct complete increasing 3D runs already go to `Maxwell3D::FrontCallMethodRun` through `DmaPusher::ProcessCommandsFront` and `FrontRun`; the re-audit found no remaining Lichii `RunIncreasing3D` gap because the existing parser batches the same native Turing front runs with the same macro/boundary guards. Batched constant-buffer words now use `Maxwell3D::CallConstBufferWords`, which validates the single-page room once, flushes a deferred draw once, updates register, shadow RAM and dirty flags in one pass, notes fast-draw constant data once and writes the values through one cached range. Single constant-buffer data writes specialize `ProcessDirtyRegisters<true>`, and `GpuSplit` dispatches the back-side batch through `CallConstBufferWords` instead of replaying each word through `CallMethod`.

Inline uploads also take a batched path: `Upload::State::ProcessExec` rejects overflowing upload sizes, `ProcessData` clips to received bytes and flushes pending single-word data before a bulk write, and `CanFastLinearBatch` lets `KeplerCompute::CallMultiMethod` set the upload registers once and call `ProcessData` for the whole batch. `GpuSplit` submits consecutive `data_upload` entries through that multi-method path, and `MemoryManager::WriteWordsCached` records one invalidation range per write. Unit tests cover batched shadow-RAM/deferred-draw constant-buffer writes, partial and clipped linear uploads, complete bulk uploads and overflow dimensions.

On Linux with an RTX 4060 Laptop GPU, Ocarina of Time Hyrule Field at Low GPU accuracy, 1× resolution and the emulated GPU, three warm trials per binary (background benchmark route) raised median presents/s from 34.20 to 36.89 (+7.8%), median game FPS from 35.74 to 39.49, and lowered median frame time from 27.14 to 25.06 ms. The fix's warm presents/s spread was 36.65–36.94 against 30.07–35.76 for the baseline. On the Kakariko Village route, one matched pair measured 31.69 → 37.26 presents/s and 29.77 → 41.46 median game FPS, with matching start-frame screenshots; one Hyrule fix trial and one Kakariko baseline trial hit the existing intermittent PollAcquire timeout also observed on baseline and sibling branches.

## Turing macro JIT direct register reads and skip masks

`TuringMacroJit` accepts `FastAccess` pointers for the split-front macro path. Eligible register reads (opcode 22) load directly from the front register array when `fast_read_mask[address]` is set and the address is below `fast_regs_limit`; unknown back-owned registers keep their mask clear until the front learns them. Emits for non-executable methods whose value already matches the front register and shadow entry are skipped inside generated x86-64 before the C++ callback. Skip masks follow shadow RAM control: Track and TrackWithFilter require both the register and shadow to match, Passthrough checks the register only, and Replay leaves the fast skip mask off. Emitting `shadow_ram_control` flushes the pending emit batch and clears the skip mask.

`TuringMacroJit::ExecuteRaw` runs a compiled program with raw `State*` callbacks and a `FrontJitCtx` context, replacing the per-call thunk template in the Maxwell3D split front. Batched emits are flushed before scalar emits and register reads, and the JIT does not test the fast skip mask while the emit buffer holds pending writes. The front keeps the masks synchronized when DMA-forwarded macro writes mark a register unknown and when a later read or `FrontVerify` learns it. Verify, profile, trace and forward-verify modes disable the skip shortcuts. `EmitResult::FifoChanged` lets an emitter skip refreshing the JIT FIFO pointers when an emit cannot mutate them. No new settings or environment variables are added.

Catch2 coverage in `src/tests/video_core/native_macro_fifo.cpp` (`[native_macro]`) checks direct-read mask and limit fallback, shadow and control skip semantics, stale-batch skipping, raw callbacks and flush-before-read ordering. `src/tests/video_core/maxwell_fast_method.cpp` (`[native_macro_front]`) compares split-front execution against the back path for Track, TrackWithFilter, Passthrough and Replay, mid-macro control changes, and direct register reads. `[native_macro]`, `[macro_dma_forward]`, `[native_macro_front]`, `[maxwell_fast_method]`, `[gpu_split_dispatch]`, `[dynarmic]`, `[cpu-backend]` and `[cpu_layout]` all pass, as does `[native_macro_front]` under `EDEN_NX2_PERF_VERIFY=1`.

On the warmed `fast-low-suite` Ocarina of Time route (low accuracy, emulated GPU, background, shared GPU lock), four interleaved baseline/fix arms ran with host load 4.75-7.86:
- `oot-hyrule-field-01`: baseline 35.452 and 35.041 presents/s (median 35.246, spread 0.411); fix 35.183 and 32.170 presents/s (median 33.676, spread 3.012, second arm a host-load outlier). Median game FPS 37.105 baseline vs 35.686 fix; median frametime 27.265 ms vs 28.597 ms.
- `oot-kakariko-village-01`: baseline 32.426 and 29.966 presents/s (median 31.196, spread 2.459, second arm a host-load outlier); fix 32.359 and 32.247 presents/s (median 32.303, spread 0.112). Median game FPS 28.656 baseline vs 29.769 fix; median frametime 35.132 ms vs 34.126 ms.
- Clean same-load pair: Hyrule Field 35.452 baseline vs 35.183 fix presents/s (median game FPS 37.524 vs 37.376), Kakariko Village 32.426 vs 32.359 (29.771 vs 29.770). The end-to-end route difference is within run noise; the JIT callback-count tests prove the skipped calls, while the GPU-bound route does not expose a measurable FPS gain. Start frames match scene luma (Hyrule 0.575-0.585, Kakariko 0.494-0.528), zero magenta/black fractions, and same-scene correlation 0.91-0.98.

## Deferred guest-write page unprotection

`RasterizerVulkan::OnCPUWrite` now collects untracking page-caching updates from guest threads that do not own the Vulkan scheduler in `VideoCommon::DeferredPageCaching` through `WordManager::ApplyCollectedRanges`, and applies them with `DeviceMemoryManager::UpdatePagesCachedBatch` after releasing `buffer_cache.mutex`. Positive tracking updates stay immediate so pages are never protected late. `DeviceMemoryManager::Unmap` waits after invalidating the range until in-flight deferred updates finish, so an untracking update cannot be applied to unmapped backing. `MemoryTracker: Deferred page caching untracks in order and tracks at once` checks deferred order and immediate track; `Device unmaps wait for deferred page count changes` checks the unmap wait.

On the Ocarina of Time Hyrule Field route (`oot-hyrule-field-01`, emulated GPU Low accuracy, 1×, background, three trials per binary), baseline (`78c8560eb4`) median presents/s was 29.63 (values 19.95, 29.65, 29.63; spread 9.71) and the fix median was 29.96 (23.31, 29.96, 30.59; spread 7.28); median game FPS was 30.00 vs 31.77 and median frame time 30.56 vs 29.86 ms. The difference is within the shared-host run-to-run spread; the change targets lock hold time on guest writes. Hyrule Field start screenshots matched (mean luma 0.589–0.596 baseline vs 0.593–0.596 fix, no missing or corrupted content).

## ScarletNX and NVN in Hyrule Field

The initial Ryzen 7 7840HS and RTX 4060 Laptop runs (Linux, NVIDIA 620.73.04)
used device-local mirrors. NVN downloaded roughly 66 MiB per frame.
The old download cache discarded buffers over 16 MiB. Samples on `NvnReplay` led
from submission finish to `AcquireDownload`. Each baseline logged 720 large
allocations taking at least 4 ms over the final 720 presents. Those calls
alone took 6.98 and 6.62 ms per frame. A `freed 0 KiB` line uses a placeholder size
and measures the driver call on the release worker.

Reusing completed large download buffers removed those slow large allocations in
both trials. The commands still copy the same ranges and the completion thread
lands the bytes before returning a buffer to the cache. The cache holds at most
256 MiB and rejects allocations over 128 MiB.

The test used the local integration of `nx2-experimental` at `3e8a9736b6`, ScarletNX
JIT, NVN, Low accuracy, 1x resolution, unlocked speed, no frame generation,
reactive flushing off and the same cache. Each trial panned the camera for 960
presents on Hyrule Field slot 1. The last 720 rate uses interpolation between
the SDL samples at present 240.

| Run order | Presents/s | Last 720 presents/s | Median game FPS | Replay CPU ms/frame, last 720 |
| --- | ---: | ---: | ---: | ---: |
| Original 1 | 18.37 | 18.85 | 19.92 | 32.1 |
| Reuse 1 | 25.92 | 26.78 | 25.95 | 20.4 |
| Reuse 2 | 26.05 | 27.35 | 27.89 | 19.8 |
| Original 2 | 19.10 | 19.35 | 19.96 | 31.1 |

Pooled throughput rose from 18.73 to 25.99 presents/s. Pipeline optimization
workers used more CPU during the first baseline. The second pair also favored
reuse. Hosts importing guest memory may have a different bottleneck.

### Profiling with multithreaded AOT

For current runs set `Cpu.cpu_backend=2` and `Cpu.scarletnx_aot=true` in
the [benchmark profile](./benchmarks.mdx). Keep the ScarletNX cache and warm
entry profile consistent between runs. Check the game's process ID in the
`Using ScarletNX` line, the `ScarletNX AOT compiled` counts and any compilation
failures. One cold profile can have very few entry points. The
`[scarletnx][aot]` tests exercise the compiler workers.

On this Linux host a warm Hyrule Field run compiled 74,193 functions from 503
windows. Startup samples showed the loader and a helper executing
`snx_x64_object` at the same time. With the existing
`EDEN_NX2_NVN_NO_HOST_IMPORT=0` override and detailed frame statistics, the
last 960 of 1,200 presents averaged 21.50 ms. GPU busy time averaged 15.38 ms,
the GPU span 17.62 ms and replay execution 14.90 ms. These intervals overlap.
Pass preparation took 3.27 ms and descriptor building 2.63 ms within replay.
Use the CSV present numbers to align the camera sweep. The debug server's
uptime starts after module loading and differs from the log clock.

Samples in vertex staging showed repeated traversal from the head of the pass
segment list. The recorder now advances a cursor to each replay position and
hands a copy to the speculative scan. Resuming a list starts with a fresh
cursor. A scan can still pick up segments published by the background worker.
With detailed timings off, two runs per build in reverse order gave 44.64
steady presents/s before and 45.40 with the cursor. Replay CPU time dropped
from 16.49 and 15.99 to 15.34 and 15.27 ms per present. The individual
throughput comparisons went in opposite directions. This supports less replay
work, with a small and uncertain effect on frame rate.

The pipeline records whether any descriptor writes memory, including raw
global stores. Two pipelines sharing a Vulkan layout can differ on this
point. Read-only depth selection still checks the current attachment, depth
writes and stencil masks. Texture slots compare the ID and serial on every
lookup. A retirement advances the texture epoch, so a cached texture needs
a liveness check until the next sweep clears retired entries. The
`[descriptor-access]` cases exercise layout sharing, colliding texture IDs,
retirement and replacement.

Two Hyrule Field comparisons in opposite orders started each process with
its own copy of the same warm cache, AOT enabled and host import allowed.
The original and updated builds reached 42.22 and 41.97 presents/s overall
and 45.18 and 45.48 over the last 720 presents. Both had a median of about
46 game FPS in that interval. This change removes repeated checks without
a clear gameplay speedup.

### Direct NVN returns on ScarletNX

ScarletNX resumes at the instruction following an NVN supervisor call.
It can run an approved handler inline when that instruction returns to
the caller. Previously, functions resolved during play still had the
indirect branch used to call the original SDK. The bridge now writes
direct returns to the unallocated HLE slots before guest code runs.
It keeps allocation lazy, so the order and addresses of the functions
stay the same. Calls outside the direct list still use normal dispatch.
The original SDK exports, return trampoline, counting modes and save-state
sessions keep their existing layouts. The `[nvn-direct]` test compares
guest bytes with the compiler's copy and checks the slot map after restore.

Program binds still try scalar dispatch first. If the command buffer
has yet to retain the program, the direct handler can perform the full
bind and retain the reference. The scalar guard stays in place. The
measurements below predate this additional handler.

Two instrumented Hyrule Field runs sampled complete two-second windows
covering 20 seconds of steady play each. Calls leaving ScarletNX fell
from about 12,508 to 1,235 per present. Direct calls rose from 500 to
11,758. Scalar calls remained near 6,800.

Four separate runs without the call timers used the 7840HS and RTX 4060
Laptop, Low accuracy, 1x resolution, BC compression, automatic host
imports and the same warm multithreaded AOT profile. The benchmark used
a 5,600 MiB memory pressure threshold. Both builds imported the 88 MiB
pool in every run. Each run covered five 240-present sweeps.

| Build in A-B-B-A order | Presents/s | Steady presents/s | Median game FPS | Guest CPU ms/present | Guest instructions per present (millions) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Original A | 38.25 | 43.28 | 41.96 | 88.32 | 246.33 |
| Direct returns B | 40.93 | 46.45 | 45.90 | 81.75 | 234.50 |

Both pairs favored direct returns. Steady throughput increased by 7.3%.
Guest CPU time sums the emulated core threads after the first sweep.
GPU busy time averaged 14.83 and 14.99 ms per present. The second direct
run had more memory throttling and page faults than the other three.

### NVN reads from frequently rewritten uniform pools

Some imported pools provide both uniform data and read-only storage
descriptors. Once repeated CPU writes make a uniform pool dynamic, a
storage read can still use a current copy in VRAM. A stale range stays
on the imported buffer. A later write can promote the mirror to writable
storage and collect the dirty pages. Live shadows and overlapping writes
still take precedence. The `[dynamic-mirror]` test checks the GPU result
across repeated reads, a CPU edit and a subsequent ordered GPU write.

The 7840HS ran eight Hyrule Field trials in A-B-C-D-D-C-B-A order with
the same Low, 1x, BC and multithreaded ScarletNX AOT settings as the
direct-return comparison. Each trial used five sweeps and a fresh copy
of the same warm cache. Frame counters and page protection statistics
were active. Each variant changed one part of the direct-return build.

| Variant | Presents/s | Steady presents/s | Median game FPS | Pass preparation (ms) | Replay CPU (ms) | GPU busy (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A. Direct returns | 39.62 | 46.25 | 45.84 | 3.42 | 13.70 | 14.99 |
| B. Earlier initial submit | 41.37 | 45.98 | 44.87 | 3.43 | 13.80 | 14.83 |
| C. Dynamic pool reads | 43.33 | 48.86 | 47.90 | 2.34 | 12.38 | 14.40 |
| D. Per-core placement | 44.17 | 48.72 | 47.91 | 3.21 | 12.87 | 15.10 |

The timing columns average milliseconds per steady present. The dynamic
pool change reduced mirror copy runs from 331 to 214 and copied data
from 1.79 to 1.15 MiB per present. Both steady runs improved, though
memory pressure varied. The two placement trials assigned six guest
workers, replay and encoding to separate physical cores after startup.
This avoids making compiler workers inherit a single core during loading.
The placement experiment and earlier submission used test settings only.

### Direct program binds and CPU placement

A diagnostic run with dynamic pool reads and direct program binds counted
about 662 direct binds per steady present. Binds leaving ScarletNX through
the host scheduler fell from 656.61 to 0.02 per present. All NVN calls
through that path fell from 1,235 to 579. The counts cover 20 and 18
seconds respectively, using complete two-second windows.

A separate Hyrule Field comparison ran A-B-C-C-B-A at Low accuracy and
1x resolution with BC compression and multithreaded AOT. Each trial
used five 240-present sweeps. A includes dynamic pool reads, B adds
direct program binds and C also changes thread placement after 32 seconds of startup.
The memory budget and warm cache were identical. P95 is the median of
the two steady frame-time percentiles in each pair.

| Path | Presents/s | Steady presents/s | Median game FPS | P95 (ms) | Guest instructions per present (millions) |
| --- | ---: | ---: | ---: | ---: | ---: |
| A. Dynamic reads | 41.34 | 48.37 | 47.40 | 32.60 | 234.69 |
| B. Direct binds | 42.65 | 48.74 | 47.91 | 33.49 | 232.60 |
| C. Direct binds with placement | 43.93 | 49.40 | 49.89 | 46.67 | 233.22 |

The second pair favored A on steady throughput. Direct dispatch reduced
scheduler traffic, but these trials do not establish an isolated FPS
gain from binds. Placement kept the six guest workers, replay and
encoding on separate physical cores in 1,240 steady samples. P95 frame
time worsened. Applying these masks before pipeline initialization can
also restrict compiler workers that inherit the replay thread's mask.
The experiment left normal placement unchanged.

### Core placement and idle waiting on a Ryzen 7 5800X

Ocarina of Time on ScarletNX AOT, Ryzen 7 5800X (8 cores, one L3), RX 9070 XT, RADV Mesa 26.3.3,
Fedora 45, 2026-12-30. Uncapped, visible window, alternating order. Steady is presents/s
over the last 720 frames. Each cell lists the runs.

| Scene | Placement | Steady | Game FPS |
| --- | --- | --- | --- |
| Hyrule Field, warm cache | off | 52.5, 53.8, 53.5 | 51.9, 53.8, 53.9 |
| Hyrule Field, warm cache | on | 56.1, 56.4, 56.6 | 55.9, 55.9, 57.9 |
| Kakariko Village, warm cache | off | 54.9, 55.3, 55.7 | 55.9, 55.9, 56.0 |
| Kakariko Village, warm cache | on | 58.5, 58.7, 57.7 | 59.9, 59.9, 59.9 |
| Hyrule Field, empty shader cache | off | 49.8, 49.6 | 49.9, 49.9 |
| Hyrule Field, empty shader cache | on | 53.0, 51.9 | 53.9, 52.9 |

"On" is `EDEN_NX2_PIN_GPU_THREADS=1`, which gives each guest core, `NvnReplay` and `NvnEncode` one
physical core. P95 fell by about 1 ms in the warm Hyrule Field runs and did not improve in the other
two cases. It stays opt-in: it has only been measured in this game.

Waiting in `PhysicalCore::Idle` with `Common::WaitForFlag` (MWAITX here) instead of the
`EDEN_NX2_IDLE_SPIN_US` spin was not worth keeping. Warm Hyrule Field, steady:

| Placement | Spin | MWAITX |
| --- | --- | --- |
| off | 53.3, 52.9, 53.2 | 51.4, 51.6, 52.1 |
| on | 55.6, 56.8, 56.3 | 56.1, 55.4, 55.8 |

### PGO with a new recording on a Ryzen 7 5800X

Same machine, game and method as above, at `9f5a01f111` with Clang 23. "Repository" is ThinLTO with
`eglantine.profdata`. "New recording" is ThinLTO with that profile merged with one Hyrule Field run
and one Kakariko run on the NVN path. Each cell lists the runs. P95 and replay CPU are means.

| Scene | Placement | Build | Steady | P95 (ms) | Replay CPU (ms) |
| --- | --- | --- | --- | ---: | ---: |
| Hyrule Field | off | no PGO | 54.0, 53.7, 53.4 | 21.9 | 14.4 |
| Hyrule Field | off | repository | 55.1, 55.0, 54.7 | 21.1 | 13.7 |
| Hyrule Field | off | new recording | 56.8, 57.5, 57.0 | 20.0 | 12.5 |
| Hyrule Field | on | no PGO | 55.5, 57.3 | 20.9 | 13.7 |
| Hyrule Field | on | new recording | 59.7, 60.9 | 19.7 | 11.9 |
| Kakariko Village | off | no PGO | 55.7, 56.6 | 22.7 | 13.6 |
| Kakariko Village | off | new recording | 56.3, 57.9 | 21.8 | 12.4 |
| Kakariko Village | on | no PGO | 58.2, 57.4 | 22.7 | 13.4 |
| Kakariko Village | on | new recording | 61.2, 61.5 | 21.3 | 11.6 |

With both, 40% of the steady frames in Hyrule Field and 24% in Kakariko still took longer than
16.67 ms. Both scenes were in the recording, so other places can gain less. The test recording is
not the one in the repository; the repository profile now merges the 2026-12-31 Ocarina of Time
recordings from `pgo-perf-collection` (`f74da0569d` Hyrule Field and `d04a506daa` mixed scenes). No
other game and no emulated GPU run has been checked with a fresh recording.

### OOT performance after integrating `0bddc98f1a`

The Ryzen 7 7840HS and RTX 4060 Laptop tests used Linux with NVIDIA
620.73.04, ScarletNX with multithreaded AOT, 1x resolution, BC compression
and unlocked speed. Frame generation, reactive flushing and GPU thread
pinning were off. Each run started with a separate copy of the same warm
cache. The Linux memory scope had a 5,600 MiB reclaim threshold, a hard
limit of 7,032 MiB and up to 12 GiB of swap. The host had about 15 GiB
of usable RAM.

Each trial panned the camera for four 240-present sweeps. Rates pool
presents and elapsed time across runs of each path. The steady rate
excludes the first sweep. Game FPS is the median of the whole-run
sample medians. The tests used slot 1. The two additional saves are
identified by save set only.

NVN used Low accuracy and recorded per-frame counters. The earlier
build A corresponds to `03acac414b`, before bounded host imports.
Build B is `8d90b16483`, including `nx2-experimental` through
`0bddc98f1a`. The comparison covers all intervening changes. Each
named save ran in A-B-B-A order. The other saves ran once each on B.

| Save | Build | Presents/s | Steady presents/s | Median game FPS | GPU use | P95 (ms) | Frames within 16.67 ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | A | 24.61 | 26.82 | 25.95 | 50% | 49.85 | 0 / 1,440 |
| Hyrule Field | B | 41.90 | 48.83 | 47.91 | 71% | 33.02 | 15 / 1,440 |
| Kakariko | A | 24.85 | 26.68 | 25.96 | 46% | 54.47 | 0 / 1,440 |
| Kakariko | B | 43.05 | 46.03 | 45.89 | 60.5% | 31.93 | 49 / 1,440 |
| Alternate | B | 33.28 | 43.60 | 39.91 | 62% | 28.51 | 1 / 720 |
| Second | B | 47.87 | 50.68 | 49.90 | 63% | 22.47 | 9 / 720 |

P95 pools the steady intervals for each row. On B in Hyrule Field, 72
out of 1,440 steady frames took over 33.33 ms. They accounted for 44%
of the accumulated time above the 16.67 ms budget. GPU work averaged
14.28 ms on these long frames, compared with 14.37 ms overall.
Kakariko had 64 such frames. Only 19 Hyrule Field and 64 Kakariko GPU
busy intervals exceeded 16.67 ms. Including gaps between pieces of GPU
work raised those counts to 400 and 601. The timing intervals overlap
and cannot be added to calculate the frame time.

The completion worker used 7.48 and 8.05 ms of CPU per steady present
on A in Hyrule Field and Kakariko respectively. On B these costs fell
to 0.53 and 0.61 ms. Guest synchronization waits fell from 14.56 and
14.04 ms to 1.19 and 1.64 ms. B also spent less time preparing passes
and descriptors.

Steady resident memory fluctuated with page eviction. The two-run median
of anonymous RSS plus process swap fell from 2,252 to 2,129 MiB in Hyrule
Field and from 2,283 to 2,142 MiB in Kakariko. This estimate excludes
resident shared guest mappings. Median GPU memory use on B was 6,419
and 6,611 MiB respectively. These readings cover the whole GPU.

### CPU work left for 60 FPS on NVN

On build B, the mean steady present interval must fall by 3.81 ms in
Hyrule Field and 5.06 ms in Kakariko to average 60 presents/s. Both
median intervals already exceed the 16.67 ms budget. How much would
eliminating just the largest stalls help?

For each steady window, take the recorded `dt_us` for every frame. Replace
each interval longer than two frame budgets with exactly one budget
and leave all others intact. Divide the number of frames by the new
total time. The last column is a calculation on the trace. No change
to the emulator was measured in that column.

| Save | Median interval (ms) | Frames over 33.33 ms | Measured steady presents/s | With long frames at 16.67 ms |
| --- | ---: | ---: | ---: | ---: |
| Hyrule Field | 18.50 | 72 / 1,440 | 48.83 | 53.13 |
| Kakariko | 19.67 | 64 / 1,440 | 46.03 | 48.91 |
| Alternate | 21.99 | 29 / 720 | 43.60 | 46.28 |
| Second | 18.76 | 22 / 720 | 50.68 | 53.21 |

This still leaves 2.15 ms per present in Hyrule Field and 3.78 ms in
Kakariko. The calculation uses complete intervals. The measured rates
use interpolated sweep boundaries, which differ slightly.

#### From the guest call to the first GPU work

Separate diagnostic runs on the same code matched guest submissions to
replay, deferred batches, Vulkan submits and GPU query spans using queue,
flight and segment identifiers. In all 720 steady intervals on each save,
the first batch doing GPU work came from guest thread 93 on queue 0. The
first call on another queue could occur earlier. The CPU measurements use a
monotonic clock. The last row uses only GPU timestamps. A constant offset
between the clocks did not hold for the duration of the run.

| Median interval (ms) | Hyrule Field | Kakariko |
| --- | ---: | ---: |
| Previous recorder present to guest call for that work | 16.422 | 17.153 |
| Call to enqueue | 0.742 | 0.900 |
| Enqueue to consumption | 0.010 | 0.011 |
| Consumption to routing | 0.072 | 0.061 |
| Replay from routing to first ready batch | 1.105 | 1.972 |
| Ready batch to creation of the submit job | 0.010 | 0.012 |
| Job creation to Vulkan submit | 0.019 | 0.027 |
| Time inside the Vulkan submit | 0.024 | 0.026 |
| End of previous GPU present work to first GPU work | 2.198 | 2.332 |

The guest called late in the interval. Replay did not block on a previous
flight in these traces. The submitting thread waited for another guest
worker, thread 90, which also waited on GPU fences. Its blocking fence
waits averaged 1.13 and 2.73 ms per present. Nearly all of this time
preceded host observation of GPU completion. These waits overlap other
work and cannot be added to the rows in the table. In a separate Field
probe, expanding nested command lists took 0.60 ms of the queue 0 call
on average. Snapshot capture took another 0.12 ms.

#### Why descriptor reuse stopped

`DrawContext::BuildDescriptors` and `DrawContext::PrepareOutsidePass`
averaged 2.63 and 2.33 ms per present in Field, and 2.83 and 2.67 ms in
Kakariko. Although 73.4% and 70.2% of sampled adjacent plan entries
matched, far fewer **whole draws** could reuse a prepared plan. The
diagnostic counted the first rejection for each draw, including the
reason a previous plan was discarded. The table shows the largest groups
and the two checks that rejected an initial hit.

| Outcome or first reason | Hyrule Field | Kakariko |
| --- | ---: | ---: |
| Attempts | 1,246,885 | 1,337,510 |
| Reused through the end of preparation | 9,651 | 20,062 |
| Uniform generation changed | 346,488 | 248,464 |
| GPU write to pool | 273,470 | 479,205 |
| Previous read-only depth, uniform generation changed | 131,610 | 164,272 |
| Previous read-only depth, pipeline changed | 125,939 | 83,297 |
| Previous read-only depth, matching stamp | 107,295 | 20,332 |
| Initial hit, input mirror required preparation | 6,964 | 13,959 |
| Initial hit, stale storage | 59 | 123 |

Building descriptors and preparing passes for the matching depth stamps
cost 0.22 and 0.06 ms per present. These draws would still have to pass
the remaining alias, view, write, report and layout checks. The late
fallbacks cost about 0.009 and 0.021 ms per present in those two scopes.
The traces give little reason to relax any of these checks.

#### Read-only uniform mirrors

The Field page tracker recorded about 298 dirty notifications per present.
Read-only buffer mirrors accounted for about 232. Prefetching read-only
pages alone caused about 138 protection calls per present. The busiest
individual pool averaged only 21 dirty pages per present, below the
existing threshold of more than 64 write epoch increments.

The mirror now also recognizes a changed write epoch on four consecutive
present transitions. A skipped present or unchanged epoch breaks this
streak. A separate counter preserves the previous rule for large bursts.
On either signal, a read-only uniform pool clears its prefetch requests
and uses the existing host read path. Storage promotion still transfers
ownership through the normal ordered path. The `[dynamic-mirror]` tests
cover gaps, repeated draws, both thresholds, alternating visible and clipped
geometry, and a partial GPU write after promotion.

#### Uniform mirror comparison on the 7840HS

The control was the frozen `8d90b16483` executable. The only runtime
change was the uniform write test. Both builds used the warm profile,
automatic bounded imports and 5,600 MiB memory pressure threshold from
the earlier comparison. Each trial ran four 240-present sweeps. The
steady rates and intervals exclude the first sweep. Each round ran
control, candidate, candidate, control. Field and Kakariko had two
rounds with frame statistics. Each additional save had one.

Rates pool presents over elapsed seconds. Game FPS is the median of
the whole-run medians. Each pair lists control first.

| Save | Whole presents/s | Game FPS | Steady presents/s | Within 16.67 ms | Steady intervals per build |
| --- | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | 40.01 / 42.97 | 46.91 / 51.84 | 48.48 / 52.26 | 19 / 400 | 2,880 |
| Kakariko | 41.50 / 39.83 | 44.89 / 44.89 | 45.21 / 46.56 | 67 / 148 | 2,880 |
| Alternate | 33.12 / 34.70 | 39.88 / 44.98 | 43.56 / 49.16 | 1 / 79 | 1,440 |
| Second | 47.32 / 48.92 | 49.90 / 51.89 | 50.34 / 52.65 | 36 / 166 | 1,440 |

| Candidate (ms) | P50 | P95 | P99 | GPU busy | GPU span | Mean still above budget |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | 17.70 | 26.06 | 49.61 | 14.23 | 15.55 | 2.47 |
| Kakariko | 20.21 | 29.12 | 50.54 | 14.51 | 17.46 | 4.81 |
| Alternate | 19.37 | 24.49 | 50.87 | 14.58 | 16.50 | 3.67 |
| Second | 17.83 | 21.92 | 50.57 | 12.62 | 13.85 | 2.33 |

Field improved in both orders in both rounds. The median run averaged
1,799 draws per present on the control and 1,796 with the change.
Median replay CPU time fell from 12.90 to 10.78 ms per present. In
separate diagnostics, the dirty notifications fell from about 298
to 68 per present. The instrumentation differed between those traces.
All eight Field runs imported the 88 MiB pool. The last cumulative
copy-in counter across all mirrors ranged from 1,102 to 1,597 MiB on
the control and 409 to 547 MiB on the candidate. This counter includes
startup and can be sampled before the end of a sweep.

Kakariko was sensitive to the camera route. In the first round, the
candidate lost 3.36 and 1.72 steady presents/s in the two orders.
One candidate run averaged 2,612 draws per present against 1,729 on
the adjacent control. In the repeat, the candidate gained 7.52 and
3.49 steady presents/s. All these runs imported the 88 MiB pool. A
separate 71.8 MiB pool could occupy one host range or several. When
fragmented it used a device-local mirror. The repeat imported 424 to
431 MiB in total. The first round reached 496 MiB. The table includes
both rounds. They do not establish a consistent gain in Kakariko.

The same comparison without frame statistics used two rounds per named
save and one per additional save. An interrupted Kakariko sequence was
excluded and restarted in full. The SDL samples cannot establish
individual interval percentiles.

| Save | Whole presents/s | Game FPS | Steady presents/s | Steady change in each order (presents/s) |
| --- | ---: | ---: | ---: | ---: |
| Hyrule Field | 43.00 / 44.84 | 48.45 / 51.89 | 50.00 / 52.21 | +2.08, +0.42 and +2.24, +4.21 |
| Kakariko | 42.64 / 44.83 | 44.87 / 47.36 | 45.41 / 47.93 | +1.04, +1.63 and +2.83, +4.54 |
| Alternate | 32.65 / 33.52 | 39.92 / 43.88 | 44.03 / 47.51 | +2.37, +4.58 |
| Second | 47.12 / 49.65 | 49.91 / 52.84 | 50.57 / 53.25 | +3.79, +1.48 |

Every order improved steady delivery. In one Kakariko pair the game
rate fell by 0.90 FPS. The 88 MiB pool was imported in all 48 measured
runs on this host. Without frame statistics, total Kakariko imports
reached 500 MiB once per build and ranged from 424 to 437 MiB otherwise.
Camera angles and memory pressure still varied between runs.

The endpoints showed the expected camera movement. The location title
on the Second save appeared at different stages of its fade on both
builds. Both also logged four to six shader rejections at opcode
`0x3a9` and one at `0x950` on that save. The endpoint captures cannot
determine the effect of those rejections during play.

#### Uniform mirror comparison on the Core i5-12450H

The second RTX 4060 Laptop host used Linux 7.0.0-56 and NVIDIA 620.73.04.
It compared its own frozen build of `bdebc7f6fe` with the same three
runtime files changed as on the 7840HS. Both used Low, 1x, BC3, a warm
multithreaded ScarletNX AOT profile and automatic bounded imports.
The host memory limits and builds differ between laptops. Each row
compares two runs per build on the second host with frame statistics
enabled. Percentiles use nearest rank over 1,440 steady intervals.

| Save | Whole presents/s | Game FPS | Steady presents/s | Steady gain in the two orders |
| --- | ---: | ---: | ---: | ---: |
| Hyrule Field | 44.69 / 45.56 | 46.86 / 47.93 | 46.73 / 48.36 | +3.00% / +3.98% |
| Kakariko | 38.15 / 41.95 | 40.92 / 43.91 | 41.15 / 43.62 | +7.40% / +4.59% |

| Save | P50 (ms) | P95 (ms) | P99 (ms) | GPU busy (ms) | GPU span (ms) | Within 16.67 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | 21.11 / 20.12 | 24.36 / 23.58 | 26.16 / 28.09 | 13.79 / 13.68 | 16.98 / 15.87 | 0 / 1 |
| Kakariko | 23.59 / 22.48 | 31.03 / 27.88 | 34.79 / 30.46 | 13.16 / 13.08 | 18.37 / 16.92 | 0 / 0 |

Every run created a read-only VRAM mirror for the imported 88 MiB pool.
In Kakariko the switch to host uniform reads happened 12.92 to 13.10 s
after mirror creation on the control and 2.64 to 2.87 s on the candidate.
The last asynchronous counters showed 2,032 to 2,207 MiB copied into
mirrors on the control and 575 to 612 MiB on the candidate. These totals
cover all pools since startup. Field's P99 increased despite the faster
median. Neither save sustained 60 FPS.

The start and end views retained the expected geometry. All four
Kakariko runs logged seven shader instruction errors each. The second
candidate and final control also logged two five-second event waits
each before the measured route.

Another round on the same binaries disabled frame statistics. In Field,
whole delivery rose from 43.53 to 45.82 presents/s, game FPS from 45.91
to 48.92 and steady delivery from 46.10 to 48.59 presents/s. Kakariko
rose from 38.57 to 40.76, 40.42 to 42.93 and 41.08 to 43.41 respectively.
Both orders favored the change in both saves. All eight runs again used
the imported 88 MiB pool. No event waits were reported in this round.
The same Kakariko shader instruction errors occurred on both builds.

### Startup and long frames on the current build

Two additional five-sweep Hyrule Field runs on `8d90b16483` recorded
Linux CPU samples, separate from the comparisons. NVN compiled 74,988
functions in 499 AOT windows. The emulated GPU run compiled 74,997 in
504 windows. In both traces, the loader and a helper were sampled in
`snx_x64_object` less than a millisecond apart. With NVN, 54.9% of
steady guest worker samples were in recompiled code and 26.8% were in
`PhysicalCore::Idle`. Descriptor building accounted for 8.4% of replay
thread samples. These percentages measure sampled user CPU cycles.

The NVN run also sampled Linux task counters every 5 ms. Of 960 steady
presents, 36 took over 33.33 ms. These frames averaged 50.0 ms compared
with 19.4 ms for the others. Total run queue time across guest workers
averaged 0.27 and 0.25 ms respectively. Interpolated guest counters exceeded half a major fault in 35 of
the 36 long intervals and 584 of 924 shorter intervals. The estimates
use the two samples bracketing each present. Faults can occur without a long frame, and the
counters do not measure how long a fault blocked a worker.

A separate Field trace with the uniform change recorded per-thread
context switches, major faults and the affected memory mappings.
Of 720 steady intervals, 15 took over 33.33 ms. Interpolating the
scope counters gave at least 10 ms of full I/O pressure in 13 of
those intervals and 8 of the 705 shorter intervals. Only one long
interval overlapped an increase in the memory high counter.

In 10 long intervals the longest matched delay was a 14 to 32 ms
off-CPU wait by a guest worker immediately before a major fault on
a ScarletNX recompiled module. The match required a non-preempted
switch out and a fault on the same thread within 200 microseconds of
resuming. A fault up to 3 ms after the interval was eligible to allow
for timing alignment. Most blocked task samples showed
`folio_wait_bit_common`. The trace ties the waits to individual
workers, but cannot establish the total frame time saved by eliminating
page-ins. Other workers could still be running or waiting in parallel.

### NVN resolution check on the current build

A repeat on `8d90b16483` used the same 5,600 MiB threshold and two
scene sizes with a 1920 by 1080 output. The log confirmed both sizes.
Hyrule Field ran full, half, half and full scale. Kakariko ran once
at each scale.

| Save | Scene | Presents/s | Steady presents/s | Median game FPS | GPU use | GPU busy (ms) | GPU span (ms) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | 1920 by 1080 | 41.07 | 49.11 | 47.94 | 70.5% | 14.22 | 16.20 |
| Hyrule Field | 960 by 540 | 41.64 | 48.97 | 47.91 | 57% | 11.92 | 14.46 |
| Kakariko | 1920 by 1080 | 43.24 | 44.97 | 43.95 | 62% | 13.86 | 17.54 |
| Kakariko | 960 by 540 | 44.42 | 45.90 | 44.91 | 52% | 11.57 | 16.17 |

In Hyrule Field a 75% reduction in pixels saved 2.30 ms of GPU work per
present. The rate stayed near 49 steady presents/s and 48 game FPS.
The CPU and the timing of submissions remain the main limits on this
host. The GPU has little headroom at full scale for a 16.67 ms budget.

### Hyrule Field at two scene resolutions

On the Ryzen 7 7840HS and RTX 4060 Laptop, a single build ran Hyrule Field
at full, half, half and full scale. The render log confirmed the active
scene dimensions for each run. The four trials used automatic imports,
BC compression, Low accuracy, a copy of the same warm ScarletNX AOT profile
and a 6,340 MiB memory pressure threshold. All four imported the 88 MiB pool.
Each trial covered five 240-present camera sweeps. Steady measurements
exclude the first sweep.

| Scene dimensions | Presents/s | Steady presents/s | Median game FPS | GPU use | GPU busy ms/present |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1920 by 1080 | 40.05 | 44.41 | 43.87 | 64.5% | 15.09 |
| 960 by 540 | 40.59 | 43.35 | 43.83 | 52.75% | 12.79 |

Reducing the pixel count by 75% saved 2.30 ms of GPU work per present.
The game rate barely changed. The CPU limited throughput in this test.
One half-scale run also had 328 memory throttling events during steady
play. None of the 3,840 steady frame intervals met the 16.67 ms target.

In a separate full-scale trace, GPU work occupied 15.72 ms of a 21.97 ms
interval on average. Gaps between segments of the same submission added
2.08 ms. In 492 of 717 intervals those two components together exceeded
the 60 FPS budget. Improving guest execution also needs to bring GPU work
to the driver earlier. The GPU time and guest thread times overlap.

### Module memory during AOT

The NSO loader reserves the page-aligned image once, checks segment bounds
and reads or decompresses each segment into its destination. It still hashes
the decoded bytes when requested. The kernel releases the temporary image
after the synchronous write to guest memory, before ScarletNX compiles code.
The `[nso-staging]` test covers compressed text, empty data, BSS alignment,
truncated input and invalid sizes.

Four OOT launches on the 7840HS used the same starting AOT profile and
the original, updated, updated, original order. Each compiled 74,975 to
75,081 functions. From seconds 2 through 8 after process start, median
Linux `RssAnon` was 395.5 and 392.5 MiB on the original build and 321.5 and
292 MiB with the new loader. Process swap was zero in that interval. The
main module image occupied 78.625 MiB. This saving applies during compilation.
The highest samples in the first second were 392–407 MiB before and
415–433 MiB after, and gameplay memory depends on the resident guest pages
and graphics caches.

### NVN shader translations under memory pressure

The preparation workers keep a queue of successful translations made in
the background. A pipeline lookup removes its entry from this queue. A
repeat preparation request refreshes the entry. Under host memory pressure
a worker checks up to 128 entries every 15 presents, after a grace period
of 240 presents. It leaves pending builds, live references, emitted stages
and failed translations alone. A library compute build uses its own temporary
translation so that it cannot erase a concurrent reservation. The
`[pipeline-lookahead]` cases exercise these ownership rules and cache reset.

On the 7840HS and RTX 4060 Laptop, four Hyrule Field runs used the same
warm ScarletNX AOT profile, 1920 by 1080 scene resolution, BC compression,
Low accuracy and automatic host imports. The Linux benchmark scope used
`MemoryHigh=6340M` and `MemoryMax=7552M`. All four runs imported the 88 MiB
pool. Each run covered six 240-present camera sweeps. Steady measurements
exclude the first sweep.

| Build in A-B-B-A order | Steady anonymous RSS plus process swap (MiB) | Presents/s | Steady presents/s |
| --- | ---: | ---: | ---: |
| Original A | 2,205 and 2,227 | 41.46 | 44.24 |
| Trim unused B | 2,127 and 2,123 | 41.78 | 45.00 |

The median of the two run estimates fell by 91 MiB. This estimate excludes
shared mappings and file pages. A separate instrumented pair measured the
capacity of native instruction, branch target and constant arrays at 116.34
and 21.26 MiB during steady play. Host import decisions differed in that
pair. The four clean runs support a memory saving, with too few repeats to
establish a small throughput gain.

### NVN memory path with AOT

The following four Hyrule Field trials used the same large-buffer reuse build
(`8c953ea5615be0084da60be3f99eecd764d5b86d698f4f785a0955546d13fd61`),
warm cache, AOT, Low accuracy, 1x, unlocked, no frame generation, no reactive
flushing and no GPU thread pinning. Each run compiled at least 74,000 functions
at startup. Automatic selection on this 16 GB Linux laptop used mirrors. Import
trials explicitly set `EDEN_NX2_NVN_NO_HOST_IMPORT=0`.

| Run order | Presents/s | Last 720 presents/s | Median game FPS | GPU use, last 720 | Replay CPU ms/frame |
| --- | ---: | ---: | ---: | ---: | ---: |
| Automatic 1 | 25.75 | 27.09 | 26.00 | 49% | 20.41 |
| Import 1 | 43.07 | 45.20 | 45.82 | 67% | 15.74 |
| Import 2 | 42.82 | 44.31 | 43.92 | 66% | 16.26 |
| Automatic 2 | 24.96 | 26.70 | 25.95 | 50% | 20.67 |

Dividing total presents by total time gives 25.35 and 42.94 presents/s.
The final 720 presents per run give 26.89 and 44.75 presents/s. Completion
worker CPU time fell from 7.53 to 0.39 ms per present. Available system RAM
dipped below 1 GiB in every trial. Importing every eligible pool can increase
pressure during loading. Evaluate peak memory as well as steady throughput.

On the mirror path, disjoint reports can arrive in ascending address order.
The recorder tracks the largest end offset written to each pool in a submission
and appends writes strictly beyond it without scanning the earlier dirty ranges
and readbacks. Adjacent or overlapping writes still use the merge logic. The
`[mirror-writes]` test uses two pools and checks both new data and untouched gaps.
A timed headless Vulkan run of the same workload varied the report count,
discarded one warm-up per size and measured 20 submissions per version in
alternating order. Median submission and completion time for 8,192 sparse
reports fell from 41.58 to 17.51 ms. At 2,048 reports it was 5.40 and 5.50 ms.
Two Hyrule Field runs per build on the automatic path gave 26.54 and 26.53
presents/s overall, with no measurable gameplay improvement.

### Bounded NVN imports on Linux

The old automatic policy on the 16 GB Ryzen 7 7840HS and RTX 4060 Laptop
used device-local mirrors. In Hyrule Field, copying GPU results back to the
guest took about 7.5 ms of completion worker CPU time per present. Limiting
imports to CPU-uncached pools in a diagnostic build left most of that cost.
Importing contiguous CPU-cached pools as well avoided the large readbacks.

The [automatic Linux limits](../user/Performance.mdx#nvn-memory-use-on-linux)
apply to live imports, including pools still in use by Vulkan after guest
destruction. Bounded mode imports an eligible pool on demand without
importing adjacent pages. A failed attempt returns its capacity. The guest
backing remains pinned until the Vulkan buffer and device memory retire.
The `[host-import-budget]` tests cover admission, fallback and retirement,
including a Linux backing-store release while the GPU timeline is held.
On Linux, clearing a dirty 64 KiB granule holds the pin lock from the
overlap check through the hole punch. This prevents an import from pinning
the backing between those operations. Overlapping and repeated pins keep
the granule mapped until the last pin is released, as `[backing-pins]` checks.

Buffer copies between two imported pools also check the physical backing
ranges. Distinct guest addresses can refer to the same bytes. The
`[import-alias]` test covers overlapping copies in both directions and
touching ranges that remain legal.

Each scene ran in mirror, bounded, bounded, mirror order with a fresh copy
of the same warm cache for every run. ScarletNX AOT compiled between
74,850 and 75,123 functions per process. Each run used Low accuracy,
1x resolution, unlocked speed and four 240-present camera sweeps. Frame
generation, reactive flushing, GPU thread pinning and detailed timing were
off. Rates use total presents divided by total time across the two runs.
The steady window excludes the first sweep. Game FPS is the median of the
two whole-run sample medians. GPU use and worker times cover steady play.

| Save | Automatic policy | Presents/s | Steady presents/s | Game FPS | GPU use | Completion CPU ms/present |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | Mirrors | 26.19 | 27.25 | 25.98 | 51% | 7.53 |
| Hyrule Field | Bounded imports | 39.71 | 43.53 | 42.91 | 64% | 0.58 |
| Kakariko Village | Mirrors | 27.00 | 28.35 | 28.46 | 48.5% | 7.96 |
| Kakariko Village | Bounded imports | 39.25 | 42.10 | 42.87 | 57.25% | 0.65 |

Minimum available system memory ranged from 368 to 963 MiB over
the eight runs. The admission threshold applies at allocation time and
cannot guarantee free memory later in loading or play. Other GPUs, longer
sessions and memory-constrained systems can have different results.

Two single-run controls on the updated binary gave 26.89 steady presents/s
in Hyrule Field with imports disabled and 46.56 with unrestricted imports.
The latter reported 1,432 MiB of cumulative imports, compared with 447 and
474 MiB in the bounded trials. Available system memory fell to 255 MiB with
unrestricted imports. The import totals include allocations later released.

### Rearming tracked uniform pools

Hyrule Field registered 4,895 pools in one capture. Only 110 had a uniform
write tracker. The recorder keeps their base addresses in order. At each
present it looks up the current pool at each address and removes entries
that no longer have a tracker. The `[snapshot-rearm]` test covers removal,
replacement at the same address and writes after reuse.

These pairs used the same cache and camera sweeps as the bounded import
runs, with detailed frame timings and `EDEN_NX2_NVN_NO_HOST_IMPORT=0`
for both builds. Each scene ran in original, updated, updated, original
order. Rearm time covers the steady window in milliseconds per present.

| Save | Rearm before | Rearm after | All presents/s before | All after | Steady before | Steady after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | 0.897 | 0.161 | 42.94 | 42.95 | 45.95 | 46.47 |
| Kakariko Village | 0.956 | 0.193 | 39.36 | 41.30 | 41.29 | 43.80 |

The recorder spent less time rearming pools. In Hyrule Field whole-run
throughput was essentially unchanged.

### Removing NVN buffer spans

In a Hyrule Field trace, the recorder inspected 829 entries per removal
on average across 900,000 removals. Each shard now indexes the first
chunk of a buffer by slab slot. It checks the full serial, including the
generation, and updates the moved span's position on removal. Other
chunks can still search by serial. The `[buffer-spans]` test exercises
overlapping buffers, chunk boundaries, out-of-order removal and slot reuse.

A CPU benchmark replaced 65,536 buffers per batch in a single 1 MiB
chunk. Median time across five batches fell from 80 to 79 ns per
replacement with 64 live buffers, 114 to 85 ns with 2,048, and 378 to
116 ns with 32,768. Each replacement includes both finalization and
initialization.

Hyrule Field used the same warm ScarletNX AOT profile, unrestricted
imports, BC compression and Low GPU accuracy at 1x. Four runs of each
build in A-B-B-A then B-A-A-B order averaged 38.47 and 39.17 presents/s
over five camera sweeps, or 44.63 and 44.94 after the first
sweep. Individual comparisons went in both directions. The measured
benefit is lower CPU cost for removing buffers in crowded chunks.

### Rearming NVN mirror pages

Guest flushes consult the dirty pages of an imported pool before
invalidating mirror ranges. On a tracker that supports non-destructive
reads, a partial flush leaves the write visible to the next collection.
Storage and read-only mirrors both disarm dirty pages at collection.
Invalid pages cannot serve a draw until the next copy arms them again.
The `[mirror-flush]` test covers partial flushes, a second owner on the
same page, independent access traps and a tracker that consumes writes
on lookup. The `[mirror-prefetch]` tests exercise writes between copies.

Hyrule Field ran twice per build in A-B-B-A order with Low GPU accuracy,
1x resolution, warm ScarletNX AOT, BC compression, unrestricted imports
and protection counters. The sampled read-only and writable transitions
fell from 690 to 679 per present. Combined CPU time in these operations
averaged 4.76 and 4.63 ms per present across workers. These times overlap.
Throughput was 38.72 and 38.61 presents/s over all five camera sweeps,
or 44.54 and 45.13 after the first sweep. The runs do not establish a
gameplay speedup.

### Remembering small GPU writes

In a Hyrule Field diagnostic window, 105,660 of 105,728 searches in the
written-range tree found the entire range already covered. The direct-mapped
cache now uses consecutive slots for consecutive 512-byte blocks, shifting
the starting slot by one every 4,096 blocks. An exact block tag and word mask
still decide whether to skip a search. Forgetting a write clears the cache.
The change is local to `WrittenWords`. The pending submission index is unchanged.

For 238,164 aligned writes in that window, the original cache recognized
54.99% as covered. Simulating the new index per draw context recognized
98.67%. The `[written-words]` test checks consecutive writes,
tag collisions and clearing. The following runs used the Hyrule Field
configuration from the uniform pool comparison, without the cache probe.
The first four runs used the original, updated, updated, original order.
The next four reversed it.
Times are milliseconds per steady present. Draw time is part of replay.

| Index | All presents/s | Steady presents/s | Replay CPU | Draw |
| --- | ---: | ---: | ---: | ---: |
| Original | 37.98 | 44.42 | 13.95 | 9.92 |
| Updated | 37.69 | 45.00 | 13.50 | 9.74 |

Replay CPU fell by 0.45 ms per steady present. Steady throughput rose 1.32%
across the eight trials, while the full route was 0.77% slower. The first
240 presents took 8.69 seconds on average with the old index and 9.02 with
the new one. Mean guest sync waits in that sweep were 2.78 and 3.05 seconds.
These runs support the cheaper lookup, but show no whole-route speedup.

## ScarletNX and the render follower on the experimental branch

The port uses the timing, display pacing, memory tracking and buffer binding code from `nx2-experimental` at `14d0072fa5`. The follower remains opt-in. Forced fence releases still wait for the release to land, including at High accuracy.

Only Dynarmic retains host protection on repeatedly uncached pages. ScarletNX retries protected writes and needs uncached pages to become writable again. The fastmem test in `src/tests/core/memory_page_watch.cpp` checks host write access before and after each of 32 cache transitions. Delta draws copy the cached image views and substitute attachment feedback views before binding descriptors and checking for feedback.

The historical Kakariko runs used `Cpu.cpu_backend=2`, `Cpu.scarletnx_aot=false` and `Renderer.use_reactive_flushing=false`. Keep these separate from AOT comparisons. [ScarletNX prerequisites](../user/Performance.mdx#scarletnx-cpu-backend) explain when the emulator falls back to Dynarmic.

### Emulated GPU on the same OOT saves

The emulated GPU trials compared two paths in `8d90b16483` on the same
7840HS system, memory limits and warm ScarletNX AOT profile. Both paths
used 1x resolution and ASTC to BC transcoding. The follower enabled
`EDEN_NX2_RENDER_FOLLOWER`, `EDEN_NX2_RENDER_UNLEND` and
`EDEN_NX2_RENDER_UNLEND_MESH`. Low accuracy ran default, follower,
follower, default on each save. High accuracy used a pair per save
and a later pair in reverse order.

| Save | Accuracy | Path | Presents/s | Steady presents/s | Median game FPS | GPU use |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| Hyrule Field | Low | Default | 35.89 | 37.79 | 37.92 | 39% |
| Hyrule Field | Low | Follower | 34.76 | 38.01 | 37.92 | 43% |
| Kakariko | Low | Default | 38.02 | 39.57 | 38.89 | 37.5% |
| Kakariko | Low | Follower | 40.30 | 44.31 | 43.40 | 40.5% |
| Hyrule Field | High | Default | 29.34 | 32.40 | 31.94 | 37.5% |
| Hyrule Field | High | Follower | 30.63 | 32.79 | 31.94 | 37.5% |
| Kakariko | High | Default | 33.34 | 35.15 | 34.94 | 38% |
| Kakariko | High | Follower | 34.87 | 36.42 | 35.90 | 38% |

The two Low accuracy Hyrule Field comparisons went in opposite directions
on steady throughput. The follower improved both Kakariko comparisons.
High accuracy showed the same pattern. The follower stays opt-in.
Forced fence releases and frame updates remain synchronous. CPU
writes, pending downloads and query callbacks can depend on their order.

Follower counters include loading, unlike the rate measurements. A lend
lets the render thread run work synchronously for the back thread. One
lend can involve operations other than draws.

| Save | Accuracy | Lends | Joins | Unlent draws | Lent draws | Unlent share |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | Low | 507,676 | 1,054 | 4,235,454 | 23,468 | 99.45% |
| Kakariko | Low | 463,994 | 1,113 | 3,436,024 | 19,487 | 99.44% |
| Hyrule Field | High | 537,565 | 2,163 | 4,311,030 | 23,905 | 99.45% |
| Kakariko | High | 487,179 | 2,125 | 3,393,769 | 19,515 | 99.43% |

No follower run reported a blocked entry. The largest measured waits
remain compute dispatches and completion of GPU-written command-list
copies. An asynchronous dispatch needs stable descriptor and buffer
data for playback. Starting a list copy earlier must preserve pending
callbacks and mapping changes.

### Independent emulated GPU repeat on the Core i5-12450H

The second RTX 4060 Laptop host ran Linux 7.0.0-56 with NVIDIA 620.73.04
and one build of `bdebc7f6fe`. Each save and accuracy used two rounds of
default, follower, follower, default. Each launch used a fresh copy of the
same warm ScarletNX AOT profile, BC3, 1x, unlimited speed and no frame
generation. The follower enabled `EDEN_NX2_RENDER_FOLLOWER` and
`EDEN_NX2_RENDER_UNLEND` with mesh posting at its default. The memory
limits differed from the 7840HS experiments.

Each row pools the four runs per mode by elapsed time. The game rate is
the median of the four run medians. Steady excludes the first of four
240-present camera sweeps per run. The last two columns show the change
in steady presents/s with the follower, relative to default within each
order. SDL samples averaged multiple frames, so they cannot give individual
present interval percentiles.

| Save | Accuracy | Whole default / follower | Steady default / follower | Game FPS default / follower | Default first | Follower first |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field | Low | 39.03 / 36.91 | 40.49 / 39.00 | 39.96 / 37.95 | -5.87% | -1.48% |
| Hyrule Field | High | 31.58 / 30.39 | 33.30 / 32.25 | 31.94 / 31.93 | -2.34% | -3.96% |
| Kakariko | Low | 38.69 / 39.03 | 39.93 / 40.97 | 39.91 / 41.87 | +0.98% | +4.21% |
| Kakariko | High | 34.17 / 35.39 | 35.62 / 37.38 | 35.92 / 37.91 | +5.08% | +4.81% |

One Low and one High Kakariko follower run lost parts of the character
and platform in the first capture. Both looked normal in the final
capture. A separate High sequence showed the same intermittent loss
after the fade with the follower. The default sequence retained the
geometry. The visible errors rule out recommending the follower on the
strength of the higher Kakariko rates. Both modes logged skipped draws
and unmapped reads. These observations do not isolate a cause.

### Emulated GPU waits with multithreaded ScarletNX AOT

Four diagnostic runs on the Ryzen 7 7840HS and RTX 4060 Laptop used
`638458393d` with additional wait counters, Low accuracy, 1x resolution,
ASTC to BC transcoding and five 240-present camera sweeps. The follower
enabled unlent draws and mesh. A fresh copy of the same warm cache
preceded each launch. The profile includes only complete windows after
the first sweep. Times are milliseconds per steady present.

| Save and path | Steady presents/s | GPU use | Front waiting for list copies | Back waiting for work | Back waiting for lends |
| --- | ---: | ---: | ---: | ---: | ---: |
| Hyrule Field, default | 34.71 | 38% | 3.37 | 6.70 | 0 |
| Hyrule Field, follower | 37.18 | 41% | 4.37 | 8.92 | 5.75 |
| Kakariko, default | 40.89 | 38% | 2.17 | 5.85 | 0 |
| Kakariko, follower | 37.96 | 37% | 3.47 | 8.82 | 5.86 |

The back thread spent 3.80 and 3.66 ms waiting for compute dispatches,
1.09 and 1.28 ms for gathered invalidations and 0.47 and 0.48 ms for
frame updates in Hyrule Field and Kakariko respectively. These figures
include earlier queued work, the callback and the wakeup. Work on
different threads overlaps. The front thread spent under one microsecond
per list wait getting the copy submitted, then 0.73 to 1.50 ms on
average waiting for completion. A single instrumented run per path
does not establish which path is faster.

### Kakariko Village with ScarletNX

Four consecutive, unlocked, 960-present camera sweeps used the same save, cache directory and Linux binary (SHA-256 `5531017928ad14ac130560127ec58eba516037f9d1f68ec4dacefe4b885a1315`). The host was a Ryzen 7 7840HS and RTX 4060 Laptop GPU with NVIDIA 620.73.04. Each log confirmed ScarletNX for the game. The emulated Vulkan GPU ran at 1× and High accuracy with VSync and GPU thread pinning off. The profile used `EDEN_NX2_GPU_PROFILE=light` and `EDEN_SCARLETNX_PROFILE=1`. Follower trials enabled `EDEN_NX2_RENDER_FOLLOWER`, `EDEN_NX2_RENDER_UNLEND` and `EDEN_NX2_RENDER_UNLEND_MESH`.

| Launch order | Presents/s | Median game FPS | Median frame time (ms) | Median GPU use | Host load at launch and exit |
| --- | ---: | ---: | ---: | ---: | ---: |
| Default 1 | 34.62 | 37.85 | 26.82 | 38% | 2.43 → 4.76 |
| Follower 1 | 35.24 | 36.00 | 26.68 | 38.5% | 4.76 → 6.33 |
| Follower 2 | 34.40 | 35.94 | 26.95 | 39% | 6.33 → 6.73 |
| Default 2 | 34.45 | 37.85 | 26.59 | 39% | 6.73 → 5.93 |

Dividing total presents by total route time gives 34.53 presents/s default and 34.81 follower (+0.8%). The reverse-order pair slightly favoured default. Interpolating the start of the last 600 presents from the samples gives 37.60 and 37.56 presents/s respectively. The pooled median game FPS was 37.85 default and 35.94 follower. Two runs per path support throughput parity in this scene. Host load, shader builds and the point in the village transition varied. These trials do not establish a repeatable speedup or compare CPU backends.

The evidence points to CPU-side synchronization. During the camera sweeps GPU use sampled at 200 ms intervals peaked at 48%. The busiest graphics thread used about 65% of one logical CPU, with less than 0.4% of elapsed time waiting to be scheduled. Across complete ten-second profile windows, front-end waits for the back thread averaged 564 ms/s default and 449 ms/s follower. Fence release waits fell from 146 to 53 ms/s and acquire trigger waits from 185 to 117 ms/s. List synchronization rose from 87 to 116 ms/s and command-list copy waits from 110 to 140 ms/s. These counters overlap. On GPUBack the split wait zone rose from 178 to 624 ms/s. That zone combines empty queues, synchronous lends and joins. Separating those waits and measuring command-list dependencies are the next profiling priorities.

The two follower shutdown reports include loading. They recorded 238,209 and 244,506 lends, 1,073 and 1,085 joins, and 10,135 and 9,389 lent draws against 1,615,596 and 1,702,247 unlent draws. Neither reported blocked entries or arena clock violations. All four start captures showed Kakariko. The logs contained service stubs and unmapped device reads during boot, with no errors logged in the timed intervals. Earlier builds stalled or exhausted ScarletNX fastmem retries during loading and gameplay. This comparison measures completed runs and does not establish general game stability.

## Hyrule Field experiments before the experimental branch merge

The measurements and implementation notes through the end of this page describe earlier revisions of the port. The integration uses the experimental branch's timing, display pacing, GPU pinning, memory tracking and buffer binding implementations.

### Query, fence and buffer-cache batch

The query cache now skips cache lookups when no query has touched the pages (`page_filter.Any`), probes only candidate offsets for short query ranges up to 32 bytes, batches free-list reclamation into stable slots through `query_cache/stable_slots.h`. `FenceManager` wakes its worker thread only while it is waiting instead of notifying after every submit; query bank resets record `ResetQueryPool` into the command stream and reuse spare flush-list vectors. `query_stream` and `query_flush_race` cover stream ordering, duplicate free-list handling, cancellation and flush races.

`BufferCache` batches unpublished command-list page copies per submission through `BufferCacheRuntime::CopyListPageBatch` (`buffer_cache/list_page_copy.h`), coalescing copy ranges, tracking per-page copy stamps and reporting superseded copies; `list_page_copy` covers range splitting, coalescing and replacement. `DownloadRangesMemory` and `DownloadBuffersMemory` group readback copies by source buffer through `ForEachReadbackBatch` (`buffer_cache/readback_batch.h`), preserving within-buffer order and staging offsets (`readback_batch`). `TouchBuffer` records a per-frame LRU tick so repeated touches of a buffer within one frame do not reorder the LRU (`buffer_lru_tick`), and `Fermi2D::Blit` returns early for zero-sized or zero-pitch surfaces (`fermi_2d_blit`). `KeplerCompute` native macro execution batches consecutive `data_upload` methods into one multi-method call on both the front and back paths (`kepler_upload_batch`), matching the existing graphics upload batching.

`RasterizerVulkan::OnCPUWrite` collects untracking page-caching updates from guest threads that do not own the Vulkan scheduler in `VideoCommon::DeferredPageCaching` through `WordManager::ApplyCollectedRanges`, and applies them with `DeviceMemoryManager::UpdatePagesCachedBatch` after releasing `buffer_cache.mutex`. Positive tracking updates stay immediate so pages are never protected late. `DeviceMemoryManager::Unmap` waits after invalidating the range until in-flight deferred updates finish, so an untracking update cannot be applied to unmapped backing. Tests `MemoryTracker: Deferred page caching untracks in order and tracks at once` and `Device unmaps wait for deferred page count changes` cover the ordering.

`GpuSplit::BackLoop` handles `Wrap`, `Engine`, `StateMethod` and `StateBlock` ring entries inline on the unprofiled plain replay path instead of calling the out-of-line `ExecuteImpl` dispatcher for every entry. When the back thread catches up to its available snapshot, it reloads newly published words and flushes the consumed position, notify and idle-hook work at that boundary before continuing; the profiled and repeat-verify paths still call `Execute`. The `GpuSplit back loop replays inline state entries across published batches` test covers state runs, state blocks and separately published batches.

### Uniform bank checks

`UniformGpuCheck` caches the GPU-modified query for each graphics uniform slot against channel, device address, size, memory map serial and GPU epoch. Uniform bank checks only run for 64 KiB banks on native tiling, remember per-frame checks, and skip byte comparisons on pages the memory tracker already marks CPU-modified. `StagingBufferPool::AreRegionsActive` no longer refreshes active regions redundantly.

### Core timer rescheduling

The hardware timer now replaces its pending one-shot under one queue
lock. `CoreTiming::RescheduleOneShotAt` collects duplicate heap handles
before erasing them and assigns the new deadline a fresh FIFO position.
Rearming and unscheduling compare the cached event address and check
weak ownership on a match. Only dispatch and snapshots need to acquire
a strong reference. This follows therealshulgin's Lichii
PR #3166 and the duplicate removal in Zortos's `8ff6f22848` and
`f690af6489`. The host loop waits on the queue head. An earlier deadline,
an empty queue or an idle waiter triggers a wake. A later deadline lets
the previous wait expire and the thread check the queue again.

`Advance` reads only the queue head after dispatch. `AdvanceEvents` still
finds the earliest one-shot. Both discard due events whose owner expired
so they cannot block later events. Dispatch checks for shutdown between
callbacks. The `[core_timing]` suite covers rearming a running callback,
restored duplicates, equal deadlines, waking a waiting host thread, an
expired owner ahead of a live event and shutdown during dispatch.

On the Ryzen 7 7840HS, 50,000 replacements of the earliest of 14
queued events took 29 ns each in two trials. Separate unschedule and
schedule calls in the same build took 50 and 71 ns. With the earlier
weak-pointer scan they took 96 and 98 ns.

Hyrule Field used ScarletNX AOT, Low GPU accuracy, 1x resolution, BC
compression and the same warm profile. Each backend ran the merged
baseline, the timer change twice and the baseline again. Each trial
covered five 240-present camera sweeps. The steady rate excludes the
first sweep. NVN used unrestricted host imports to hold admission
constant across the comparison. These are diagnostic runs with CPU
counters and frame statistics or light GPU profiling enabled.

| Backend | Whole route before / after (presents/s) | Steady before / after (presents/s) |
| --- | ---: | ---: |
| NVN | 38.33 / 38.08 | 44.60 / 44.30 |
| Emulated | 36.82 / 36.65 | 38.14 / 38.60 |

The measurements do not establish a frame rate gain. The timer change
removes a second lock acquisition and covers two reproducible failures
in the merged baseline. An expired event stalled dispatch, and a stop
request from a callback still allowed the next due callback to run.

The following measurements used an earlier implementation of
`CoreTiming::RescheduleEvent`.

On the Ocarina of Time Hyrule Field route, a three-repeat Low/emulated GPU background run measured a median 28.76 presents/s baseline against 35.33 presents/s with timer rescheduling (warm repeats 28.76/30.70 versus 35.78/35.33; the shared-host spread was 10.15 and 12.70 presents/s). A successful interleaved warm pair measured 36.61 versus 35.15 presents/s (+4.1%); one baseline interleaved trial hit the harness luma checkpoint timeout. Start screenshots show the same Hyrule Field scene.

### Follow-up measurements and remaining gap

A `UniformStreamReuse` rewrite that skipped byte comparisons and refreshed cached slot bytes on tick/size changes was measured and reverted: two matched low-accuracy runs on its build fell from about 39.8 to 18.8 presents/s, while restoring the previously shipped uniform stream path recovered the rate. The retained follow-up build keeps that path, the pipeline-switch delta handoff above, the descriptor-layout checks and the earlier query/fence/buffer-cache batches.

Three warm background trials of the retained build on the RTX 4060 Laptop measured 40.10, 40.46 and 40.67 presents/s, 41.64–41.85 median game FPS, and 23.17–23.91 ms median frame time on the Ocarina of Time Hyrule Field route (Low accuracy, emulated GPU, 1×, warm shared cache), against 38.53 presents/s, 40.00 median game FPS and 24.58 ms on the earlier low baseline, about 4–5.5% more presents/s. `EDEN_NX2_FAST_DRAW_STATS=1` with `EDEN_NX2_TIMELINE=1` on the retained build processed about 50.8k delta draws/s alongside 9.5k state-changed and 10.2k handle-data full draws/s; full draws averaged 13.12 us to prepare against 2.93 us for delta draws, and the timeline showed 11.61 ms front CPU and 18.47 ms back CPU per 24.69 ms frame. Reaching 60 FPS needs 16.67 ms per frame, about 6.5–7.2 ms less than these trials (roughly 28–30% more throughput).

Steady gameplay profiling still attributes most GPU back-thread time to per-draw preparation and replay: full and delta pipeline configuration, uniform binding and bank checks, descriptor and image-view resolution, vertex-buffer and dynamic-state updates, draw recording, compute dispatch, and roughly 20% split wait. Before the page-watch work below, page-protection transitions in `MarkRegionClaim` were about 5% leaf time, and a protect-stats gameplay window recorded about 4,000 calls/s in each direction and 57 ms/s combined protection time. The intermittent Hyrule Field save-load stall (`PollAcquire` on channel 2 waiting for a semaphore) also remains: many otherwise successful trials still need the retry wrapper before reaching the scene checkpoint on this host.

### Delta reuse, handle refresh and storage-binding follow-up

After that retained measurement the delta path validates its own views per `ImageViewBase::serial` instead of invalidating the whole pipeline view cache when any view is touched, keeps own delta state across indexed/array draws and pipeline switches, and refreshes texture handles from changed handle programs. `ValidateDeltaHandles` refreshes direct handle words and handle-program results instead of rejecting the candidate, and `EDEN_NX2_HANDLE_REFRESH` was removed after A/B so the refresh path is always on. The buffer cache now trusts clean tracked banks without comparing their shadow copies, retains single-range storage classification across unchanged binds, caches resolved storage bindings for NVN descriptors, caches host pointers for graphics and compute storage handle slots, fast-paths single-word CPU-dirty and unmodified queries, marks written storage ranges once per submit tick, avoids host-protection changes for host-origin dirty writes, and skips the redundant GPU epoch bump for an already-modified single-word range. Batched two-word state runs become state blocks, non-target feedback views are rejected without loading images, and fast-draw stats report own-delta rejects and state-break reasons.

`EDEN_NX2_FAST_DRAW_STATS=1` gameplay windows after the per-view validation and handle-program refresh showed full draws caused by `state changed` down from about 6.4k/s to 0.7–1.2k/s, own-delta hits up from about 3k/s to 10–12.5k/s, and handle-data full draws at about 1k/s before the refresh path. The last long `verify-low` run checked 288,330 candidates with zero view/sampler mismatches and 3,535 pipeline mismatches (about 1.2%, the same `attribute_types` class as the baseline's 1,516 mismatches in 140,836 checked). A later short verify run checked 190,956 candidates with zero view/sampler mismatches and 2,164 pipeline mismatches.

### Repeatedly cached page protection

Adapted from Lichii PR #3798, `MarkRegionClaim` now keeps a sparse per-page watch state. A page that toggles between cached and uncached repeatedly (eight uncached transitions and a matching host/guest page size) stays protected while uncached instead of being unprotected and reprotected each time; `Adapted from https://github.com/zortos293/Lichii/pull/3798` marks the helper in `src/core/memory.cpp`. `ForEachRegionToProtect` batches consecutive protection changes into one `host_buffer->Protect` call, and `ResetPageWatch` clears the state on mapping, unmapping, `ProtectRegion` and debug-watchpoint removal. `src/tests/core/memory_page_watch.cpp` covers the hold threshold, neighbour pages, guest access through the page table, remap/reprotect resets, watchpoint removal and the two-uncached-call case.

On the OOT Hyrule Field route, the `diag-low` protect-stats window dropped from tens of milliseconds per second in `MarkRegionClaim` (for example 18–68 ms/s in one pre-change run) to mostly 0–12 ms/s (with one 58 ms/s window) in the watch build, with the same numbers of calls and pages per second; the page watch therefore removes most of the host `mprotect` cost. Clean end-to-end `low` runs on the loaded host could not resolve a matching throughput gain: one pre-watch run measured 39.65 presents/s, 43.28 median game FPS and 23.26 ms median frame time, while watch runs measured 39.73/43.28/22.83 and 37.33/41.62/24.33 under 4+ host load average. The short `verify-low` run above passed with the page watch plus the always-on handle refresh, and the new `[core][memory]` tests pass. A later `verify-low` run on the final build checked 413,901 candidates with zero view/sampler mismatches and 4,718 pipeline mismatches; a follow-up `low` rerun during concurrent host activity (load average 5–7, other checkout UI probes running) measured a median 31.59 presents/s across three accepted runs against 32.25 for the pre-watch binary, with host variability still dominating.

### Kakariko Village before the experimental branch merge

On 2026-12-29, four back-to-back runs used the same Linux `eden-cli` binary (SHA-256 `e5b088e0e12dad1d3c44d08c02d02a3ccfe36cc4120b1681ffe6a3273e74af82`), Ryzen 7 7840HS, RTX 4060 Laptop GPU and NVIDIA 620.73.4.0. The benchmark used `oot-kakariko-village-01`, emulated Vulkan, High accuracy, default fence behavior, unlocked presentation, a shared warm cache, light GPU profiling and no GPU thread pinning. Only the follower runs set `EDEN_NX2_RENDER_FOLLOWER=1` and `EDEN_NX2_RENDER_UNLEND=1`. Mesh posting used its default. Each trial panned the camera for 240 frames.

| Run order | Presents/s | Median game FPS | One-minute host load, start to end | Lends | Unlent draws | Lent draws |
| --- | ---: | ---: | --- | ---: | ---: | ---: |
| Default 1 | 30.01 | 25.97 | 3.67 to 7.43 | — | — | — |
| Follower 1 | 31.00 | 33.93 | 7.43 to 9.32 | 189,454 | 1,060,387 | 2,111 |
| Follower 2 | 34.18 | 33.94 | 9.32 to 9.39 | 181,748 | 1,026,345 | 1,743 |
| Default 2 | 27.56 | 23.95 | 9.39 to 6.85 | — | — | — |

The follower took 14.763 seconds for 480 frames (32.51 presents/s), compared with 16.703 seconds for default (28.74 presents/s). The measured gain was 13.1% overall, with gains of 3.3% and 24.0% in the two pairs. Host load and checkpoint timing varied. Two trials per mode in one scene support keeping the feature opt-in.

Lend and draw counters cover the entire run including boot. Both follower runs reported zero blocked entries, lent clears, unowned arena stamps, moved batch stamps and out-of-order mappings. All four start frames showed the village with differences in fade and HUD timing. Mean luma was 0.444–0.520, with no magenta pixels and under 0.25% near-black pixels (all channels below 8). Each log contained an unimplemented service call, a network service stub and 16 unmapped device reads. The checkpoints alone do not establish visual equivalence or rule out intermittent stalls.

Compute dispatch, DMA and surface copies still use synchronous lends. Moving compute work requires snapshotting dispatch parameters and descriptor pools and keeping pipeline lookup and resource lifetime safe across both threads. Query flushes still need to publish pending guest results.

### Lichii port branch

The `perf/lichii-port` branch combines Eglantine's `perf/oot-hyrule-field` work, the opt-in SPSC render follower foundation and render-view/unlent clear packets, and further ports from Lichii nightly `9ab2c94d857e1bf34658abda442d7098045848f7`.

`GpuSplit::MaybeStart` now runs the split at High GPU accuracy and with safe DMA reads. `DmaPusher::FlushCachedCommands` waits for the caches on the back to write command-list pages the texture or query cache holds, and `RasterizerVulkan::MayHoldImagesOrReports` answers which pages those are. The split tracks the GPU and DMA accuracy settings and drains once when they change. Fenced semaphore releases are considered known queued writes; `GpuSplit::LandAcquiredReleases` waits for pending fences only when a later guest-memory read or write overlaps an async release, and the engine and macro DMA paths call it before touching those words. Adapted from Lichii commits `93d939430a` (Zortos, PR #1808) and `bbb41c7972` (Zortos, PR #3816).

VTX-HLE now pauses speculative NVIDIA shader warmup workers when cached programs cover every request and in full play frames, matching Lichii `06dce4860d` (Zortos, PR #4169); releases NVN display slots immediately when the speed limit is disabled instead of holding the previous slot for one 60 Hz period, matching Lichii `798770d201` (Zortos, PR #4153); permits NVIDIA GPL fast-link preloading with a driver pipeline blob, matching Lichii `9a720186d8` (Zortos, PR #4170); and runs 23 NVN buffer-builder, texture-builder, texture-view and device image-handle calls as guest-local thunks without an SVC, matching Lichii `e4892a73fd` (Zortos, PR #4188).

The branch also brings in the broader Lichii performance stack: the `BufferArena`/`CommandArena`/`ArenaClock` command-capture path and `VertexBindTracker`, activated with the render follower or `EDEN_NX2_BUFFER_ARENA=1` (Lichii PRs #2425 and #2449, plus #3578 by wangdage); the `render_uniform_pool`, 16 MiB `render_inline_ring`, `StreamRing` epochs and full `StagingBufferPool` request/retirement path with deferred stream uniform capture in graphics and compute pipelines (Lichii PR #3246 by Zortos); the `Nx2MayBeGpuWritten` range check and `GraphicsPipeline` stage bitmasks (PR #3246); GPU and guest core pinning with the `pin_gpu_threads` setting, including the four-core SMT back-core reservation (Lichii PRs #769 by Marc Stampfli, #2667 by Daniel Jesus Martin Flores and #3219 by Zortos); FrontQmd release valuation with `FrontQmdView`, `Nx2DrainCheck`, own-table QMD scheduling and `EDEN_NX2_DRAIN_CHECK` (PR #1821 by Zortos); `FrontSleep` wake gating (PR #4118 by st0vE); and the NVN-covering PGO profile with the CI `-static-func-full-module-prefix=false` flag (Lichii/Eglantine PGO work by kraibse).

The GPUBack and buffer-cache slices adapted from Lichii PRs #3229, #3231 and #3246 by Zortos add generation-stamped `UsageTracker`, `StreamRing`-aware uniform reuse, 512/1024-entry Fibonacci-hashed `MemoryManager` TLBs with `GpuToCpuSpan`, `MemoryTracker` serials and `CleanSince`, `BindMemoSyncHit`, `native_checked`, compute bind memos, expanded upload/find/range memos, `known_single_range` storage bindings, whole-buffer usage lifetime tracking for buffers without recent uploads, and a cached single-page `WriteBoundConstantBuffer` path. Native uniform banks also track the bound buffer `creation_id`, cache a whole-bank AVX2 hash (`BufferHashBytes`) and coalesce contiguous changed pages into one `MarkRegionAsHostModified` range; a matching whole-bank hash skips the per-page shadow comparison while Eglantine's AVX2/AVX512 comparisons and draw-ticket dedup remain in place. The Hyrule Field handoff's front work adds packed per-method 3D front metadata, a structural negative cache for ineligible `DmaForward` plans and position-indexed constant-buffer overlay lookup; its P1 change makes the sampled-binding memo validate and update per slot while keeping the full-memo fallback, P4 caches resolved `VkImageView`/`VkSampler` handles plus rescaling/rectangle flags in that memo with `ImageViewBase` serial validation, and P6 extends reuse to handle-program descriptors. `HandleProgramSnapshot` records evaluated cbuf bindings and memory reads with host pointers, and the memo validates and updates those snapshots alongside TIC/TSC bytes and view serials; handle-program entries also carry their delta refresh metadata. Non-unlent `PreparedBinding` draws defer stream uniform resolution to GPURender: `ConfigureImpl`/`ConfigureDelta` capture deferred uniforms in `PendingDeferredUniforms`, `ConfigureDraw` copies descriptor entries and allocates a fresh descriptor-buffer slot for a deferred binding, and `RecordPreparedBinding` resolves uniforms and writes the descriptor buffer on GPURender; draws that cannot defer resolve immediately, and the inline ring is held until resolution completes. The unlent direct-draw path (`GraphicsPipeline::BackHalf`, `ConfigureBack`, `ConfigureRender`, `UnlentDraw` posting through `BufferArena` and deferred uniforms) is present behind `EDEN_NX2_RENDER_FOLLOWER=1` and `EDEN_NX2_RENDER_UNLEND=1`, off by default; full fast draws are disabled while unlent draws run as in Lichii, and the first follower-enabled trial with unlent draws now completes the scene checkpoint and measure without the earlier guest exception. Both modes remain opt-in.

The new tests cover render follower ordering, render-view packets and unlent clears, the NVN warmup pause, present slot periods, NVN guest builder calls, `StreamRing`, staging retirement and the staging failure log, GPU-written range checks, core pinning plans, QMD own-table/attempt scheduling and front QMD view, FrontSleep wake gating, handle-program snapshots, whole-bank hashing and the existing `nx2_render_follower` and `nx2_render_view` suites. `BlockOfCode::IsHalfFull` now measures compiled block code after the prelude instead of treating the prelude as filled code, which fixes the dynarmic jit-ahead tests; the positive NVN GPL warmup cases set the Mario Kart World title id so the NVIDIA full-frame pause remains covered by its own test.

On the RTX 4060 Laptop / Ryzen 7 7840HS host, the pre-follower High-accuracy emulated OOT Hyrule Field run measured 32.20 presents/s and 28.9 ms median frame time on its warm trial (35.9 median game FPS), against 21.68 presents/s and 42-48 ms on the v1.2.1 High baseline. Later warm trials with the expanded stack measured 30.68 and 30.10 presents/s (31.8 and 33.2 ms median, 30.0 and 29.9 median game FPS); a later two-trial run during host load average about 7-9 measured 17.12 cold and 24.38 presents/s warm (26.1 and 36.3 ms, 16.0 and 24.0 median game FPS). Kakariko Village measured 34.30 and 34.49 presents/s on two warm trials (27.7 and 26.6 ms median, 33.9 and 37.9 median game FPS) under the same loaded host. The pinning plan no longer reserves a render follower core when the follower is off. VTX-HLE Hyrule Field measured 29.41 presents/s and 21.5 ms median frame time on the cold trial and 27.38 presents/s and 21.6 ms on the warm trial, against the v1.2.1 warm average of 26.30 presents/s.

Unit tests passed for `[nx2_render_follower]`, `[nx2_render_view]`, `[nvn][program-warmup]`, `[nvn][present]`, the NVN guest builder bridge case, `[video_core]` (418 cases, 69,037,809 assertions), `[texture_handles]` (20 cases, 424 assertions including the new handle-program snapshot case), `[buffer_hash]` (29 assertions), `[formal]`, and the new FrontSleep, native QMD, core pinning, GPU-written range and staging tests. A follower clear-only verify run (`EDEN_NX2_RENDER_FOLLOWER=1`, `EDEN_NX2_SAMPLED_BINDINGS=verify`) passed the Hyrule Field checkpoint at 13.93 presents/s and 39.6 ms median frame time (16.0 median game FPS under host load), reported 29,835 verified sampled-binding hits in 65,536 eligible draws without mismatch logs, and exercised the GPURender deferred-uniform `PreparedBinding` path without a guest exception. A clear-only follower run (`EDEN_NX2_RENDER_FOLLOWER=1`, unlent draws off) passed the Hyrule Field checkpoint at 13.77 presents/s on its cold trial with 37,217 unlent clear packets and 0 lent clears; the earlier black-world frame was traced to clearing forwarded back-side flags without unlent draws and is fixed by gating that clearing to unlent draws. The unlent-draw opt-in completed two trials with fast draws disabled: 12.72 presents/s cold and 27.54 presents/s warm (44.5 and 33.2 ms median, 11.0 and 29.9 median game FPS) with 923,536 packets and 287,473 overlapping entries, without the earlier guest exception. A paired sequential run on the quieter host measured the default path at 15.47 cold / 32.16 warm presents/s (32.8 / 30.1 ms, 12.0 / 32.9 game FPS) against follower+unlent at 15.03 cold / 25.21 warm presents/s (37.9 / 36.1 ms, 18.0 / 26.9 game FPS), so the follower and unlent draws stay opt-in by default. The full `run-tests.py` run reports 2,528 passed, 0 failed and 11 skipped across four parts.

Intentional differences from Lichii include the opt-in defaults for the render follower (`EDEN_NX2_RENDER_FOLLOWER=1`) and unlent draws (`EDEN_NX2_RENDER_UNLEND=1`) and PGO builds reading `eglantine.profdata` only when CMake is configured with the documented PGO flags.
