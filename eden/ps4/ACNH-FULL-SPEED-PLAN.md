# ACNH on the PS4 — native-feel 30 fps plan

Target: Animal Crossing: New Horizons (`01006F8002326000`, US v0) at a stable
30.0 fps / 33.3 ms per frame on the console, with the island load completing
instead of collapsing to ~4 fps, and with the frame-time consistency, audio, and
input response of a native game.

This plan is based on the measured runs in [`ACNH-NOTES.md`](ACNH-NOTES.md),
the latest console logs, and the current source. It is deliberately not a
settings list: the remaining settings have been measured and are dead.

## What "native" means for this port

"Native" is not a higher average frame rate. It is a distribution with no
repeated missed deadlines:

- **Speed:** `speed=100`, not `auto`. ACNH advances its logic per presented
  frame, so the game is only at real-time speed when it actually holds 30 fps.
- **Pacing:** 30 fps on the 60 Hz vsync grid. Median 33.3 ms, p95 at or below
  36 ms, p99 at or below 50 ms, and no 100 ms clusters on the measured route.
- **Loading:** the island load completes without multi-second JIT freezes. The
  airport is reachable without waiting minutes at 4 fps.
- **Shaders:** no first-use shader compilation on the render thread. A new area
  may skip a draw for at most a frame or two while a pipeline builds; it must
  not show persistent missing geometry or a multi-frame hitch.
- **Audio:** continuous, correctly paced, no dropouts, and no frame pinned to
  `33.3 ms + one audio period` because the guest is waiting on the device.
- **Stability:** a 30-minute soak with no crash, OOM, device loss, or save/load
  regression.

The acceptance table in Phase 5 is the definition of done.

## The short diagnosis

**The console is a base PS4 at 1600 MHz.** The latest log says:

```
PS4 Pro mode: off, CPUs: 8, CPU clock: 1600 MHz, direct memory: 4608 MiB
```

There is no Pro/Boost clock headroom to claim. The GPU is not the steady
limiter: the GPU thread is mostly parked, `display wait` and `gpu idle` are
0.0 ms/frame, and the shader counters stay at `0 built, 0 skipped` during the
bad load frames. The frame is limited by the guest's code running on the Jaguar
through the JIT.

There are **two different CPU problems**, plus a separate shader/audio polish
problem.

### 1. The island load: the JIT cache is thrashing

The loader core fills its code cache with unusually large blocks (the loader's
decompression/parsing code compiles to roughly 9–13 KiB of host code per block,
against ~0.5–0.75 KiB for the game loop). When the cache fills, Dynarmic does a
**capacity clear**: it discards every translated block and recompiles the code
on the same thread that is running the game.

Measured:

- 64 MiB on the loader core filled and cleared every **11.8 s** through the
  island load (Run P).
