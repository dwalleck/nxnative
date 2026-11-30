# The N1X performance workbook

The questions worth experimenting on before the Windows port optimizes further, each with the cheapest evidence that settles it, what a pass looks like, and which implementation choice it decides. [Port status](port-windows-arm64.md) covers how the port got here; this page covers what to measure next.

**A row here is a question, not a finding.** An answered question moves to its `docs/reference/<subsystem>.md` entry (Symptom, Cause, Fix, Found on) and, when it is about Ocarina's scene, to the game note. This page keeps the question, the disposition and the pointer to the evidence ([where a finding goes](../AGENTS.md)).

## The ladder

Every question is asked at the cheapest rung that can answer it, and climbs only when the rung below cannot settle it.

| Rung | Cost | Answers |
|---|---|---|
| Re-read the archive | minutes, no run | What is already repeated, how much, and where the time and bytes went |
| Native fixture | about 1 s ([`shadow_replay`](../dm/windows/tools/shadow_replay/proof.c) ran parent and candidate in 1.18 s and 1.14 s) | Whether a mechanism works and what it transfers |
| Checkpoint leg | about 10 min to the first verified HUD | Whether the mechanism is reached in the real scene |
| Paired route | four legs, both orders ([`windows_forest_campaign.py`](../scripts/windows_forest_campaign.py)) | Whether frame time and pixels improved together |

The campaign stalled by asking route-level questions of candidates the fixture could have rejected. Climb in the other direction.

## What the measurements already say

From the external campaign archive's `forest-8h-01/`, on the RTX Spark N1X (Windows `10.0.28000.3620`, NVIDIA `621.14`, Vulkan `1.4.357`). These numbers are behind the checked-in game note, and they are scoped observations, not a general frame rate.

- **A verified forest present took a median of 7.4 s** over 30 intervals after seven forest-and-hearts presents (`FitRound1N`, `FourHrSlab1B`); slot to first verified HUD took 560–583 s.
- **Six verified HUD presents, by scope**: replay 40.04 s, prepare 20.39 s, wait 6.56 s, GPU 1.89 s (`rank-profile.txt`). These spans nest and overlap; they do not add to a frame time.
- **The 288 MiB D16 class uploaded 270 times in 30 gameplay intervals**, with 85 clean watch probes and no completed clean reuse (`TicketFour` trace).
- **Sampling churn**: 56,312 sampled allocations over 48 loading presents, and 26.56 s attributed to freeing Vulkan memory against 2.08 s destroying the images (`DiagPassiveEntry`).
- **Existing candidates**: the Slab allocator saved 19.9 s and 19.0 s of save-to-HUD in both orders but moved pixels outside the repeat envelope; the depth-alias witness removes a 288 MiB copy on clean aliases in the fixture.

## The questions

### Memory and placement

| # | Question | Cheapest evidence | Decides |
|---|---|---|---|
| 1 | Which guest ranges can host-pointer import actually use, across the GPU carveout, shared and CPU-only regions? | Extend [`m0_probe.c`](../dm/windows/tools/m0_probe.c) | Import, suballocate or stage, per resource class |
| 2 | What does each placement cost on first use and on reuse, for sequential and scattered reads? | The M0 staged/imported benchmark, widened | The default path for pools, textures and staging |
| 3 | Which explicit barriers or cache maintenance are still required after a fence, for host writes and for CPU reads of GPU writes? | A synthetic Vulkan fixture: write, submit, fence, read | The synchronization rules the replay may rely on |
| 4 | How large can GPU-resident data grow before behavior or throughput degrades? | Allocation stress around the reported budget | Retention limits and eviction policy |

### Vulkan resources and submission

| # | Question | Cheapest evidence | Decides |
|---|---|---|---|
| 5 | What do allocation, mapping and destruction cost for the texture classes the game uses? | A pure allocation benchmark sized from archived counts | Whether the Slab approach is right and how large its blocks should be |
| 6 | What does a submit plus a fence wait cost with the CPU already holding more work? | An empty and varied-size queue benchmark | Batching, and replacing the per-draw wait in [`m4_draw_submit.inc`](../dm/windows/tools/m4_draw_submit.inc) |
| 7 | How much per-draw preparation disappears when a resource stays resident? | The existing depth-alias fixture, extended to the sampled classes | Alias reuse, retained images, redundant-upload removal |
| 8 | What remains of recording cost once transfers are removed? | The pinned draw fixture with a transfer-free build | The next target after transfers |

