# Longshot lessons for the Windows ARM64 port

Read-only source comparison against local `~/repos/Longshot`, HEAD `8bd104aa`. The nxnative comparison includes the current uncommitted Windows bring-up work. No game execution or hardware validation was performed. Recommendations below are design conclusions, not verified N1X fixes. Longshot paths below refer to that external checkout.

## Scope and licensing

Longshot lifts guest AArch64 into LLVM IR and compiles for x86-64 Windows/Linux, unlike nxnative's AArch64-to-AArch64 rewriting. Its architecture is therefore useful prior art for Horizon services and Vulkan replay, not evidence for Windows ARM64 gates, TLS, unwinding or scheduling correctness. Sources: Longshot `docs/dev/reference/architecture.md`, `builder/crates/build-compile/src/toolchain.rs:186`, `builder/crates/build-compile/src/rust.rs:47`; nxnative [port status](port-windows-arm64.md).

Longshot is GPL-3.0-or-later and includes GPL-derived implementations (`README.md`, `LICENSE`, `gpu/PROVENANCE.md`). Use as design/reference material, not source to paste into the MIT-only port. Check third-party licenses separately.

## Most useful lessons

### 1. Preserve Horizon ownership handoff, not merely Windows wakeups

Longshot `host/hos_svc.c:71-229` implements priority-ordered mutex ownership transfer, publishes condition-key interest before releasing the mutex, and uses CAS where native user-mode acquisition races kernel updates. `host/nn_os_sync.c:540` documents a movie shutdown deadlock caused by a signaller reacquiring a mutex before its signalled decoder; the HLE path reserves ownership for the woken waiter.

Nxnative already implements the important SVC rules in `dm/windows/tools/m2_host.c:864-924`, including key publication, priority selection and CAS-based reacquisition. This is supporting evidence, not a newly identified missing fix. Add/adapt independent behavioral tests for signal → immediate relock → join, signal/timeout races, and user-mode lock races; verify any future high-level synchronization takeovers retain these semantics. Do not replace them with a bare Win32 condition variable.

### 2. Separate imported storage, guest addresses and Vulkan addresses

Longshot `gpu/vk/vk_memory.cpp:559` maintains a guest-page-to-device-address table for shader-followed pointers. Host imports are not assumed to retain CPU addresses. This corroborates nxnative's existing separation in `dm/windows/tools/m4_gmem.h` and the N1X M0 results in the port note.

Useful next tests: cross-pool pointer chasing, overlapping/recreated pools, backing holes, and address-table updates across resource retirement. Do not introduce a second table just because Longshot has one: first compare coverage with the existing GMEM translation.

### 3. Memory generations and submit ownership matter before asynchronous replay

Longshot captures pages per submit and checks capture/submit pairing, monotonic page generations, accidental live guest reads, and CPU sync overwriting GPU-written pages (`docs/dev/reference/architecture.md`, "The memory check"; `gpu/vk/mem_check.h`). `gpu/vk/mirror_inherit.h` documents stale lighting/fog after a resized pool inherited older mirror data over newer CPU writes.

Nxnative's current `dm/windows/tools/m4_draw_submit.inc` submits and waits on its fence, and already snapshots several kinds of record-time state. Preserve that reference path while adding queued replay. Introduce explicit submission/resource generations and invariant counters before relaxing waits or adding VRAM mirrors. Test pool destroy/recreate with intervening CPU and GPU writes.

Important non-transfer: Longshot instruments lifted stores to mark 4 KiB dirty pages (`builder/rt/a64.h:66-96`, and its LLVM emitter). Nxnative runs ordinary guest stores natively. An equivalent scheme requires a separately justified write-tracking mechanism; a dirty bitmap alone does not observe native writes. Unified memory also does not remove ownership, ordering or lifetime requirements.

### 4. Turn Vulkan rules into game-free acceptance tests

Longshot's resource rules (`docs/dev/reference/architecture.md`, "Rules for resources and presentation") require host-read barriers plus completion waits plus mapped-memory invalidation, flushes for noncoherent CPU writes, per-recording upload storage, retirement by GPU completion rather than presents, and cache publication only after successful creation.

Apply those as a review/test checklist to M4, especially before multiple submissions are in flight. On this port, do not infer a missing flush solely from Longshot's checklist: coherent allocations need different handling. Extend the existing native fixtures with independent behavioral tests rather than importing GPL tests.

### 5. Reuse device-I/O architecture, not a replacement audio emulator

Longshot `host/nn_audio.c` describes an HLE mixer and Windows output; `host/mf_av1.c` provides Media Foundation AV1-to-NV12 integration and documents synchronous/asynchronous transform differences and padded output dimensions. `host/pad_sdl.c` is a useful SDL controller integration reference.

Nxnative already executes the SDK CPU audio renderer and has a timed silent sink (`dm/windows/tools/m3_audio.c`); its port note records native dav1d decoding and pixel/timestamp tests. Prioritize a Windows playback sink for existing PCM, not rebuilding Longshot's mixer. Media Foundation is a possible later hardware decode path, not a prerequisite or an assumed improvement over the tested dav1d path. All dependencies must actually be available for native ARM64.

### 6. Separate advertised features from tested execution paths

Longshot `gpu/vk/mesh_mode.h` distinguishes mesh support from the chosen path, includes native/compute A/B controls, and documents device-specific failures. This is useful test/log design for nxnative's mesh bring-up, not grounds to carry AMD-specific defaults onto NVIDIA N1X. Validate rendered pixels and repeatable gameplay checkpoints, not just successful shader compilation or window presents.

## Suggested order

1. Keep the native ARM64 rewriter, gates and SDK reuse strategy.
2. Harden synchronization tests and connect the SDK-rendered PCM to Windows playback.
3. Add M4 ownership/generation diagnostics and targeted pool/address tests.
4. Establish repeatable gameplay/image checkpoints before asynchronous replay optimizations.
5. Investigate hardware decode and broader GPU fallbacks only when measurements warrant them.
