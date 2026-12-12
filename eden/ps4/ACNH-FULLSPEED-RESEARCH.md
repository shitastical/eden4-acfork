# ACNH on a base PS4 — how full speed is actually reached

This replaces the guesswork in the earlier plan with one question: **where do the
12 milliseconds go?** Everything below is either measured on the console or is a
hardware fact with a source.

Target: 33.3 ms per frame (30.0 fps) average on the measured route.


## 1. The hardware we are fighting

| Fact | Value | Source |
|---|---|---|
| CPU | AMD Jaguar, 2 clusters × 4 cores, **1.6 GHz**, no boost | PS4 spec / PCSpecs |
| Decode | **2-wide** (2 instructions/cycle, max) | AMD Jaguar (Family 16h) |
| L1 | 32 KiB I + 32 KiB D per core | AMD |
| L2 | **2 MiB shared per 4-core cluster** | AMD |
| L2 miss latency | **200+ cycles**, ~**8 outstanding misses** per core before the fill buffer wedges | AMD GDC16, "Taming the Jaguar" |
| Single-thread | Geekbench 6 single ≈ **310** | PCSpecs |

Two consequences drive the whole plan:

1. **Dependent loads are catastrophic.** A load that misses L2 costs 200+ cycles
   and the core can only keep ~8 of them in flight. Two *dependent* loads
   (load the directory → load the entry) multiply that into a serial stall.
2. **Extra cores are nearly free, extra serial work is not.** 1.6 GHz with 2-wide
   decode means the emulator's own bookkeeping is expensive relative to the
   guest work it enables.

For scale: a modern desktop core has roughly 8× this single-thread performance.
"Full speed" here means the JIT must reproduce a 2017 ARM64 game's frame in
about one eighth of a modern core's budget while also emulating memory.


## 2. Where the frame actually goes (measured)

Current run, airport, 4,763 frames:

```
game 22.0 fps, frame 45.4 ms, mean |offset| from the 16.67 ms vblank grid = 2.2 ms
PS4 gpu path: 97 draws/frame, 6.3 ms recording, 2.7 ms submitting
PS4 gpu hle : 2.9 ms in the guest draw call (29 us/draw)
GPU idle 0.0 ms/frame, 60 vblanks/s, async shaders warm
PS4 atomics : 11,600 exclusive ops/frame (all through the slow callback path)
callbacks   : 18,900 guest memory accesses/frame that left the inline walk
cores       : ~2.8 of 6 busy, one core parked
```

The vblank offset of 2.2 ms proves the frame is **work-bound, not waiting**:
a vsync-locked frame would sit within a few tenths of a millisecond of a
multiple of 16.67 ms, and 22.0 fps is not 2 vblanks (33.3) or 3 (50.0).

Budget for 30 fps:

```
33.3 ms available
- 11.7 ms  our renderer (record 6.3 + submit 2.7 + draw-call HLE 2.9)
- ~31 ms   guest execution + emulator bookkeeping (the remainder)
= -9.4 ms  deficit
```

So even a **perfect** renderer does not reach 30 fps. The win has to come from
guest execution, and the largest measured slice of guest execution is guest
memory access, which the earlier notes put at **~29% of one core**.


## 3. The keystone: fastmem is not an optimisation, it is the missing fast path

The code proves the coupling (`core/arm/dynarmic/arm_dynarmic_64.cpp`):

```cpp
config.fastmem_exclusive_access = false;      // __OPENORBIS__, line 274
config.recompile_on_exclusive_fastmem_failure = false;
```

and (`dynarmic/backend/x64/emit_x64_memory.h`):

```cpp
void EmitExclusiveLock(...) { if (conf.HasOptimization(Unsafe_IgnoreGlobalMonitor)) return; ... }
```

