// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <orbis/AudioOut.h>
#include <unistd.h>
#include "audio_core/sink/ps4_sink.h"
#include "common/logging.h"
#include "common/ps4_diagnostics.h"
#include "common/thread.h"

namespace AudioCore::Sink {
namespace {
// The device drains one buffer per frames/TargetSampleRate. At 1024 frames that is 21.33 ms —
// 64% of a 30 Hz frame — and it showed up in the frame log as gaps clustered on multiples of
// 21.3 ms while the attendant speaks. 512 halves the quantisation to 10.67 ms for one extra
// sceAudioOutOutput call per period. The open call is offered the preferred width first and the
// old one second: the accepted widths are a property of the hardware, so a rejected 512 must not
// leave the sink dead.
constexpr u32 kPreferredFramesPerBuffer = 512;
constexpr u32 kFallbackFramesPerBuffer = 1024;
constexpr u32 kQueueBuffers = 8;
// Rendering and draining are separate threads. The producer may run at most kLeadBuffers ahead of
// the device, which bounds added A/V latency to two 10.67 ms periods while still letting the guest
// ADSP hand its buffers back without waiting for the device to finish the previous one.
constexpr u32 kOutputSlots = 4;
constexpr u32 kLeadBuffers = 2;
constexpr size_t kNoSlot = static_cast<size_t>(-1);
class PS4SinkStream final : public SinkStream {
public:
    PS4SinkStream(Core::System& system_, u32 channels, StreamType type_)
        : SinkStream{system_, type_} {
        system_channels = channels;
        device_channels = 2;
        if (type != StreamType::In) {
            // ps4.ini audio_buffer=N overrides the preferred width; keep it within the buffer
            // array below, which is sized for the fallback of 1024 frames.
            const u32 configured = Common::PS4Diagnostics::audio_frames.load();
            const u32 preferred = configured == 0
                                      ? kPreferredFramesPerBuffer
                                      : std::min(configured, kFallbackFramesPerBuffer);
            port = sceAudioOutOpen(0xff, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, preferred,
                TargetSampleRate, ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
            if (port >= 0) {
                frames_per_buffer = preferred;
            } else {
                LOG_WARNING(Audio_Sink, "PS4 AudioOut rejected {} frames ({:#x}), retrying with {}",
                            preferred, u32(port), kFallbackFramesPerBuffer);
                port = sceAudioOutOpen(0xff, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0,
                    kFallbackFramesPerBuffer, TargetSampleRate, ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
                if (port >= 0) {
                    frames_per_buffer = kFallbackFramesPerBuffer;
                }
            }
            if (port < 0) {
                LOG_ERROR(Audio_Sink, "PS4 AudioOut open failed: {:#x}", u32(port));
                throw std::runtime_error{"PS4 AudioOut unavailable"};
            }
            LOG_INFO(Audio_Sink,
                     "PS4 AudioOut opened: port={}, 48000 Hz stereo, {} frames/buffer ({:.2f} ms), "
                     "{} guest channels, {} buffers of render-ahead",
                     port, frames_per_buffer, 1000.0 * frames_per_buffer / TargetSampleRate,
                     channels, kLeadBuffers);
        } else {
            LOG_WARNING(Audio_Sink, "PS4 microphone capture supplies silence");
        }
    }
    ~PS4SinkStream() override { Finalize(); }
    void Start(bool = false) override {
        if (running.exchange(true)) return;
        if (worker.joinable()) worker.join();
        if (output_worker.joinable()) output_worker.join();
        if (render_worker.joinable()) render_worker.join();
        {
            std::scoped_lock lock{buffer_mutex};
            free_slots = kOutputSlots;
            ready_count = 0;
            for (u32 slot = 0; slot < kOutputSlots; ++slot) {
                free_slots_array[slot] = slot;
            }
        }
        paused = false;
        try {
            if (type == StreamType::In) {
                worker = std::thread([this] { Input(); });
            } else {
                // Start the drain first: it waits for the producer, and it is the thread that owns
                // the device. The producer then fills the lead and waits on its own boundary.
                output_worker = std::thread([this] { Output(); });
                render_worker = std::thread([this] { Render(); });
            }
        } catch (...) {
            running = false;
            paused = true;
            space_cv.notify_all();
            ready_cv.notify_all();
            if (output_worker.joinable()) output_worker.join();
            if (render_worker.joinable()) render_worker.join();
            if (worker.joinable()) worker.join();
            throw;
        }
    }
    void Stop() override {
        running = false;
        paused = true;
        SignalPause();
        space_cv.notify_all();
        ready_cv.notify_all();
        if (worker.joinable()) worker.join();
        if (output_worker.joinable()) output_worker.join();
        if (render_worker.joinable()) render_worker.join();
    }
    void Finalize() override {
        Stop();
        if (port >= 0) {
            sceAudioOutClose(port);
            port = -1;
        }
    }
private:
    void Input() {
        Common::SetCurrentThreadName("PS4AudioIn");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
        std::array<s16, kFallbackFramesPerBuffer * 2> buffer{};
        while (running) {
            ProcessAudioIn(buffer, frames_per_buffer);
            usleep(frames_per_buffer * 1000000ULL / TargetSampleRate);
        }
        running = false;
        paused = true;
        SignalPause();
    }
    /// Producer: consumes the guest ADSP buffers and fills host slots. This no longer waits for
    /// the device, so a guest render command is acknowledged as soon as its samples are copied.
    void Render() {
        Common::SetCurrentThreadName("PS4AudioRender");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
        while (running) {
            size_t slot{};
            {
                std::unique_lock lock{buffer_mutex};
                space_cv.wait(lock, [this] {
                    return !running || (free_slots > 0 && ready_count < kLeadBuffers);
                });
                if (!running) break;
                slot = free_slots_array[--free_slots];
            }
            ProcessAudioOutAndRender(buffers[slot], frames_per_buffer);
            {
                std::scoped_lock lock{buffer_mutex};
                ready_array[ready_count++] = slot;
            }
            ready_cv.notify_one();
        }
        ready_cv.notify_one();
    }
    /// Consumer: drains host slots at the device's own pace. If the producer stalls for longer
    /// than the fallback timeout, it submits silence rather than leaving the device unfed.
    void Output() {
        Common::SetCurrentThreadName("PS4AudioOut");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
        std::array<s16, kFallbackFramesPerBuffer * 2> silence{};
        while (running) {
            size_t slot{kNoSlot};
            {
                std::unique_lock lock{buffer_mutex};
                if (!ready_cv.wait_for(lock, std::chrono::milliseconds(50),
                                       [this] { return !running || ready_count > 0; })) {
                    slot = kNoSlot;
                } else if (!running) {
                    break;
                } else {
                    slot = ready_array[--ready_count];
                }
            }
            const s16* data = slot == kNoSlot ? silence.data() : buffers[slot].data();
            const int result = sceAudioOutOutput(port, data);
            if (result < 0) {
                LOG_ERROR(Audio_Sink, "PS4 AudioOut output failed: {:#x}", u32(result));
                break;
            }
            if (slot != kNoSlot) {
                {
                    std::scoped_lock lock{buffer_mutex};
                    free_slots_array[free_slots++] = slot;
                }
                space_cv.notify_one();
            }
            if (++Common::PS4Diagnostics::audio_buffers == 1) {
                LOG_INFO(Audio_Sink, "PS4 first audio buffer submitted");
            }
        }
        if (port >= 0) sceAudioOutOutput(port, nullptr);
        running = false;
        paused = true;
        SignalPause();
        space_cv.notify_all();
    }
    int port{-1};
    u32 frames_per_buffer{kFallbackFramesPerBuffer};
    std::atomic<bool> running{};
    std::thread worker;

    std::array<std::array<s16, kFallbackFramesPerBuffer * 2>, kOutputSlots> buffers{};
    std::array<size_t, kOutputSlots> free_slots_array{0, 1, 2, 3};
    std::array<size_t, kOutputSlots> ready_array{};
    u32 free_slots{kOutputSlots};
    u32 ready_count{};
    std::mutex buffer_mutex;
    std::condition_variable space_cv;
    std::condition_variable ready_cv;
    std::thread output_worker;
    std::thread render_worker;
};
}

PS4Sink::PS4Sink(std::string_view) {
    const int result = sceAudioOutInit();
    if (result != 0 && u32(result) != 0x8026000e) {
        LOG_ERROR(Audio_Sink, "PS4 AudioOut initialization failed: {:#x}", u32(result));
        throw std::runtime_error{"PS4 AudioOut initialization failed"};
    }
}
PS4Sink::~PS4Sink() { CloseStreams(); }
SinkStream* PS4Sink::AcquireSinkStream(Core::System& system, u32 channels,
                                      const std::string&, StreamType type) {
    auto stream = std::make_unique<PS4SinkStream>(system, channels, type);
    // SinkStream::WaitFreeSpace waits for `queued_buffers < max_queue_size`, and nothing in this
    // tree ever calls SetRingSize, so the default 0 makes that condition unsatisfiable: every
    // ADSP render command pays the full 7 ms timeout, and once more than three buffers are queued
    // the wait cannot end at all — the app's RequestUpdateAudioRenderer would never get its reply.
    // Eight buffers is more than the guest ever keeps in flight, so the wait returns at once and
    // the send-ahead bound is left to the guest's own buffer count.
    stream->SetRingSize(kQueueBuffers);
    stream->SetDeviceVolume(device_volume);
    stream->SetSystemVolume(system_volume);
    auto* result = stream.get();
    streams.push_back(std::move(stream));
    return result;
}
void PS4Sink::CloseStream(SinkStream* stream) {
    std::erase_if(streams, [stream](const auto& entry) { return entry.get() == stream; });
}
void PS4Sink::CloseStreams() { streams.clear(); }
void PS4Sink::SetDeviceVolume(f32 volume) {
    device_volume = volume;
    for (auto& stream : streams) stream->SetDeviceVolume(volume);
}
void PS4Sink::SetSystemVolume(f32 volume) {
    system_volume = volume;
    for (auto& stream : streams) stream->SetSystemVolume(volume);
}
}