- 128 MiB cut that to roughly one clear per session, but still cleared.
- 176 MiB is the current mitigation and still clears; a 256 MiB attempt only
  delays the clear (the loader's working set is larger than the cache that fits
  in the console's remaining memory).
- A clear costs seconds of pure emission. The result is **4.2 fps / ~236 ms
  frames for minutes**, which is why the load looks stuck. It is not a deadlock:
  frames keep being produced, and the display path is never the thing being
  waited on.

There is no cache size that fixes this. Core 0's airport working set alone was
measured at ~280 MiB of host code, and the whole non-guest budget (JIT + C heap +
Vulkan) is roughly 960 MiB. **The fix has to be less code and/or evicting cold
code, not a bigger fixed cache.**

### 2. The in-game plateau: the JIT is the frame cost

Free roaming reaches 28–30 fps in good windows, but the mean frame is ~43–47 ms
against a 33.3 ms budget. Core 0 is the critical path at ~85% busy:

| Share of core 0 | What |
|---|---|
| ~47% | guest instructions |
| ~22.5% | our JIT emitter (including recompiling after cache clears) |
| ~23% | guest waits (`svcWaitSynchronization`) |

Inside the guest share, the largest single cost is **guest memory access: ~29%**.
The JIT's inline two-level page-table walk is two dependent loads per guest
load/store, and ACNH spends much of its time in byte/word copy loops, so that
overhead is paid per byte. Atomics were another ~8–11% before the monitor
changes; the remaining cost is small. There is no single hot guest function to
replace (the top one is ~8% in its best window, and the cost is spread over
hundreds of PCs).

The missing ~10 ms/frame is therefore diffuse: **cheaper guest memory access +
less JIT emission + lower wake latency**, not a magic setting.

### 3. Shaders are warm, but the async path is not fully async yet

The disk pipeline cache is real and already useful: **430 pipelines load in
~89 ms** before the game starts. In the measured load/plateau windows, runtime
builds were zero, so shader compilation is not the cause of the 4 fps load or
the steady 43–47 ms frame.

But the current `async_shaders=1` path is only a partial async path:

- It skips a draw whose pipeline is not built, which is the right user-visible
  behaviour.
- However, `PipelineCache::CreateGraphicsPipeline()` still performs Maxwell →
  SPIR-V translation and emission **on the render thread** for a new pipeline.
  Only the final `vkCreateGraphicsPipelines` work is queued to a worker via
  `GraphicsPipeline`'s `MakePipeline`.
- Therefore a first-ever pipeline can still hitch the frame even though the draw
  is skipped. The async setting removes the wait for Vulkan, not the shader
  translation.

This is fine for the current measured scenes because the cache is warm. It is
not good enough for "native feel" in a new area or after a cache reset. Phase 3
makes the whole build asynchronous and makes the cache self-healing.

### 4. Audio and presentation can still gate a frame

At 512 frames per PS4 AudioOut buffer, the device period is 10.67 ms. The speech
scene showed frames clustered at **33.3 ms + 10.67 ms**, and `KReadableEvent`
waits at the audio rate; halving the buffer to 256 only moves the quantization
to 5.33 ms at double the syscall rate. The fix is not a smaller device buffer.
It is to stop the guest's render thread from waiting on the audio device at all.

`async_presentation` is force-disabled under `__OPENORBIS__` because VideoOut
currently waits for GPU completion. Keep it off. The existing GPU-queued flip
path is the right present path; do not add a present thread until that
dependency is removed.

## Current cache inventory

| Cache | Current state | What is wrong | Plan |
|---|---|---|---|
| JIT block cache | 64/176/32/16 MiB per core; block reuse across guest IC flushes is implemented | Capacity clear throws away every block; loader blocks are huge; fastmem disabled | Fastmem, cold-block eviction, measured per-core budgets |
| Guest shader/pipeline cache | `vulkan.bin` + `vulkan_pipelines.bin`; ~430 pipelines load in ~89 ms | New pipelines translate on the render thread; a crash can leave a cold/zero cache | True async build, deliberate warm-up, atomic/periodic persistence |
| Pipeline compile pool | `shader_workers=0` → `hardware_concurrency()-1`, i.e. 7 workers on 8 CPUs | PC default, competes with the 3 guest cores during builds | Cap at 2–3, background priority, measure build latency |
| Audio queue | 512 frames, 8 queue buffers, dedicated `PS4AudioOut` thread | Guest still waits on the device period; frames pin at 44 ms | Decouple guest render from device drain; keep 512 |
| Texture/buffer caches | Host memory; no measured pressure in the bad windows | Could become a memory-pressure hitch after fastmem/JIT changes | Add headroom telemetry and caps only if measured |
| Direct memory | 4608 MiB available; 3648 MiB guest RAM; ~288 MiB JIT | No spare room for a 16 GiB physical allocation | 16 GiB fastmem is **virtual address space**, not RAM |

Correctness rules for all cache work:

- Never publish a partially built pipeline or a partially written cache file.
- A cache miss is allowed to skip a draw; it is not allowed to corrupt state.
- Any eviction must unlink every way of reaching the evicted code: direct
  block-to-block patches, fast-dispatch entries, and the return stack.
- Any cache format change bumps its version and falls back to a rebuild, never
  to stale data.

## What is already ruled out

Do not spend another build on these; they were measured:

| Lever | Result |
|---|---|
| `gpu_accuracy`, max clocks | dead code or irrelevant; GPU is idle |
| 720p / handheld rendering | frame time unchanged (CPU-bound) |
| Async shaders as a steady-state fps lever | not the load/plateau cause; still required for first-use hitch removal, and the current path is incomplete |
| Disk shader cache warmth | already warm; 430 pipelines in ~89 ms; runtime misses are the remaining shader issue |
| `low_accuracy=1` | **regression**: stalls the loader; keep it off |
| Bigger JIT cache (256 MiB) | only delays the clear; working set is larger |
| Partial host-range reclaim (first attempt) | corrupted execution (`Unmapped Write32`); needs proper unlinking |
| Pro mode (0x00800000) | GPU hang on this port; console runs base mode |
| Grafting ACNHRecomp code | no hot function worth it; bespoke ABI per function |
| `speed=auto` | keeps game time, does not raise fps; not an acceptance fix |
| `async_presentation=1` | force-disabled on PS4; VideoOut waits for GPU completion |
| Shrinking audio to 256 frames | moves 10.67 ms to 5.33 ms at double the syscall rate; not the cure |

## Plan

### Phase 0 — trustworthy baseline (console, no code change)

Build and install the current HEAD, then run one diagnostic session. Replace the
installed package in place and delete the previous package; do not leave a
`.old` package copy. The current source defaults are `low_accuracy=0`,
`async_shaders=1`, audio 512 frames, JIT 64/176/32/16 MiB. The goal is to confirm
which gate is active in the latest build, because the last logs mixed two
builds.

Run with:

```ini
speed=100          # honest fps; do not use auto for this measurement
profile=on
framelog=1
audio=on
async_shaders=1
shader_workers=0
jit_cache_mb=0
```

Then repeat the island-load section once with `audio=off` (null sink). Capture
`eden.log`, `frames.log`, `eden.previous.log`.

Read:

- `PS4 build:` and `PS4 options:` — prove which binary and options actually ran.
- `PS4 Pro mode: ..., CPU clock:` — confirm 1600 MHz.
- `PS4 JIT ...: cache clear N` per core — is the load still capacity-clearing?
- `PS4 guest waits` by class — `KReadableEvent` (audio/GPU fence), `KThread`/
  `KSemaphore` (guest scheduling), or neither.
- `PS4 pipelines` — built/skipped during the load and during the plateau.
- `frames.log` gaps — the 30 Hz grid and the 100 ms clusters.

Decision from this run:

- If the load still shows core 1/0 emitter saturation and cache clears, go to
  Phase 1.
- If `audio=off` removes the load stall and `KReadableEvent` dominates, the audio
  device is the gate; do Phase 4a before touching more cache code.
- If waits are `KThread`/`KSemaphore`, the guest is waiting on its own workers;
  go to Phase 4c (scheduling).

Do not change code until this run is read. It is one session and it prevents
another day of fixing the wrong thing.

### Phase 1 — make guest memory access cheap (fastmem)

This is the highest-leverage change, because it attacks both problems at once:

- It replaces the inline two-level page-table walk (two dependent loads) with a
  single base+offset access, cutting the ~29% memory-access share.
- It shrinks the emitted code per block substantially, because the walk is
  repeated for every load/store. Smaller loader blocks mean the 176 MiB cache
  holds far more of the loader, and the clear rate drops even before any eviction
  work.

Implementation:

**This is a 16 GiB virtual-address reservation, not 16 GiB of RAM.** The console
still has 8 GiB of GDDR5, the app still gets 4608 MiB of direct memory, and guest
RAM stays at 3648 MiB. The reservation commits no physical pages; the only
mapped part is an alias of the guest's existing 3648 MiB direct-memory block.

1. On PS4, reserve **16 GiB of virtual address space** with
   `sceKernelReserveVirtualRange` (2 MiB alignment). This is a hole in the
   console's 47-bit VA space, not an allocation.
2. Implement the PS4 branch of `HostMemory::Map(virtual_offset, host_offset,
   length)`. The existing guest mapping call already supplies the guest virtual
   address and the physical offset (`Memory::MapMemoryRegion` calls
   `host_buffer->Map(base, target - DramMemoryMap::Base, ...)`). Map the same
   direct-memory pages at `arena_base + virtual_offset` with
   `sceKernelMapDirectMemory(..., MAP_FIXED_FLAG, physical + host_offset, page)`.
   This is a second VA mapping of the same physical pages, not a second copy.
3. Leave the rest of the 16 GiB unmapped as guard pages, and add the matching
   PS4 `Unmap`/`Protect` handling so the alias follows guest unmaps and
   protections. The guest DRAM ends at `0x20002c000` + 3648 MiB ≈ 11.6 GiB;
   `DramMemoryMap::Base` (`0x80000000`) is the **physical** base, not the guest
   virtual offset.
4. Set `fastmem_pointer = arena_base` (the arena is indexed by guest virtual
   address; do **not** subtract `DramMemoryMap::Base`) and
   `fastmem_address_space_bits = 34`. The guest DRAM window fits below 16 GiB.
   Enable `fastmem_exclusive_access` only after the normal loads/stores pass.
5. Keep the software page table as the fallback for MMIO, unmapped pages, and
   any access that faults. Dynarmic's SIGSEGV handler already has the fastmem
   callback path; verify it is installed and works under Orbis (`sigaction` is
   already used by the sampler). Gate the whole path behind a diagnostic flag
   (and change the PS4 `IsFastmemEnabled()` from `return false` only for that
   flag) so a console run can fall back without a rebuild.
6. Extend `tools/jit-harness` with a fastmem configuration (16 GiB VA
   reservation, guest RAM aliased at its guest virtual address) and run the
   existing regression matrix before the console build.

Why this is safe enough to try: only the guest RAM pages are mapped inside the
16 GiB arena; everything else is an unmapped guard page. An out-of-range access
therefore faults instead of landing in unrelated memory, and a fault falls back
to the existing checked page-table path. The failure mode is a wrong access, so
the harness and a full game run are mandatory. If the alias cannot be mapped
with the requested fixed address, fail closed and keep software page tables.

Expected: **10–20%** on the plateau if the fastmem path works, plus a large
reduction in loader block size and cache clears. If fastmem cannot be made safe
on Orbis, fall back to Phase 2's flat table (one load instead of two, ~3–5%).

Gate: harness passes; console run reaches the airport with the flag on; no
`Unmapped Write32`, no wrong-access crash. Rollback: flag off, software page
tables, no rebuild of the rest of the plan.

### Phase 2 — smart JIT caching (evict cold code instead of clearing everything)

Even with smaller blocks, the total code can exceed the cache. The correct fix
is not a bigger cache; it is to **evict cold blocks and keep the hot ones**.

**2a. Verify the existing block-reuse path.** The code already keeps blocks
across a guest instruction-cache flush and proves them against guest memory
before re-entry. Keep `block_reuse=1` and `page_reuse=1`; read the per-window
counters (`flushes`, `blocks kept`, `proved`, `recompiled`). Do not add a second
reuse mechanism before this one is confirmed on the current build.

**2b. Replace the capacity clear with cold-region eviction.** The first partial
reclaim failed because it reused a host range without preserving every live
transfer into it. The machinery to do it correctly already exists from the
block-reuse work:

- choose a cold region (loader blocks after the load, or the oldest compile
  generation);
- unpatch every inbound direct jump to blocks in that region (the same
  `Unpatch` used by the flush path);
- clear their fast-dispatch table entries and remove them from the RSB;
- mark the blocks invalid, then reuse the host range;
- leave `patch_information` for the surviving blocks so the direct-jump network
  can be rebuilt lazily.

Add counters for `evicted blocks`, `evicted bytes`, `failed evictions`, and
`recompiled after eviction`. If any inbound reference cannot be proven cut, fall
back to the old full clear and log it. A silent partial eviction is worse than a
clear.

This is a change to the JIT invalidation core; it must pass dynarmic's
self-modifying-code tests and the harness before the console. If it is too risky,
the fallback is **reserve-then-map**: reserve a large VA range and map flexible
memory in 8–16 MiB chunks as the emitter advances, so unused cache is not
committed. That helps the memory budget but does not by itself solve a working
set larger than RAM; eviction is the real cure.

**2c. Rebalance per-core budgets from measurements.** The current split is
64/176/32/16 MiB. Fastmem will change block sizes and the high-water marks.
After Phase 1, record each core's peak live bytes and clear rate, then choose a
static split that fits the known-safe total (~288 MiB). Do not build a live
resizer unless the measurements show a static split cannot work; resizing a JIT
while it runs is much more dangerous than rebalancing between builds.

**2d. Add the right instrumentation.** A capacity clear currently reports only
"cache clear N with M blocks live". Add high-water bytes, average block size,
time spent emitting since the last clear, and the cost of the clear. That is
what makes the next decision measurable instead of guesswork.

Success: no capacity clear during the island load; hot game-loop code survives;
load completes; startup time drops.

Gate: zero capacity clears on the loader core through the load; no execution
corruption in the harness or game; gameplay emitter share falls. Rollback:
`block_reuse=0` restores the old behaviour; eviction can be disabled
independently if it is behind a flag.

### Phase 3 — true async shaders and a self-healing pipeline cache

This phase is what makes the game feel native in new areas, not just on the
already-warm route. It has two independent parts: move the whole shader build off
the render thread, and make the cache survive a cold start/crash without
recompiling in-frame.

**3a. Make the async path actually asynchronous.** Today the draw is skipped, but
the render thread still translates the shader and emits SPIR-V before the Vulkan
pipeline is queued. Change the miss path to:

1. On a cache miss, snapshot the pipeline key, the shader environments, and the
   Maxwell state the translator needs. Do not leave the worker reading live
   `Maxwell3D` registers or guest memory that the game can change.
2. Insert a `PendingPipeline` entry in the cache and return `nullptr` for this
   frame, exactly as the current skip path does.
3. Queue the **complete** build on the pipeline workers: Maxwell → IR →
   optimization → SPIR-V → `vkCreateGraphicsPipelines`.
4. Publish the finished pipeline under a mutex and let the next frame's lookup
   find it. If the build fails, publish a failure marker so the game does not
   retry forever; log the key and the reason.
5. Deduplicate by pipeline key and bound the number of in-flight builds, so a
   scene transition cannot enqueue hundreds of compiles at once.

Keep the existing rule that small draws (index or vertex count ≤ 6) build
synchronously; those are usually full-screen quads and skipping them can leave a
visibly blank screen. Keep the compute path's equivalent skip.

Add one safety valve: if the same pipeline is still unbuilt after a small number
of frames (e.g. three), allow a single blocking build and log
`pipeline_late`. That should never happen on a warm route; if it does, the
prewarm/cache is incomplete, and a one-frame hitch is better than persistent
missing geometry or an infinite skip loop.

**3b. Size the compile pool for a console, not a desktop.** `shader_workers=0`
currently means `hardware_concurrency()-1` = **7 workers** on the 8-CPU PS4.
That is a desktop default. Cap it at 2–3 and keep the pool at background
priority. Test 1, 2, and 3 workers with the same cold scene and compare
`pipeline_build_us`/`pipeline_build_max_us` against guest frame time. The right
number is the smallest pool that hides a pipeline behind one or two frames
without stealing a guest core during the load.

**3c. Warm the cache deliberately; do not invent a second cache format
prematurely.** The disk cache already loads every serializable pipeline before
`system.Run()`. That is the prewarm path. Use it:

- After a build that adds or changes shaders, run the scripted route once with a
  cold cache so every pipeline on that route is serialized.
- On the next launch, verify `Total Pipeline Count` is in the hundreds and the
  load is short. If a pipeline is not serialized (guest-memory-dependent or
  non-serializable), add a small key/environment manifest only for those, and
  replay it on the loading screen. Do not build a parallel pipeline cache for
  pipelines the disk cache already handles.

**3d. Make cache persistence crash-safe.** The current cache is written on
destructor/load boundaries. A crash can leave a zero/cold cache, which then
recompiles every first-use pipeline in-frame. Save periodically (or after a
batch of new pipelines) on the existing serialization thread, write to a
temporary file, fsync, and rename. Keep the last known-good cache file as a
fallback. A cache-only backup is not the package backup the user ruled out; it
is what prevents a crash from turning the next launch into a cold-compile
session. Validate the cache version and key layout on load; on mismatch,
rebuild and log, never use stale data.

**3e. Measure the shader path.** For each 10 s window, read:

- `PS4 pipelines: N built, X ms total, Y ms longest, Z unbuilt-work skipped`.
- `Total Pipeline Count` at load.
- The frame gaps in the same window.

Acceptance for the warm route: `0 built`, `0 skipped`, and no missing geometry.
For a cold/new area: builds are allowed, but they must happen on workers, the
longest build must not appear as a frame gap, and any skipped draw must resolve
within a frame or two.

Gate: no render-thread translation on a miss; no visible missing geometry after
warm-up; no pipeline build appears as a >36 ms frame on the warm route. Rollback:
`async_shaders=0` restores blocking draws; the disk cache remains usable.

### Phase 4 — native frame pacing: audio, scheduling, presentation

Do this after the CPU and shader work, because it is where the remaining
non-JIT waits show up.

**4a. Stop the guest waiting on the audio device.** The current sink opens 512
frames (10.67 ms) with an 8-buffer queue and a dedicated `PS4AudioOut` thread.
The guest's `KReadableEvent` wait at the device rate is what pins frames at
44 ms. Keep the 512-frame period; do not shrink to 256. Instead:

- let the audio thread own the device drain and queue ahead within the existing
  ring;
- ensure `RequestUpdateAudioRenderer` never waits for a device buffer beyond a
  small, bounded lead;
- on underrun, output silence and keep the clock, rather than stalling the guest;
- keep A/V sync by deriving the guest sample count from the device clock, not by
  blocking the render thread.

If this cannot be done without changing the guest-visible audio buffer count,
change the advertised count, not the device period. The goal is no frame whose
only reason for missing vsync is the audio period.

**4b. Keep the present path simple.** 30 fps on a 60 Hz display is two vsync
intervals. The current path already queues the VideoOut flip on the GPU instead
of waiting for GPU idle; keep that. Do not enable `async_presentation` while
VideoOut still waits for GPU completion. The acceptance metric is the frame-gap
distribution, not the presence of a present thread.

**4c. Scheduling and wake latency.** If Phase 0 shows `KThread`/`KSemaphore`
dominating, test thread placement: guest cores on separate physical cores,
audio on its own core at critical priority, shader workers at background
priority. Test the seventh-core package attribute (`0x00010000`) only if the
console actually exposes it; do not assume it from the CPU count. Measure
before/after with the same route.

**4d. Small JIT wins, last.** Isolate the two `low_accuracy` flags:
`DisableVerification` alone may be safe (it only skips the compile-time IR
check); `Unsafe_IgnoreStandardFPCRValue` is the one that stalled the loader, so
keep it off. Try LTO/`-O3` for the eboot if the toolchain supports it. Try
`skip_reverb=1` only if Phase 0 shows the main thread waiting on the DSP; the
audio thread is mostly parked and changing the game's sound is not worth an
unmeasured win.

**4e. Classify the remaining long frames before blaming the renderer.** The
notes show isolated 1.3–4.2 s frames that are asset loads, not pacing. Use the
sampler and the host/guest split to tell which side they are on:

- if they are guest decompression/parsing, they are load transitions and the
  only lever is the JIT work in Phases 1–2;
- if they are host texture/buffer uploads or allocator stalls, add staging and
  asynchronous upload, warm the relevant guest assets, and cap the texture/
  buffer cache so it evicts instead of allocating mid-frame;
- if they are guest waits on a fence or the audio device, fix the producer, not
  the wait.

Do not call a scene transition a steady-state frame-time failure; record it
separately. A native game also has load transitions. What it does not have is a
4 s hitch in free roam.

Gate: speech scene has no audio-pinned 44 ms cluster; no dropouts or A/V drift;
no regression in frame time. Rollback: restore the previous audio path; the
settings are independent.

### Phase 5 — acceptance and soak

Measure with `speed=100`, not `auto`. Use the same save and the same scripted
route every time: boot → island load → airport → plaza → shop → bridge/beach →
one interior → dialogue → save/quit. Record a 10-minute gameplay run, then a
30-minute soak.

Acceptance:

| Area | Target | How |
|---|---|---|
| Speed | `speed=100`; 10 s windows at ≥29.5 fps after load, no window below 27 fps on the route | `PS4 performance` lines |
| Frame pacing | median 33.3 ms; p95 ≤ 36 ms; p99 ≤ 50 ms; no >100 ms frame in free roam after warm-up | `frames.log` |
| Island load | zero capacity clears on the loader core; no multi-second JIT freeze; airport reachable | `PS4 JIT ... cache clear`, `frames.log` |
| Startup | no regression vs Phase 0; target ≤30 s to first frame | log timestamps |
| Shaders (warm) | 0 runtime builds, 0 skips, no visible missing geometry | `PS4 pipelines`, visual check |
| Shaders (cold/new area) | builds on workers only; no build appears as a frame gap; skips resolve within 1–2 frames | `PS4 pipelines` + `frames.log` |
| Audio | no dropouts, no A/V drift, no audio-pinned frame >36 ms | speech scene + audio listen |
| Memory | no `std::bad_alloc`, no `VK_ERROR_OUT_OF_DEVICE_MEMORY`, direct memory stable over 30 min | `eden.log`, `LogDirectMemory` |
| Stability | no crash, save/load works, 30-minute soak completes | `crash.log`, rerun |
| Load transitions | long frames classified as asset loads are no worse than Phase 0 and do not occur in free roam | profiler + `frames.log` |

For each phase, report the delta against the previous phase, not against a
different scene or a different build. A phase that does not move the distribution
is reverted or left off; do not stack unmeasured changes.

## Order and rollback

| Phase | Change | Gate | Rollback |
|---|---|---|---|
| 0 | Baseline only | Logs identify the active gate | None |
| 1 | Fastmem | Harness + airport run; no wrong access | Flag off, software page table |
| 2 | JIT eviction | No capacity clear; no corruption | `block_reuse=0`, full clear |
| 3 | True async + cache | No render-thread translation; no visible holes after warm-up | `async_shaders=0` |
| 4 | Audio/scheduling | No audio-pinned frames; no dropouts | Restore previous sink/pacing |
| 5 | Acceptance | Table above | Revert the failing phase |

One build per phase. Do not change code during a run the user wants to observe.
If a phase fails, fix the cause or leave it off; do not hide it with a setting.

## Implementation status (2026-11-17)

Phase 1 and Phase 4 are implemented, together with the safe parts of Phases 2
and 3. Nothing here has run on the console: the Orbis SDK is not installed in
this environment (`/opt/pacbrew/ps4/openorbis` is absent), so the PS4-only
branches could not be compiled or packaged. The native Dynarmic harness was
rebuilt and passes 168 zstd runs plus the torture matrix, including a new
`fastmem` mode that drives the same direct load/store path through a 39-bit
arena. That is evidence for the fastmem mechanism, not for the PS4 mapping.

| Phase | State | Gate before it is called done |
|---|---|---|
| 1 Fastmem | Implemented, default **off** (`fastmem=0`): 34-bit arena, 16 KiB-aligned direct-map alias, software fallback for anything else | Console A/B with `fastmem=1` on airport, bridge and save: no wrong access, loader clear count and bytes/block compared |
| 2 JIT | Per-clear high-water logging (used KiB, % of cache, bytes/block, emission ms); block reuse across guest flushes was already in the tree | Read those lines from the Phase 1 run; eviction is only justified if capacity clears survive fastmem |
| 3 Shaders | Default worker pool capped at 3 on PS4; driver pipeline cache written to a sibling temp file and atomically renamed, and a failed write no longer deletes the last good cache | `PS4 pipelines` shows no render-thread translation on first use of a new area; a cache survives a power cut during a flush |
| 4 Audio | Producer/consumer split: a render thread may run two 512-frame buffers ahead, the output thread alone owns `sceAudioOutOutput`, and a 50 ms starvation fallback submits silence | Speech scene: no 44 ms audio-pinned cluster, no dropout, A/V drift within one frame |
| 5 Acceptance | Blocked on console and SDK | Table above |

Deliberately not attempted: cold-block eviction inside `BlockOfCode`. Dynarmic's
cache is one bump-allocated block and block references are absolute, so
reclaiming a sub-range means unlinking every patch, fast-dispatch entry, RSB
entry and block-range record and then proving none survived. A partial version
is a code-corruption risk that cannot be validated without the console; the
instrumentation above is the prerequisite that decides whether it is needed.

Also not attempted: Maxwell-to-SPIR-V translation off the render thread. The
current `GraphicsEnvironment` reads guest shader memory lazily, so queueing it
without a byte-exact snapshot would translate whatever the guest writes next.
The cache-key hash proves shader identity, not the instruction bytes the worker
will read.

The tree currently contains all of the above; for console measurement, land it
one phase at a time. A phase that does not move the distribution is reverted or
left off, as the rollback table says.

## Console access I need

1. Confirm the model from the log line (it currently reports base mode,
   1600 MHz, 8 CPUs). If it is a PS4 Pro with Boost Mode off, that is a free
   check before any code; the current evidence says base PS4.
2. FTP write access to `/data/ACNH/` and the package upload path, plus the
   ability to install and launch the package.
3. One baseline session: install the current build, boot to the island load,
   let it sit for 3 minutes, then play for 5 minutes. I will pull the logs and
   read them before changing code.

After that, the order is Phase 1 (fastmem) → Phase 2 (JIT eviction) →
Phase 3 (true async shaders/pipeline cache) → Phase 4 (audio/scheduling) →
Phase 5 (acceptance). Each phase is one build, one run, and a log comparison
against the previous phase.

## Why this plan and not another settings pass

The settings surface is exhausted: GPU accuracy is dead, resolution does not
move the frame, the shader cache is warm, the audio period was already halved
once, and low accuracy is a regression. The two remaining costs are inside the
JIT: **two dependent loads per guest memory access** and **recompiling code that
was thrown away**. The shader path is a third, separate native-feel issue: the
current async setting skips the draw but still translates the shader on the
render thread, and a cold cache can turn a first use into a hitch.

Fastmem attacks the memory cost and the loader block size. Cold-block eviction
attacks the capacity clears. True async plus a crash-safe pipeline cache attacks
the first-use hitches. Audio decoupling attacks the remaining 10.67 ms frame
pins. That is the whole plan; there is no clock to unlock and no setting left
that moves these numbers.