`Unsafe_IgnoreGlobalMonitor` *is* set by the Auto accuracy path, so the JIT's
inline exclusive path would be lock-free. It is never used, because
`fastmem_exclusive_access` is off, so **every guest LDXR/STXR falls back to the
C++ monitor**: a callback, a two-level page-table walk, a spin lock, a memcpy.
That fallback is what produces both the 11,600 "atomics" and most of the 18,900
"memory callbacks" per frame — they are the same instructions.

Everything that matters follows:

| Path | Today (fastmem off) | With a correct arena |
|---|---|---|
| Normal load/store | 2 dependent loads (2× possible 200-cycle miss) | **1** load |
| LDXR/STXR | callback + walk + spin lock + memcpy | inline, lock-free |
| Misaligned access | page-table check | inline, boundary check only |

### Why it was turned off, and why that is fixable

The arena is a 16 GiB virtual reservation indexed by guest virtual address
(`fastmem_address_space_bits = 34`). Guest pages are **4 KiB**; the aliases are
created with `sceKernelMapDirectMemory` at **16 KiB** granularity. A guest remap
of 4 KiB therefore cannot be represented: the alias keeps pointing at the old
physical page, and since the JIT never consults the page table on this path,
execution reads stale data. That is the documented loading hang.

The fix is not about the arena being wrong — it is that **alias granularity must
equal guest page granularity**. Work to do, in order:

1. **Smoke test the platform assumption.** Write a tiny PS4 test that:
   maps a direct-memory block, aliases it at 4 KiB alignment, writes through the
   alias, and reads through the original; repeats at 16 KiB. If 4 KiB aliases
   work, the rest of this workstream is viable. If they do not, stop and fall
   back to W2.
2. **Alias per contiguous physical run, aligned to 4 KiB.** Guest RAM is
   allocated in contiguous runs, so the number of mappings stays proportional to
   allocations, not pages (≈933k pages ≠ ≈933k syscalls).
3. **Make remap update the alias.** `MapRegion`/`UnmapRegion`/`ProtectRegion` in
   `core/memory.cpp` already take 4 KiB granularity; they must rebuild the alias
   for exactly the range touched, and the JIT must be told to invalidate.
4. **Verify with an integrity probe, not by eye.** After load and after 60 s in
   the airport, checksum guest RAM regions that were remapped and compare against
   the non-aliased read. Loading without a hang is necessary, not sufficient.

Expected: **−6 to −9 ms/frame** (29% of one core is memory access; collapsing two
dependent misses to one, and removing the atomic fallback, should take most of
it). Risk: high, because a wrong alias is silent data corruption. Gate: the
integrity probe must pass for a 30-minute soak before it is enabled by default.


## 4. Workstreams, ranked by expected value per risk

| # | Workstream | Expected | Risk | Depends on |
|---|---|---|---|---|
| W1 | 4 KiB fastmem arena + inline exclusives | −6…−9 ms | High | smoke test |
| W2 | Exclusive fast path without fastmem | −1…−3 ms | Medium | none |
| W3 | Renderer: submits and pass-end barriers | −2…−4 ms | Low | none |
| W4 | Dispatch/glue + honest profiler attribution | −0…−3 ms | Low | instrument first |
| W5 | Audio DSP and thread placement | −0…−2 ms | Low | `skip_reverb` test |
| W6 | JIT emission off the frame thread | −1…−2 ms | Medium | none |

### W2 — exclusive ops without the arena

If W1's smoke test fails, recover most of the atomic cost directly: emit
LDXR/STXR as a monitor-only sequence (mark/check the reservation, then a plain
inline page-table load/store) instead of calling `ExclusiveRead32`/`Write32`.
The reservation bookkeeping stays exactly as correct as it is today; only the
guest memory access moves back onto the JIT's inline walk. Removes the callback
and the lock from all 11,600 ops/frame.

### W3 — renderer (independent of everything else)

- `Scheduler::SubmitExecution` **always** submits the upload command buffer and
  always records a `TRANSFER→ALL_COMMANDS` barrier into it, even when nothing was
  uploaded. At ~1.35 ms per `vkQueueSubmit` on this driver and ~2 submits/frame,
  skipping the empty upload submit is worth ~1.3 ms.
