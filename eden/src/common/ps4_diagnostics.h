// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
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
// ps4.ini "audio_buffer=256": frames per AudioOut buffer; 0 keeps the built-in 512. The device
// period is the quantisation of any frame that is waiting on audio, so 256 vs 512 vs 1024 changes
// the gap a light frame lands on (33.33 ms + one period) without touching anything else. It exists
// as a setting because that test used to cost a rebuild and an install.
inline std::atomic<u32> audio_frames{0};
// ps4.ini "async_shaders=1": on a graphics/compute pipeline cache miss, draw with the unbuilt
// pipeline at all (skip the work) instead of blocking the frame on a condition variable.
// ps4.ini "shader_workers=N": compile workers; 0 keeps the built-in default. Off by default:
// skipping can flicker briefly and costs nothing the 433-pipeline disk cache doesn't already cover.
inline std::atomic<bool> async_shaders{false};
inline std::atomic<u32> shader_workers{0};
// ps4.ini "audio_ungated=1": release registered AudioOut buffers on the 5 ms tick instead of
// waiting for the device to drain them, and signal the buffer event as soon as a buffer is
// registered. The guest's audio thread then never blocks waiting for the hardware; buffers queue
// in the sink (0.68 s of sample ring, the guest's own 32-buffer cap) and play at the device's
// rate either way. This is the experiment that says whether the 44 ms frame is the guest waiting
// on the audio period: if it is, frames should collapse to the 33.33 ms vsync with it on.
inline std::atomic<bool> audio_ungated{false};
// The compile stamp of the frontend, so anything else that writes a log file can name the build it
// came from instead of carrying its own __DATE__ that a partial rebuild would leave stale.
inline std::atomic<const char*> build_stamp{"unknown"};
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
// Runtime pipeline builds on the render thread (vk_pipeline_cache.cpp): a cache miss that has to
// compile Maxwell→SPIR-V and let RADV's ACO do its work costs a hitch right there. Counted per
// window so a stall line with no JIT clear and a non-zero count here names shader compilation as
// the cause instead of leaving it a guess.
inline std::atomic<u64> pipeline_builds{};
inline std::atomic<u64> pipeline_build_us{};
inline std::atomic<u64> pipeline_build_max_us{};
// Draws skipped because their pipeline was still compiling while async_shaders=1 (graphics only;
// compute misses are counted on the compute path). This is what makes "async" observable: if this
// stays zero across runs, runtime compiles are not reaching the rasterizer at all.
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
// The same waits, keyed by *which guest thread* parked: the class slot says the wait was on a
// KReadableEvent, this says whether it was the game's frame thread doing it (the question that
// decides whether the audio period is the frame's gate). tid comes from KThread::GetThreadId and
// name from Core::GetThreadName (guest memory); an unnamed thread is filed under tid=<hex>.
constexpr int kGuestThreadSlots = 8;
struct GuestThreadSlot {
    u64 tid{};
    char name[28]{};
    u64 us{};
    u64 count{};
};
inline GuestThreadSlot guest_thread_waits[kGuestThreadSlots]{};
inline void NoteGuestWaitThread(u64 us, u64 tid, const char* name) {
    while (guest_wait_lock.test_and_set(std::memory_order_acquire)) {
    }
    GuestThreadSlot* free_slot = nullptr;
    for (int i = 0; i < kGuestThreadSlots; i++) {
        GuestThreadSlot& slot = guest_thread_waits[i];
        if (slot.tid == tid) {
            slot.us += us;
            slot.count++;
            guest_wait_lock.clear(std::memory_order_release);
            return;
        }
        if (!slot.tid && !free_slot) {
            free_slot = &slot;
        }
    }
    if (!free_slot) {
        free_slot = &guest_thread_waits[0];
        for (int i = 1; i < kGuestThreadSlots; i++) {
            if (guest_thread_waits[i].us < free_slot->us) {
                free_slot = &guest_thread_waits[i];
            }
        }
    }
    free_slot->tid = tid;
    free_slot->us = us;
    free_slot->count = 1;
    std::snprintf(free_slot->name, sizeof(free_slot->name), "%s", name);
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
