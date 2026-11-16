// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>
#include <sys/types.h>
#include "common/common_types.h"
#include "common/logging.h"

extern "C" size_t sceKernelGetDirectMemorySize();
// The SDK declaration passes the output arguments by value.
extern "C" int EdenQueryDirectMemory(off_t, off_t, size_t, off_t*, size_t*)
    asm("sceKernelAvailableDirectMemorySize");

namespace Common::PS4Diagnostics {
// ps4.ini "inline_memory=0": use Dynarmic's memory callbacks instead of the inline page table walk.
inline std::atomic<bool> inline_memory{true};
// ps4.ini "direct_table=0": the inline walk decodes the packed entries instead of the direct values.
inline std::atomic<bool> direct_table{true};
// Sampling profiler (ps4_sampler.cpp); off by default, ps4.ini "profile=on" enables it.
inline std::atomic<bool> profiler{false};
// ps4.ini "jit_cache_mb=N": JIT code cache for every core in MiB; 0 keeps the built-in sizes.
// ps4.ini "jit_cache_mb<core>=N" overrides one core (jit_cache_mb1=160) and wins over both.
// A cache that is too small clears itself, which throws every translated block away and re-compiles
// it -- the biggest single stall this port has. The built-in sizes give the second core (which runs
// the loader's decompression and parsing, i.e. the largest blocks of the game) twice the space of
// the others; run P measured it filling 64 MiB and clearing it 32 times in 6 minutes.
inline std::atomic<u32> jit_cache_mb{0};
inline std::atomic<u32> jit_cache_mb_core[4]{};
// ps4.ini "framelog=1" (default): one line per presented frame in /data/ACNH/logs/frames.log.
inline std::atomic<bool> framelog{true};
// ps4.ini "audio_buffer=N": frames per AudioOut buffer; 0 keeps the built-in 512 (10.67 ms). The
// device period is the quantisation of a frame waiting on audio, so 256 halves it again at double
// the output syscall rate.
inline std::atomic<u32> audio_frames{0};
// ps4.ini "async_shaders=1": skip a draw whose graphics/compute pipeline is still building instead
// of blocking the frame on it. The pipeline is compiled on a worker either way; this only decides
// whether an unbuilt draw runs this frame.
inline std::atomic<bool> async_shaders{true};
// ps4.ini "shader_workers=N": pipeline compile workers; 0 keeps the hardware-derived default. A
// smaller pool leaves more of the console's cores to the guest.
inline std::atomic<u32> shader_workers{0};
// ps4.ini "speed=auto": adjust speed_limit every heartbeat so the guest's frame-based logic keeps
// advancing at 30 game-frames per wall second even when rendering is slower. Clamped, and skipped
// while the game is still loading, where a large multiplier would be harmful.
inline std::atomic<bool> auto_speed{false};
// ps4.ini "low_accuracy=1": enable the remaining Dynarmic speed flags on top of Auto (ignore the
// guest's standard FPCR rounding value and skip the IR verification pass). Proven to stall ACNH's
// loader on hardware: the guest never reaches the airport with this on, so it is off by default.
inline std::atomic<bool> low_accuracy{false};
// ps4.ini "skip_reverb=0": replace the HLE I3DL2 reverb with a plain copy. ACNHRecomp measured the
// reverb as ~20% of a core; off by default here because it changes the game's audio.
inline std::atomic<bool> skip_reverb{false};
// Guest memory accesses that left the JIT's inline page table walk (one 64-byte slot per core).
inline u64 memory_callbacks[4][8]{};
inline u64 MemoryCallbackTotal() {
    return memory_callbacks[0][0] + memory_callbacks[1][0] + memory_callbacks[2][0] + memory_callbacks[3][0];
}
// ps4.ini "output=1080": 1920x1080 VideoOut buffers instead of 1280x720 (+~13 MiB of direct memory).
inline std::atomic<bool> output_1080{false};
// The launcher's loading screen (1920x1080, 0xAABBGGRR): the game display shows it as its first
// frame, so it stays up while the game boots. Taken (and freed) by whoever exchanges it out.
inline std::atomic<std::vector<u32>*> loading_picture{nullptr};
// What VideoOut accepted for the launcher (PS4 Pro mode may refuse its first setup): the game
// display follows it.
inline std::atomic<bool> videoout_needs_1080{false};
inline std::atomic<bool> videoout_argb{false};
inline std::atomic<u64> composites{};
inline std::atomic<u64> flips{};
inline std::atomic<u64> audio_buffers{};
// Where the renderer's wall time goes, in microseconds: blocked waiting for VideoOut to release a
// display buffer (the GPU plus display latency), and blocked waiting for the GPU to go idle in the
// fallback flip path. Sampled per 10 s window next to the frame rate, they split a slow frame into
// "guest CPU" and "graphics" without a profiler running.
inline std::atomic<u64> buffer_wait_us{};
inline std::atomic<u64> gpu_idle_us{};
// Guest atomics per window (dynarmic's exclusive monitor, see ps4_count_exclusive): LDXR, STXR and
// the STXR that lost its reservation. Every one of them is a host call into the monitor plus a guest
// memory access shared by the three cores, so the rate sizes that part of a slow frame.
inline std::atomic<u64> exclusive_reads{};
inline std::atomic<u64> exclusive_writes{};
inline std::atomic<u64> exclusive_failures{};
// Kept-block cache across a guest instruction-cache flush: how many flushes kept their code, how
// many blocks that saved, how many were proved unchanged on re-entry, and how many had to be
// recompiled because the guest had really changed them.
inline std::atomic<u64> block_reuse_flushes{};
inline std::atomic<u64> block_reuse_kept{};
inline std::atomic<u64> block_reuse_proven{};
inline std::atomic<u64> block_reuse_recompiled{};
inline std::atomic<u64> presented_frames{};
inline std::atomic<const char*> stage{"waiting for guest display"};
// Runtime pipeline builds on the render thread: a cache miss that compiles Maxwell->SPIR-V and
// hands it to RADV is a hitch with no JIT clear to explain it. Counted per window so a stall line
// with a non-zero build here names shader compilation as the cause.
inline std::atomic<u64> pipeline_builds{};
inline std::atomic<u64> pipeline_build_us{};
inline std::atomic<u64> pipeline_build_max_us{};
// Draws skipped because async_shaders=1 and their pipeline was not built yet.
inline std::atomic<u64> pipeline_skips{};
inline void NotePipelineBuild(u64 us) {
    pipeline_builds.fetch_add(1, std::memory_order_relaxed);
    pipeline_build_us.fetch_add(us, std::memory_order_relaxed);
    u64 previous = pipeline_build_max_us.load(std::memory_order_relaxed);
    while (us > previous &&
           !pipeline_build_max_us.compare_exchange_weak(previous, us, std::memory_order_relaxed)) {
    }
}
// Guest blocking time inside svcWaitSynchronization (svc_synchronization.cpp): the one place an
// emulated thread parks. A frame that is CPU bound has to *run*; a frame whose threads wait on each
// other or on a GPU fence spends its wall time here. The slots keep the longest waits by object
// class (KSynchronizationObject::GetTypeName), so the next log says what a slow frame waits for.
constexpr int kGuestWaitSlots = 6;
struct GuestWaitSlot {
    const char* name{};
    u64 us{};
    u64 count{};
    u64 max_us{};
};
inline std::atomic<u64> guest_wait_us{};
inline std::atomic<u64> guest_wait_count{};
inline GuestWaitSlot guest_waits[kGuestWaitSlots]{};
inline std::atomic_flag guest_wait_lock = ATOMIC_FLAG_INIT;
inline void NoteGuestWait(u64 us, const char* name) {
    guest_wait_us.fetch_add(us, std::memory_order_relaxed);
    guest_wait_count.fetch_add(1, std::memory_order_relaxed);
    if (us < 2000) {
        return;  // only waits that can move a frame are worth a slot
    }
    while (guest_wait_lock.test_and_set(std::memory_order_acquire)) {
    }
    GuestWaitSlot* free_slot = nullptr;
    for (int i = 0; i < kGuestWaitSlots; i++) {
        GuestWaitSlot& slot = guest_waits[i];
        if (slot.name == name || (slot.name && name && std::strcmp(slot.name, name) == 0)) {
            slot.us += us;
            slot.count++;
            slot.max_us = std::max(slot.max_us, us);
            free_slot = nullptr;
            guest_wait_lock.clear(std::memory_order_release);
            return;
        }
        if (!slot.name && !free_slot) {
            free_slot = &slot;
        }
    }
    // No slot for this class yet: take a free one, otherwise the shortest total (it is a histogram).
    if (!free_slot) {
        free_slot = &guest_waits[0];
        for (int i = 1; i < kGuestWaitSlots; i++) {
            if (guest_waits[i].us < free_slot->us) {
                free_slot = &guest_waits[i];
            }
        }
    }
    free_slot->name = name;
    free_slot->us = us;
    free_slot->count = 1;
    free_slot->max_us = us;
    guest_wait_lock.clear(std::memory_order_release);
}

inline void Reset() {
    composites = 0;
    flips = 0;
    audio_buffers = 0;
    buffer_wait_us = 0;
    gpu_idle_us = 0;
    presented_frames = 0;
    stage = "waiting for guest display";
}

inline size_t LargestFreeDirect() {
    off_t start{};
    size_t largest{};
    if (EdenQueryDirectMemory(0, sceKernelGetDirectMemorySize(), 16384, &start, &largest) != 0)
        return 0;
    return largest;
}

inline void LogDirectMemory(const char* reason) {
    off_t start{};
    size_t largest{};
    const int result = EdenQueryDirectMemory(0, sceKernelGetDirectMemorySize(), 16384,
                                            &start, &largest);
    LOG_INFO(HW_Memory, "PS4 {}: direct memory query={:#x}, largest free block={} KiB",
             reason, u32(result), largest / 1024);
}
} // namespace Common::PS4Diagnostics