### Threads and CPU

| # | Question | Cheapest evidence | Decides |
|---|---|---|---|
| 9 | Which threads are on the critical path in a verified frame? | The archived stall traces, then one short run | Parallel preparation, decode placement, frame scheduling |
| 10 | Do the mixed cores, their enumeration and cache sharing change frame variance? | A CPU benchmark using `EfficiencyClass` ([NVIDIA's guidance](https://docs.nvidia.com/rtx-spark/rtx-spark-porting-guide/latest/porting/cpuspecific.html)) | Whether any affinity work is worth doing |
| 11 | Can preparation overlap GPU execution while keeping ownership sound? | A fixture for the state machine, then one in-game validation | The asynchronous replay design and its tests |

### Workload structure

| # | Question | Cheapest evidence | Decides |
|---|---|---|---|
| 12 | Which uploads, clears, bindings and pipelines repeat identically across frames? | The archived counters, re-read | Cache keys and invalidation rules |
| 13 | How much of each frame is necessary for the scene on screen? | One run | Workload reductions that keep rendering semantics |
| 14 | Where does the movie path differ from gameplay? | A movie-only run | Separate optimizations and benchmarks |
| 15 | Is the workload GPU-bound at reduced internal resolution? | A captured stream if possible, else one run | Whether GPU work is the long-term ceiling |

## Settled without a game run

Measured 2026-11-28 on the RTX Spark N1X (Windows `10.0.28000.3620`, NVIDIA `621.14`, Vulkan `1.4.357`) with [`n1x_probe.c`](../dm/windows/tools/n1x_probe.c), built by [`build_probe.cmd`](../dm/windows/tools/build_probe.cmd); the full transcript is the external work folder's `probe-canonical-06.log`. Each row moved the question one rung; none of it is a frame-time claim.

| # | Answer | Decision |
|---|---|---|
| 1 | Two heaps: 64 GiB device local (the carveout) and 31.25 GiB shared. Import is accepted only into host-visible coherent types 2 and 3; a type the pointer query does not name returns `-2`, and that attempt then blocks later allocations in its heap | Only attempt a type the pointer query names. Already the rule in [`m4_gmem_import.inc`](../dm/windows/tools/m4_gmem_import.inc); recorded as a guardrail in [memory](reference/memory.md#a-rejected-host-pointer-import-leaves-later-allocations-failing) |
| 2 | First allocation of 16 MiB costs 0.06–0.29 ms in each type; the non-cached host-visible type takes 3 ms | Placement is not a first-use bottleneck. The reused-access comparison is still open |
| 3 | Every host-visible type is coherent and imported memory behaves the same: a CPU write is visible to the GPU with no flush and a GPU write is visible to the CPU after the fence with no invalidate | Stop treating mapped imports as non-coherent on Windows ([memory](reference/memory.md#every-host-visible-memory-type-on-windows-arm64-is-coherent)) |
| 4 | `VK_EXT_memory_budget` is offered; both heaps report usage 0 before the game starts | The ceiling still needs a deliberate stress run |
| 5 | The 288 MiB D16 class: `vkBindImageMemory` 6.3 ms, `vkFreeMemory` 13.6 ms. 2048² RGBA8 frees in 1.1 ms, a 1920×1080 output in 0.8 ms; create and allocate are under 0.5 ms | Freeing dominates: reuse or suballocate. This matches the archive's 26.56 s attributed to freeing Vulkan memory |
| 6 | With simultaneous command-buffer use enabled, an empty submit plus fence wait averaged 0.087 ms, submit alone 0.020 ms (200 samples each), and a fenced batch of eight 0.011 ms per command (25 batches) | The isolated wait is on the order of 0.1 ms, not the seconds observed in draw preparation |
| 10 | 20 cores in two `EfficiencyClass` groups, masks `0x07C1F` and `0xF83E0`, exactly NVIDIA's documented N1X layout | Discover cores by class as NVIDIA advises; no pinning work |

### What these answers change

- **Q5 is the cheapest real gain on the list**, and the archive already agrees: the cost is in freeing and re-creating large images across draws, not in submitting them.
- **Q6 measures submission overhead, not game speed.** The corrected `submit` and `coherence` captures are in the external work folder's `review-fixes-20261129-095257/probe-{submit,coherence}.log`; the coherence command pool allows re-recording after each fence. The older submit-alone timing is superseded.
- **Q3 removes work.** Any flush or invalidate the Windows backend performs for mapped imports is unnecessary on this driver.
- **Q1 adds a hazard**, now an open question: a valid import rejected for budget, which [`gmem_import_result`](../dm/windows/tools/m4_gmem_import.inc) turns into the staged fallback, has not been tested for the same after-effect inside the game.

### What transfers from the other Vulkan renderers

- **Reduce driver allocations before tuning CPU instructions.** The Windows host currently gives each sampled image its own `VkDeviceMemory` and frees it on eviction. [Khronos recommends block suballocation](https://docs.vulkan.org/guide/latest/memory_allocation.html#sub-allocation) independently of CPU architecture. Longshot [separates transient targets from longer-lived textures](https://git.magicbean.dev/MagicBeanDev/Longshot/src/commit/4a266e78ee803824cff449d3df419c5cd1e4368d/gpu/vk/vk_vma.cpp#L74-L89) after seeing partially occupied blocks in Kokiri Forest on an RTX 5070. It also [retires completed images on a bounded worker](https://git.magicbean.dev/MagicBeanDev/Longshot/src/commit/4a266e78ee803824cff449d3df419c5cd1e4368d/gpu/vk/vk_vma.cpp#L336-L347) to keep NVIDIA Windows driver destruction off the render thread. Suballocation avoids calls; a worker moves their cost and must still charge pending frees to the budget.
- **Use measured pressure, not another project's constants.** Savage Wind [suballocates with VMA and only starts its default headroom helper after a slow block allocation](https://github.com/Revivedx/SavageWindRecomp/blob/8b473e85bfb9885d76a580c0107f6a0446709488/runtime/nvn/vulkan/vram.c#L3-L21); it releases spare capacity under pressure. That addresses *allocation* stalls, not our measured *free* time. On N1X, rank sampled-image classes by cumulative `vkFreeMemory` time and lifetime first. Exercise the leading class in the bounded allocator fixture with full uploads, neighbor-pixel and guest-write checks. Keep large or dedicated-required images on the ordinary path. The earlier Slab reverse-pair picture discrepancy remains unresolved.
- **Buffer staging is a separate decision.** Savage Wind [disables its default heap mirror when already mapped, without write-watch, or on a non-discrete GPU](https://github.com/Revivedx/SavageWindRecomp/blob/8b473e85bfb9885d76a580c0107f6a0446709488/runtime/nvn/vulkan/exec.c#L6749-L6771); it also [records rendering corruption from direct uniform reads with overlapping frames](https://github.com/Revivedx/SavageWindRecomp/blob/8b473e85bfb9885d76a580c0107f6a0446709488/runtime/nvn/vulkan/exec.c#L6504-L6515). For N1X, rank non-imported guest ranges by copy time and distinguish the reason each is staged. Retain a mapping or contents only with proof of the backing lifetime, writes and synchronization; neither coherent memory nor a previously identical copy establishes those.

### Sampled-image reuse fixture

Run from the checkout in `cmd.exe`, with `OUT` set to an external work directory. No player, save, or foreground window is needed:

```bat
dm\windows\tools\build_probe.cmd "%OUT%"
C:\msys64\clangarm64\bin\glslangValidator.exe -V --target-env vulkan1.1 -o "%OUT%\sample.spv" dm\windows\tools\n1x_sampled_reuse.comp
"%OUT%\n1x_probe.exe" sampled-reuse "%OUT%\sample.spv"
```

The probe compares fresh allocation, recycling a completed Vulkan image with a full upload, and recycling its contents only after exact byte comparison within one backing lifetime. Each path samples all 11 mips into guarded mapped output. The source is synthetic, read-only during submission. A last-mip mutation, same-address pool recreation, and zero headroom must each prevent stale content reuse. The retained staging snapshot is an explicit cost; the probe does not run the game's guest resolver or writeback path.

Set `LIFE` to the archived `DiagPassiveFull` `sampled-life.bin` path and run `python dm\windows\tools\n1x_sampled_ledger.py "%LIFE%" 1850 1897` to compare the two BC4 shapes. The ledger replays all classes' allocation charges while allowing only one inactive donor from the class under test. See the [game note](../dm/games/0400486024DEC000/README.md#windows-arm64-bring-up-experimental) for the result.

To distinguish one compute submission from one graphics serial, run `dm\windows\tools\sampled_handoff\build.cmd "%D16_CLEAN%" "%OUT%"` then `"%OUT%\handoff.exe"`. `D16_CLEAN` is the pinned `d16-clean-01` build with `src\dm` and `new` support objects. The fixture runs `dm_m4_compute_submit` with the archived nonempty binding sequence and synthetic pixels. It checks actual upload regions for every mip and layer, sampled corners, and the complete guarded guest SSBO after each fence. It tests strict submission scope against one budgeted image surviving one intervening compute dispatch; neither arm reuses contents. This is not a route timing benchmark.

## The ladder in practice

1. **Re-read before building.** Name the archived scope, counter or run that bears on the question. If it settles the question, write the answer and stop.
2. **Build or extend one fixture.** It must assert on the mechanism, not on "did not crash": bytes transferred, allocations, copies, and the pixels or guest bytes that must stay right.
3. **Make it falsifiable.** State before running what result would refute the hypothesis. A fixture that cannot fail answers nothing.
4. **Screen once.** One checkpoint leg confirms the mechanism is reached in the real scene, with the same inputs and save as the baseline.
5. **Pair before promoting.** Both orders, the same save copy, and pixels inside the repeat envelope. A speed result with unexplained pixels is withheld, as the Slab candidate was.
6. **Integrate and verify the normal build.** A validated candidate is merged, the playable executable rebuilt, and the same route rerun. An improvement that never lands in the build players run has cost the campaign without paying it back.

## Rules

- **Fixture evidence is permission to spend a run, not proof of a win.** The fixture may greenlight a route comparison; only the route may greenlight a merge.
- **A fixture inherits the game's pattern or it lies.** The pinned draw fixture replays the renderer's own modules on smoke geometry; where its access pattern departs from the scene, say so beside the result.
- **One variable at a time**, with the build identity, save copy and input route pinned and recorded.
- **Costs that can overlap are not summed.** Report scopes with their own windows, as the profile does.
- **Unchanged bytes are proven, not inferred.** Byte equality, a watch, and a witness are different claims; the campaign's rejected candidates failed exactly here.

## Dispositions

| Candidate | State | What is missing |
|---|---|---|
| Depth-alias witness ([`shadow_replay`](../dm/windows/tools/shadow_replay/proof.c), candidate mode) | Fixture passes on real D16 Vulkan | Not run on the forest route; the observed `TicketFour` trace still reused nothing |
| Bounded Vulkan memory suballocation (`Slab`) | Numeric timing gain in both orders | Scene pixels outside the repeat envelope |
| Partial bottom-GOB writeback (`Band`) | Byte oracles pass | Promotion smoke and paired route |
| Ticket watch-only reuse (`TicketFour`) | Instrumented only | No clean reuse completed on the route |
| Exact dirty proof before decode (`Edge`) | Correct | Slower than the copy it would replace: 1.657 s against 1.406 s |
| One-dispatch retention of released 1024² BC4 storage | Archive ranking and Vulkan fixture support one allocation avoided in the replicated binding sequence | Exact route dispatch IDs, allocator time, and paired route evidence |
