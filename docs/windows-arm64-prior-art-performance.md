# Performance lessons from Longshot and Savage Wind for the Windows ARM64 port

What two other native Switch ports do on Windows Vulkan that bears on the frame cost of this port, and how much of each finding holds on Windows ARM64 and the RTX Spark N1X. It extends the [earlier Longshot comparison](longshot-windows-arm64-research.md), which covers synchronization, address tables, memory generations, test discipline, audio and mesh fallbacks; those six points are not repeated here.

**Everything below is a reading of source and documentation, compared on 2026-11-28. Nothing was run.** Each row is a candidate or a question, not a finding of this project: it goes through the [workbook's ladder](n1x-performance-workbook.md#the-ladder) like any other, and an answer moves to its `docs/reference/<subsystem>.md` entry.

## Sources

| Project | Read at | What it is | Licence | Use |
|---|---|---|---|---|
| Longshot | `4a266e78e` (local `~/repos/Longshot`) | The same game, Ocarina of Time on NVN2, lifted to x86-64 and replayed on Vulkan with host-pointer imports and mesh shaders | GPL-3.0-or-later | Design and facts only; no code into this MIT repository |
| Savage Wind Recomp | `8b473e8` (local `~/repos/SavageWindRecomp`) | Breath of the Wild on Switch 1 NVN, lifted to x86-64, Vulkan on Windows and Linux | MIT | Code may be adapted with attribution; check `docs/third-party.md` there for what it vendors |

Longshot shares the game, so its facts about what the game does with memory and render targets apply directly; check them against v131072 before relying on a detail. Savage Wind shares only the platform and the NVN-on-Vulkan problem, so its game-specific numbers do not apply.

Paths in the tables are in those checkouts, not this one.

## Where this port already stands

This page was written against this worktree (`nxnative-win-integration`, branch `test/windows-arm64-f856c78d`). The workbook, the earlier Longshot comparison, `n1x_probe.c`, `shadow_replay` and the forest campaign tooling were written in the baseline checkout (`nxnative`, on `main`) and copied here on 2026-11-28.

In this worktree, as read on 2026-11-28:

- The guest block is reserved with `VirtualAlloc2` and `MEM_WRITE_WATCH` (`dm/windows/tools/m2_host.c`), and a watcher stamps dirty pages with a sequence number (`m2_texture_watch.inc`). So write-watch works with this reservation on the N1X.
- Its rendering reference records that a fenced shader write to a 16 MiB imported allocation reported zero dirty pages: write-watch does not see GPU stores.
- Sampled-texture validation already reuses earlier matches where no write was reported.
- The frame is still per-draw: each draw is submitted and fenced, attachments are compared against guest bytes and written back, and block-linear data is deswizzled each time. Its phase split of steady forest frames put 414 of 681 ms in the fence wait.
- Its stack samples still find `VirtualQuery` under `dm_guest_range` during draws.

The status column below uses this state.

## Findings

Transfer to ARM64: **holds** means nothing about the CPU architecture or the N1X is involved; **re-measure** means the mechanism holds and the number does not; **unknown** means the source's evidence is from hardware or a driver this port does not run on.

### Who owns a render target's pixels

| # | Finding | Source | Status here | ARM64 / N1X |
|---|---|---|---|---|
| 1 | A drawn image may hold the only copy of its pixels. Only a later buffer write to its bytes, ordered after the draw, hands ownership back to guest memory | Longshot `gpu/vk/gpu_write_history.h` | Not done: every draw's targets are diffed and written back | Holds. It is a rule about the game and NVN, not the host |
| 2 | Write-back to guest memory is the exception: textures of 1 MiB or less with a mip chain, two frames after the draw, and only into memory that is still zero or still holds the previous write-back | Longshot `gpu/vk/drawn_writeback.h` | Not done | Holds |
| 3 | The exception exists because the terrain bakes each chunk's normal tile on the GPU (260×260 RG8, nine levels) and later moves the tiles with a CPU copy. Without it the ground is garbled until a restart. Old texels written over newer CPU data crashed the game, hence the "still as the draw left it" test | Longshot, same file | The whole-plane writeback covers it today; any narrowing must keep this case | Holds; same game |
| 4 | An explicit readback (`nvnBufferInvalidateMappedRange`) waits only for the part that writes its range. The 0x3980-byte culling camera block is read without waiting: the game reads it straight after submitting the work that fills it | Longshot `docs/dev/reference/threads.md`, `gpu/vk/readback_late.h` | Not applicable while replay is synchronous | Holds as a design rule; its saving was measured on a Steam Deck |

Longshot can apply rule 1 because its lifted stores mark each written page. This port runs the guest's stores natively, so it needs write-watch for CPU stores and its own record of GPU stores (findings 7 to 11).

### Transient render targets

| # | Finding | Source | Status here | ARM64 / N1X |
|---|---|---|---|---|
| 5 | The game makes a frame's targets one after another in a scratch heap, so their addresses shift each frame and each looks new. Each character near the camera gets a depth map whose side changes every frame (397, 439, 479…), so a pool keyed by shape never matches | Longshot `gpu/vk/target_pool.h`, `dead_targets.h` | Matches the workbook: 56,312 sampled allocations over 48 presents, `vkFreeMemory` 13.6 ms for the D16 class | Holds; same game |
| 6 | The answer there: a pool of dead targets with an 8-present idle limit, a missed shape taking a pooled allocation by size (at least its size, at most 1.5×, never a dedicated allocation), a target counted dead once other targets have drawn over its storage from another start, and release only when the GPU is past its last use | Longshot `target_pool.h`, `target_overlap.h`, `dead_targets.h` | The Slab candidate is the nearest thing; it moved pixels | Mechanism holds. Pool bounds (256 to 768 MB) were sized for discrete cards: re-measure |

### Seeing what the CPU wrote: write-watch

| # | Finding | Source | Status here | ARM64 / N1X |
|---|---|---|---|---|
| 7 | A look-only `GetWriteWatch` costs about 0.6 µs a call; one that resets costs 10 to 15 µs plus about 1 µs per MB covered. So look first and reset only the spans that were written | Savage Wind `runtime/nvn/vulkan/exec.c` (heap copy comment) | The watcher here queries with reset and keeps its own stamps | Mechanism holds. Costs are from x86-64: re-measure |
| 8 | The flags are one per page and a resetting query clears them for every other reader. Each page has one owner; partial pages at either end of a texture are always hashed; whoever resets a page it does not own hands the result to the owner; flags are reset before the storage is read, so a write after the read shows again | Savage Wind `runtime/nvn/vulkan/textures.c` (`TWW` block) | The watcher here avoids the sharing problem with one watcher and sequence stamps. Its "observation before staging" rule is the same ordering | Holds |
| 9 | That scheme has a game-free fuzz test against a model of the flags: no texture reported unchanged has different contents, no reset hides a write from another reader, no page has two owners | Savage Wind `tools/test_tex_write_watch.py` | No equivalent model test found | Holds; the test needs no Windows |
| 10 | GPU stores set no flag. Ranges shaders store to are tracked separately and always read in place | Savage Wind `exec.c` (`gw` set) | Confirmed independently on the N1X (zero dirty pages after a fenced shader write) | Holds; measured here |
| 11 | On a write-watched reservation each `VirtualQuery` took about 0.7 ms and held up the renderer's `GetWriteWatch`: frames of up to 1.5 s | Savage Wind `runtime/collectibles.c` | Range-check caching exists, but draw-time samples still land in `VirtualQuery` | Unknown cost on ARM64; the remaining draw-time queries are worth timing with write-watch on and off |

### Submission and threads

| # | Finding | Source | Status here | ARM64 / N1X |
|---|---|---|---|---|
| 12 | Submissions are numbered and one timeline semaphore signals each number. An NVN fence waits for a number; a resource is destroyed once its number completes | Savage Wind `runtime/nvn/vulkan/vk.h`, `textures.c` | Per-draw submit and fence | Holds: Vulkan 1.2 core, and the N1X driver reports 1.4 |
| 13 | A submission is cut into parts at render-pass ends (from 120 draws, at 512 at most; the first from 32) and each part is submitted as it ends, so the GPU starts while the rest is recorded | Longshot `threads.md` | Not done | Mechanism holds; the thresholds are tuned on x86 desktops |
| 14 | Before replay leaves the game's thread, three orders must hold: nothing the replay reads comes from live guest memory (captures at submit); texture and sampler registrations are queued in order with the submits; a cross-queue `WaitEvent` is honoured per queue | Longshot `architecture.md`, "Rules from MKW" | Trivially true while replay is synchronous | Holds; these are properties of the game |
| 15 | A clear after draws, or a draw that samples a target its pass already wrote, gets a pass of its own | Longshot, same section, rule 5 | Not checked | Holds |
| 16 | Things measured and found not to shorten the frame: recording ahead of the game's frame signal, answering the game's frame wait early (shadows flickered), more presents ahead | Longshot `architecture.md`, "What does not shorten the frame" | Not reached | Holds as reasoning about the game's frame; the timings are x86 |
| 17 | Splitting replay over threads lost: parallel segment recording 10 to 35% on every PC tried (Longshot); a descriptor-set worker 3 to 9%, and scheduling the game's threads natively within noise (Savage Wind) | Longshot `threads.md`; Savage Wind `docs/PERF-RENDER-THREAD-SPLIT.md`, `PERF-GAME-THREADS.md` | Not attempted | Re-measure. The hand-off cost is architecture-neutral, but both results come from 4 to 8 core x86 CPUs where the game's threads compete for cores. The N1X has 20 |
| 18 | What paid instead was making the one render thread cheaper: a retrained PGO profile 9 to 13%, small per-draw fixes 2 to 6%, each behind one bit of a mask so one process can A/B them, each with a game-free test | Savage Wind `docs/PERF-CPU-MASK.md` | `DM_M4_*` switches exist per feature | The method holds. The gains are x86 and from a renderer already near 150 fps. PGO with the ARM64 MSVC or clang toolchain is untried here |

### Timing the game reads

| # | Finding | Source | Status here | ARM64 / N1X |
|---|---|---|---|---|
| 19 | The game's resolution controller reads GPU timestamps. Given the replay's wall clock it sees the replay's lag and drops to its floor. Longshot reports time since the frame's present, scaled by 0.1 | Longshot `architecture.md`, rule 4; `gpu/vk/vk_replay.cpp` | Windows `ReportCounter` samples the synchronous replay boundary, which includes CPU replay and fence waits. The Mac host met the same floor ([game note](../dm/games/0400486024DEC000/README.md#dynamic-resolution)) | Holds. Check which resolution the Windows runs render at before comparing pixels or timings between builds |

### Memory and the NVIDIA driver

| # | Finding | Source | Status here | ARM64 / N1X |
|---|---|---|---|---|
| 20 | A host-pointer import that failed is not tried again for 2 s: each attempt cost 7 to 130 ms and was repeated about 40 times a second | Longshot `gpu/vk/import_hold.h` | The workbook found a rejected import leaves later allocations in its heap failing | Mechanism holds; the N1X behaviour is its own and already partly measured |
| 21 | One host-visible heap can be full while the total has room; the driver then refuses every submit with out-of-device-memory. Buffers are made within their own heap's budget, and a refused submit is retried after the GPU's earlier work finishes | Longshot `architecture.md`, "Each heap's budget" | Not handled | Unknown. Seen on AMD's 256 MB window; the N1X reports a 64 GiB device-local and a 31.25 GiB shared heap, so the shape differs |
| 22 | NVIDIA's Windows driver backs device-local memory with committed system memory: a 3,120 MB copy added the same to private bytes | Savage Wind `exec.c` (heap copy comment) | The runner guards 5 GiB of commit | Unknown. Measured on a discrete RTX 3060 on x86-64; a unified-memory SoC may account differently. One allocation and a private-bytes reading settles it |
| 23 | Windows grows a managed page file as commit nears the limit, so a limit read at one moment is not the one a commit fails at | Longshot `gpu/vk/commit_room.h` | The guard reads the limit of the moment | Holds; it is Windows, not the CPU |
| 24 | On integrated GPUs neither project keeps a VRAM copy of guest pools: the import is already the GPU's memory | Longshot `device_policy.h` (`mirrors`); Savage Wind `exec.c` | Import in place is the fast path | Unknown. The N1X exposes no memory type that is both device-local and host-visible, so "the import is GPU memory" is not established there. This is workbook question 2 |
| 25 | Without a `VK_NV_device_diagnostic_checkpoints` marker before each draw, Longshot lost the device on every run on NVIDIA. The race the markers hide was never found | Longshot `device_policy.h` (`nv_checkpoints`) | Not used | Unknown on the ARM64 driver. Worth knowing if device loss ever appears |
| 26 | NVIDIA's shader disk cache defaults to about 1 GB and is trimmed as it is written; pipelines it drops compile again in play. Longshot reads and raises the limit through NvAPI | Longshot `gpu/vk/nvidia_cache_limit.h` | The offline library is small today | Unknown. Whether the ARM64 driver ships NvAPI and the same default is unverified |
| 27 | NVIDIA hardware returns zero for an out-of-bounds texel fetch, as the console does; other vendors need a guard in the shader | Longshot `device_policy.h` (`fetch_bounds`) | The backend accepts only NVIDIA | Likely holds (measured on an RTX 3090, x86-64). It matters only if another vendor is ever admitted |

### Windows scheduling

| # | Finding | Source | Status here | ARM64 / N1X |
|---|---|---|---|---|
| 28 | On a hybrid CPU the render thread on an efficiency core gave 48.7 fps against 60 on a performance core. Longshot keeps one core of the fastest `EfficiencyClass` away from the game's threads for it | Longshot `host/hos_thread.c` | The workbook decided on no pinning work | Re-measure. The API is the same and the N1X reports two classes, but the gap between its classes is not Intel's |
| 29 | A helper thread that slept 20 to 25 times a frame let the CPU's clock control slow every core (15 fps against 48 when kept spinning). Longshot spins 10 µs, then waits with `WaitOnAddress` | Longshot `threads.md` | Not reached | Unknown. The API holds; the power behaviour was an Intel desktop's |
| 30 | `timeBeginPeriod(1)` and high-resolution waitable timers for frame pacing | Longshot `host/hos_main.c`, `hos_thread.c` | The audio sink already uses a high-resolution timer | Holds |

## Does this hold on ARM64?

Mostly, because almost none of it is about the CPU. Sorted by what the finding rests on:

- **The game and NVN** (1 to 5, 14 to 16, 19): holds. The guest code is the same AArch64 the console runs, and Longshot runs the same title.
- **Windows itself** (7 to 12, 23, 30): holds. Write-watch, timeline semaphores, `WaitOnAddress`, `EfficiencyClass` and the timers are the same API on ARM64, and Windows ARM64 uses 4 KiB pages like x64, so page-granular schemes carry over unchanged. Write-watch on this port's reservation is already working on the N1X.
- **Numbers** (6, 7, 13, 17, 18, 28): the mechanism holds, the figure does not. Every percentage and microsecond in both projects was measured on x86-64, mostly on discrete GPUs.
- **The NVIDIA driver and memory layout** (21, 22, 24 to 27, 29): unknown. The evidence is from x86-64 desktop drivers and discrete cards. The N1X runs a different driver build on a unified-memory SoC with a heap layout neither project has seen.

Three things change because this port is ARM64, and neither source can speak to them:

1. **How CPU writes are seen.** Both projects lift guest code and could instrument its stores; Longshot does. This port runs the stores natively, so write-watch plus a host-side record of GPU stores is the only way, and it is page-granular where Longshot's marks are also page-granular but exact about who wrote.
2. **Memory ordering.** x86-64 is strongly ordered; ARM64 is not. A lock-free table that works there by accident (a plain load racing a plain store) can fail here. Longshot's `page_marks.h` states its acquire and release orders explicitly; any scheme adapted from either project needs the same care, and a test under contention on ARM64.
3. **Host writes into guest memory.** Stores made by the kernel on the host's behalf (a file read straight into a guest buffer) are not covered by anything read here. Whether write-watch reports them should be checked with a fixture before a dirty-page proof relies on it.

## Suggested order

Each step is one question for the ladder, cheapest rung first.

1. **Time the remaining draw-time `VirtualQuery` calls** with write-watch on and off (finding 11). An archive re-read may already answer it.
2. **Write the write-watch model test** (finding 9) for `m2_texture_watch.inc`, covering resets, GPU-store invalidation and mapping epochs.
3. **Drop the per-draw fence** for the timeline-number model (finding 12), keeping the synchronous path as the reference.
4. **Narrow the writeback** to the small mip-chained case (findings 1 to 3) behind a switch, with the terrain normal tiles as the acceptance scene.
5. **Pool dead targets by size** (findings 5 and 6), judged by pixels as the Slab candidate was.
6. **Check the rendered resolution** (finding 19) before any further paired timing.
7. Leave threads, pinning and PGO (17, 18, 28) until a frame is fast enough for them to show.