- `EndRenderPass` emits a `GENERAL→GENERAL` barrier per attachment with
  `dstAccess = shader R/W + color R/W + depth R/W` and a full graphics|compute
  stage mask. Narrow `srcStage`/`dstStage`/`dstAccess` per aspect (color vs
  depth) so a pass end does not fence the entire pipeline.
- Recording is 6.3 ms/frame for 97 draws (65 µs/draw). Instrument passes/frame
  and barriers/frame first; if passes are many, merging identical consecutive
  passes is the next lever.

### W4 — dispatch and honest attribution

`CPUCore_1` spends 34–47% in "jit-glue" while executing ~0.7% guest code, and
`CPUCore_0` shows 53–63% "other" — JIT code the sampler's host→guest block map
lost (`ps4_sampler_reset_blocks()` wipes the map for **all** cores when any one
core clears its cache). Two fixes: re-register blocks after a reset, and count
blocks per core. Only then is it knowable whether the frame core is
dispatch-bound. BlockLinking / ReturnStackBuffer / FastDispatch are already on
(`optimizations = all_safe_optimizations`), so this is measurement-led: act only
if the frame core shows real glue share.

### W5 — audio

Pending measurement: `skip_reverb=1` is set in `/data/ACNH/ps4.ini` and not yet
run. ACNHRecomp measured the I3DL2 reverb at ~20% of a core. Keep it only if the
frame time moves; it changes how the game sounds. Separately, keep every
non-critical worker off the two cores the guest cores use.

### W6 — JIT emission

Core 0 compiled 455,000 blocks and spent **32.8 s emitting** over a 308 s run,
and compilation happens on the guest thread that hits the unknown block. Options:
compile on a spare core ahead of the guest (pre-translation on block
entry-adjacent pages), or evict cold blocks instead of clearing the whole cache.
Gate this on W4's per-window "blocks compiled" counter so effort is not spent if
steady-state compilation is near zero.


## 5. Order of work and gates

1. **Instrument (1 build):** re-register the block map, add blocks-compiled and
   passes/barriers per frame, split exclusive fast/slow path. No behaviour change.
   Gate: every number in §2 is reproducible from the log alone.
2. **W3 (1 build):** skip empty upload submit, narrow pass-end barriers. Gate:
   record+submit drop by ≥1.5 ms with no visual change.
3. **W1 smoke test (1 build, test app only):** 4 KiB vs 16 KiB alias behaviour.
   Gate: writes through a 4 KiB alias are visible through the original mapping.
4. **W1 full (1 build):** alias rebuild on remap + integrity probe. Gate: load,
   airport, 30-minute soak, zero integrity failures, frame time −6 ms.
5. **W2 as fallback or additive** if W1 stalls.
6. Re-measure the acceptance table and decide whether 30 fps is reached or the
   remaining gap is guest work we cannot remove.

Each step is **one variable per console run**, measured at the same three
waypoints (interior 41 draws, airport 97 draws, heavy 168 draws) so the numbers
stay comparable.


## 6. What "full speed" realistically means

- W1 + W3 landing together puts the airport at roughly **33–36 ms**. That is
  28–30 fps — inside one vblank of target, i.e. the frame oscillates between
  2 and 3 vblanks instead of sitting at 3.
- Without W1 (W2 + W3 only), expect **~38–41 ms**: 24–26 fps, smoother but not
  30.
- The heavy 168-draw scenes will remain below 30 regardless; the target there is
  that they degrade to 25 fps instead of 9–14, because those windows were
  dominated by JIT emission and load-time code growth, not by the steady-state
  loop.

If W1 passes its integrity gate and the frame still exceeds 33.3 ms, the
conclusion is defensible: the remaining time is emulated instruction work on a
2-wide, 1.6 GHz core, and no further port-side optimisation closes it.
