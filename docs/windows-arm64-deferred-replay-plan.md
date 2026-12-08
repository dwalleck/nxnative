# Windows ARM64: from synchronous to deferred replay

A plan, not a record of work done. Written 2026-11-29 against `consolidate/windows-arm64` at `11fbad8f`. It traces one draw through the Windows Vulkan backend and through the Mac Metal backend, names the differences that cost time, and proposes the order in which to remove them. Line numbers are from that commit and will drift.

Related: [the port page](port-windows-arm64.md), [the N1X workbook](n1x-performance-workbook.md), [prior art from Longshot and Savage Wind](windows-arm64-prior-art-performance.md), [the game note](../dm/games/0400486024DEC000/README.md#windows-arm64-bring-up-experimental).

## Why this, and why now

- A neutral Kokiri Forest frame takes about 7 s on N1X; the Mac holds 16.7 ms. The experiments since the merge each address 2–14% of the frame (sampled-image frees about 7%, all staging copies about 12–14%).
- A present has roughly 1,200 draws, so 7 s is about 6 ms per draw. Every draw pays a fixed sequence of copy, submit, wait, read back and compare. That sequence is the design of the M4 backend ("Draws and compute dispatches are synchronous and staged"), not a defect in any one step.
- The Mac backend pays none of those per draw. Nothing below is new invention: each stage copies a mechanism the Mac backend already has, adapted where Vulkan or Windows differs.

**Not yet measured:** the share of a neutral frame spent in fence wait, readback and target compare on the merged build. Stage 0 measures it. If GPU time itself turns out to be most of the 7 s, stop and reconsider before Stage 1.

## One draw on Windows today

All of this runs on the guest thread that called `nvnQueueSubmitCommands`, under the global `submit_lock`.

1. **Record.** `nvn_command_*` in [m4_draw_state.inc](../dm/windows/tools/m4_draw_state.inc) appends records to the game's command memory. Nothing runs on the GPU. This half already matches the Mac.
2. **Submit.** `nvn_queue_submit` in [m3_services.c](../dm/windows/tools/m3_services.c) (line 3418) walks the records inline through `submit_piece`. State records go to `draw_reduce`; each draw record calls `draw_replay_indexed` or `draw_replay_mesh`, which runs the draw to completion before the next record is read. The guest thread does not return until every draw has finished on the GPU. A worker thread exists (`queue_worker`, line 3298) but only for queues parked on an event wait.
3. **Prepare from guest memory.** [m4_guest_resources.c](../dm/windows/tools/m4_guest_resources.c) turns the bound NVN objects into CPU pixel and byte spans: attachments are decoded from block-linear guest storage into linear planes (`attachment_pixels`, line 964), sampled textures are decoded or matched against a snapshot, buffers are resolved to host pointers. The interface to the Vulkan layer ([m4_draw.h](../dm/windows/tools/m4_draw.h), `struct dm_m4_draw_info`) is "pixels in, pixels out": every attachment is a `dm_m4_draw_mutable_pixels` span, with an optional token that proves the retained copy is still exact.
4. **`dm_m4_draw_submit`** in [m4_draw_submit.inc](../dm/windows/tools/m4_draw_submit.inc) (line 1177), once per draw:
   - resets the one command buffer and plans one staging buffer;
   - copies global memory that is not imported (`gmem_upload`), every bound buffer (`upload_buffers`, line 902) and every vertex stream (line 1342) into staging;
   - uploads each attachment's pixels into its image unless the token matched (`upload_target`), and uploads non-resident sampled images;
   - records one render pass with one draw, then a copy of every written attachment back to staging (`readback_target`, line 1420);
   - `finish_recording` (line 839) submits and blocks in `WaitForFences` (line 879);
   - compares the read-back pixels with the inputs (`changed_target_aspects`), copies changed planes out (`download_target`), copies written buffers back (`download_buffers`).
5. **Write back.** `dm_m4_guest_resources_writeback` (line 2148) re-encodes changed attachment rows into block-linear guest storage.

So guest memory is the authority for everything, and each draw is made consistent with it before the next one starts.

## One draw on the Mac

Sources: [hle_nvn.c](../dm/gfx/nvn/hle_nvn.c), [nvn_queue.inc](../dm/gfx/nvn/nvn_queue.inc), [nvn_mtl.m](../dm/gfx/nvn/nvn_mtl.m), [nvn_rec.h](../dm/gfx/nvn/nvn_rec.h), [nvn_dirty.c](../dm/gfx/nvn/nvn_dirty.c).

1. **Record.** `rec()` (hle_nvn.c line 1403) appends to the game's command memory. Binding a render target, clearing or copying into a texture also stamps a "GPU-written span" over its storage (`mtl_tex_gpu_written`).
2. **Submit.** `nvn_queue_submit` (nvn_queue.inc line 329) copies the records into a heap job, snapshots the texture and program objects they name, and returns. `nvnQueueFlush` does nothing. Present enqueues a node and returns.
3. **Replay thread.** "NVN queue replay" (nvn_queue.inc line 147) takes ready nodes in order. An unresolved wait parks that NVN queue, never the CPU. One Metal command buffer per submitted node, cut every 64 draws; the game makes 22–30 submissions a frame.
4. **Buffers.** Each pool is wrapped once, at creation, in a no-copy buffer (`pool_buf`, nvn_mtl.m line 5307); pools of 256 MB or more are wrapped lazily in 16 MB chunks. A binding is `gpuAddress + (addr - base)`. No per-draw copy, except uniform shadows of at most 64 KB when the same submission also updates them.
5. **Sampled textures.** Uploaded at first use, cached by serial across frames. Pages are write-protected after upload; a fault stamps a generation. A later use compares stamps and re-uploads only written layers and levels.
6. **Render targets.** The host texture is the authority while its span is GPU-written and not rewritten by the CPU (design note at nvn_mtl.m line 5152). Most targets sit in pools the CPU cannot access and are never written back. For CPU-readable storage, a GPU kernel stores the written region into the pool in the same command buffer (`gsb_store`), with no CPU readback and no wait. The earlier CPU-readback design was removed on 2026-11-10.
7. **Results.** Counters, timestamps, events and occlusion results are queued during replay and written into guest memory from the commit's completion handler. Fences are logical receipts; a guest `SyncWait` blocks only until its receipt is published.
8. **Blocking.** No `waitUntilCompleted` in a steady frame. The CPU waits on the GPU only when the game asks (SyncWait, Finish), when the CPU must read something the GPU wrote (an indirect count, `ReadTexels`), or on present back-pressure.

## The differences that cost time

| | Mac | Windows today | Removed by |
|---|---|---|---|
| Who replays | A dedicated thread; submit returns at once | The guest thread, inline, under a global lock | Stage 4 |
| GPU work per fence | One command buffer per submission, cut every 64 draws | One command buffer, one fence wait per draw | Stage 3 |
| Drawn pixels | Stay in the host texture; GPU-side store only for CPU-readable storage | Uploaded before, read back after, compared and re-encoded on the CPU every draw | Stage 1 |
| Buffers and global memory | Whole pools wrapped once | Up to 256 import windows; the rest copied per draw | Stage 2 |
| Sampled textures | Cached by serial, invalidated by page stamps | Keyed cache with byte comparison and trimming; about 1,100 created and destroyed per neutral frame | Stage 5 |
| Guest-visible results | Written at completion | Written before the next record is read | Stage 4 |

## What cannot be copied as it is

- **CPU writes.** The Mac write-protects pages and takes a fault. Windows has `GetWriteWatch` on the whole guest block already ([m2_texture_watch.inc](../dm/windows/tools/m2_texture_watch.inc)); it costs no fault and serves the same purpose.
- **GPU writes set no write-watch flag.** [Recorded in rendering](reference/rendering.md#alternating-sampled-textures-on-windows-vulkan): a fenced shader wrote imported memory and the driver reported zero dirty pages. The Mac has the same gap and closes it with bookkeeping: per-submission records of what the GPU wrote (`sbw_note`), stamped at record time for targets. Windows needs the same record; `texture_gpu_write_begin` in the draw path is the start of one.
- **Addresses.** Imported memory has a Vulkan device address different from the guest's. The backend already translates (it uses buffer device addresses), so this affects how many windows can be imported, not the design.
- **Import limits.** The Mac wraps every pool. Windows holds 256 windows, and a rejected import can leave later allocations failing ([memory](reference/memory.md#a-rejected-host-pointer-import-leaves-later-allocations-failing)). Stage 2 therefore has two paths: import more where it is safe, and retain staged copies where it is not.
- **Weak memory ordering.** Hand-offs between the guest thread and a replay thread need explicit barriers, as `accessible_span` in [m2_host.c](../dm/windows/tools/m2_host.c) already does.

## What Windows already has

Reuse these; do not rewrite them.

- The recorder and per-queue state reduction (`draw_reduce`).
- Parked queues, continuations and receipts (`pending_queue`, `queue_worker`, `queue_receipt`): the same shape as the Mac's `nq_node` and `nq_receipt`.
- Attachment tokens (`input_token`, `output_token`) and retained attachments: a per-attachment "is my copy still exact" proof.
- The write-watch tracker and its smoke test.
- The GPU-side D16 comparison, which already keeps a resident reference image.
- The whole synchronous path, as the reference to compare against.

## Stages

Each stage keeps the synchronous path selectable by a switch, and passes when the forest route's verified HUD frames and 30 neutral intervals match the synchronous build's scanouts. One stage per timed pair; do not combine.

### Stage 0 — measure the split

Run the neutral window on `11fbad8f` with `DM_M4_PHASES=1` ([how to time a present](port-windows-arm64.md#time-a-present)). Record per frame: preparation, record, submit, wait, GPU time, readback, compare, writeback; and the count of draws and of guest submissions.

- **Proceed** if wait + readback + compare + attachment upload and writeback is the largest group and GPU time is a small part of wait.
- **Stop** if GPU time is most of the frame. Then the cost is in what is drawn (the 12,288² depth target, rendered resolution), and that comes first.

**Result (2026-11-29, `DeferredStage01795993275`, 30 neutral intervals, mean per frame):**

| Part of the frame | ms | Share | Removed by |
|---|---:|---:|---|
| Preparation | 3,099 | 45% | Stages 5 and 2; a small part is Stage 1 |
| Fence wait (GPU time 354 ms is inside it) | 1,193 | 17% | Stages 1 and 3 |
| Guest writeback | 518 | 8% | Stage 1 |
| Target compare | 205 | 3% | Stage 1 |
| Vulkan submit, record, CPU readback | 119 | 2% | Stage 3 |
| Outside the draw timers | 1,758 | 25% | not attributed |
| Wall interval | 6,892 | | 1,128 draws |

- The stop condition did not trigger: GPU time is 5% of the frame and 30% of the wait.
- The proceed condition was badly put. It asked whether the Stage 1 group is the largest, which only decides the order of the stages, not whether to do them. Timed per-draw overhead is 75% of the frame and GPU time is 5%, so the plan stands.
- The order changes. Preparation is the largest part, and the loading-window trace (`prep48-route`, [game note](../dm/games/0400486024DEC000/README.md#windows-arm64-bring-up-experimental)) put about 7% of it in attachment upload, against 35% remaking sampled images, 27% copying global memory and 18% decoding and staging sampled images. If the neutral window is similar, attachment upload is near 200 ms, and Stage 5 and Stage 2 come before Stage 1. That trace is from loading presents on an older build, so repeat it on the neutral window before starting.
- Two numbers still bound the result. The 1,758 ms outside the draw timers (compute dispatches, the guest's own code, presentation) is not removed by any stage. GPU time of 354 ms per frame is 0.31 ms per draw; most of it should be the per-draw attachment copies that Stage 1 removes, but that is not measured.

### Stage 1 — the image owns what it drew

Make a persistent Vulkan image per guest render-target storage the authority for its pixels, as the Mac's GPU-written span does.

- Keep a registry of spans keyed by storage range and layout. Stamp a span at record time when a target is bound, cleared or copied into. A CPU write (write-watch) or a new layout over the range returns it to guest memory.
- While a span is the GPU's: no upload before the draw, no readback, no compare, no re-encode. Sampling that storage binds the image directly instead of decoding guest bytes.
- Store back to guest memory only for storage the CPU can read, and only at the end of the submission. Start with the narrow rule from the [prior-art page](windows-arm64-prior-art-performance.md): small targets (the 260×260 terrain normal tiles are the known case), written only where guest memory is unchanged. Not stored: depth, and whatever the Mac's `gsb_target` rules exclude ([nvn-objects](reference/nvn-objects.md)).
- **Exit:** attachment upload, readback and writeback bytes per neutral frame fall to the stored-back targets only; scanouts match.
- **Risk:** a target the game reads on the CPU that the rule misses shows as stale data (the Mac's version of this bug was holes in the terrain). The synchronous path finds these: diff guest memory after a frame between the two modes.

### Stage 2 — stop copying guest memory per draw

- Import by pool, at pool creation, in chunks, where the import budget and the rejected-import hazard allow. Measure first how many pools and bytes a forest frame touches against the 256-window limit, and whether that limit is the driver's or the backend's own (`gmem_import_budget`).
- For ranges that stay staged: keep the staged copy across draws and submissions, and refresh only pages that write-watch reports changed, plus ranges the GPU-write record names. Write-watch is the validity proof, not byte equality or a repeated address.
- **Measured (2026-11-29, `BindingResident1795988194`):** retaining the 9.5 MiB binding was correct on the forest route (18,539 graphics reuses, one refresh per present, HUD frames and all 30 neutral intervals matched), but proving it clean by comparing every byte cost 8.33 s loading and 4.95 s neutral, and compare plus refresh was 32–34% slower than the plain copy in the fixture. The player is unchanged. So reuse is safe and the byte scan is not the proof to use ([game note](../dm/games/0400486024DEC000/README.md#windows-arm64-bring-up-experimental), "Retaining the 9.5 MiB binding on N1X"). The remaining test is the same reuse proved by write tracking, with explicit invalidation for CPU stores, GPU writes and writeback, and remaps; if the proof is unavailable, upload normally.
- Staging moves from one buffer reset per draw to a ring or per-submission arena. Stage 3 needs that anyway.
- Apply the same rule to compute. `dm_m4_compute_submit` uses `gmem_prepare`, `gmem_upload` and `upload_buffers` before `CmdDispatch`; retain read-only inputs there too, and invalidate them on writable aliases, GPU writes, writeback or remap. Keep writable storage-image transfers separate from buffer staging.
- **Measured (2026-11-30, `GmemDiag-20261130a`, `GmemImport2k-20261130a` to `c`):** every staged range was importable (page-aligned, stable private backing, under the 4 MiB minimum) and only staged because all 256 windows were in use; 0.015% of the staged bytes had changed since the range was last staged. The 256 is `GMEM_IMPORT_MAX`, not the driver's limit (`maxMemoryAllocationCount` is 4,294,967,295 on N1X). With 2,048 the forest stages nothing (2,108 ranges in 917 windows) and the neutral frame fell from about 5.1 s to 3.9 s. So importing does this stage's work for draws without write tracking. Held at 256: the mist patches then show in most frames (see Next).
- **Exit:** staged bytes per neutral frame fall from about 10 GB to the changed pages; scanouts match.

### Stage 3 — one fence per submission

With Stages 1 and 2 done, a draw no longer needs its results before the next draw starts.

- Record draws **and compute dispatches** in guest submission order, including barriers between their reads and writes. Both paths currently use `finish_recording` to submit and wait. Batch them together unless the CPU must resolve an indirect argument, fault, or guest-visible result before replay can continue. The guest thread still blocks at the end of submit.
- Per-draw descriptor sets and staging come from per-submission pools. Occlusion queries and timestamp reports get one query slot per draw and are read after the single fence.
- Draws that still need a result mid-submission (an indirect count the CPU must read, a bindless fault check) end the current command buffer and wait, as the Mac's `gpu_read_wait` does. Count them; they should be rare.
- **Exit:** report fence waits for graphics and compute together against the actual guest submission count (six per neutral present on N1X), plus separately counted mandatory mid-submission drains. Fewer waits must not change guest-visible writes or graphics/compute dependencies.

### Stage 4 — replay off the guest thread

- `nvn_queue_submit` copies the records and snapshots the objects they name, appends a node, and returns. One replay thread drains nodes in order; the existing parked-queue code becomes the general case.
- Guest-visible results are written when the submission completes: counters, timestamps, events, then receipts. A guest `SyncWait` or `Finish` waits for its receipt. Number submissions and wait on a timeline semaphore value instead of one fence each.
- Object lifetime: a texture, pool or program finalized by the guest while a node still names it must stay alive until that node completes. The Mac's owner and its retire rules ([nvn_owner.h](../dm/gfx/nvn/nvn_owner.h)) are the model.
- **Exit:** the guest thread's time inside `nvnQueueSubmitCommands` falls to the copy; frame time is bounded by the slower of guest CPU and replay, not their sum.
- **Risk:** this is the stage that changes ordering. The [cross-queue event wait rule](reference/nvn-objects.md#gpu-event-waits-order-work-across-queues) must hold, and pool unmap and finalize must drain first, as the Mac's `mtl_finish` does.

### Stage 5 — sampled textures cached by identity

Cache the Vulkan image by texture serial and shared storage key, validated by write-watch stamps and the GPU-write record, and re-upload only written levels. Images then live as long as their texture, which removes the per-frame create and destroy traffic without an allocator. A GPU deswizzle can follow; it is not needed for the first cut.

**Measured (2026-11-29):** the existing cache evicted its most recently used images, and its 512 MiB limit is below what one forest frame samples. Least-recently-used eviction with a limit near 4 GiB cut image creations from 1,078 to 51 per neutral frame and the frame from 6.77 s to about 5.0 s (single runs; [game note](../dm/games/0400486024DEC000/README.md#windows-arm64-bring-up-experimental), "Sampled-image cache"). Removing the table generation from the key did nothing by itself. What remains for this stage: validation by write tracking so the snapshots (as much memory again) can go, and one image per backing instead of per registration.

### Later

Present on its own thread with display pacing; thread placement, timer resolution and profile-guided builds. None of these matters until the frame is within reach of the display interval.

## Next

State on 2026-11-30 (single diagnostic runs on N1X; [game note](../dm/games/0400486024DEC000/README.md#windows-arm64-bring-up-experimental)):

| Change | Neutral frame | State |
|---|---:|---|
| Before | about 6.8 s | |
| Sampled-image cache: least-recently-used eviction, limit from physical memory, one image per backing | about 5.1 s | candidate in the tree; not yet a timed pair |
| Import cap 256 to 2,048 (Stage 2: nothing staged per draw) | about 3.9 s | held: the mist patches then show in most frames |
| Graphics pipeline cache 8 to 4,096 entries | about 3.66 s | candidate in the tree; measured only with the cap at 2,048 |

1. **The mist patches gate the import cap.** They are a non-finite colour from the mist shader with a finite, non-zero alpha; the Metal blend rule does not catch them and their cause is open (game note, "Mist bright patches"). Next: read back the mist target at the bad texels and compare intermediate values with the Metal build for the same draw.
2. **Measure the tree as it stands** (both caches, cap 256), then a timed control/candidate/candidate/control pair.
3. **Then by size, per present at the 3.7 s level:** fence wait about 780 ms with 270 ms of GPU work (Stage 3, after Stages 1 and 2); render-target writeback about 490 ms and compare about 200 ms (Stage 1); preparation about 800 ms, not yet split again; about 1.8 s outside the draw path (compute dispatches, presentation, the guest), not yet split again.
