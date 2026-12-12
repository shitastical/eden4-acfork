// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>

#include "audio_core/adsp/apps/audio_renderer/audio_renderer.h"
#include "audio_core/audio_core.h"
#include "audio_core/common/common.h"
#include "audio_core/sink/sink.h"
#include "common/logging.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/core_timing.h"

namespace AudioCore::ADSP::AudioRenderer {

AudioRenderer::AudioRenderer(Core::System& system_, Sink::Sink& sink_)
    : system{system_}, sink{sink_} {}

AudioRenderer::~AudioRenderer() {
    Stop();
}

void AudioRenderer::Start() {
    CreateSinkStreams();

    mailbox.Initialize(AppMailboxId::AudioRenderer);

    main_thread = std::jthread([this](std::stop_token stop_token) { Main(stop_token); });

    mailbox.Send(Direction::DSP, Message::InitializeOK);
    if (mailbox.Receive(Direction::Host) != Message::InitializeOK) {
        LOG_ERROR(Service_Audio, "Host Audio Renderer -- Failed to receive shutdown "
                                 "message response from ADSP!");
        return;
    }
    running = true;
}

void AudioRenderer::Stop() {
    if (!running) {
        return;
    }

    mailbox.Send(Direction::DSP, Message::Shutdown);
    if (mailbox.Receive(Direction::Host) != Message::Shutdown) {
        LOG_ERROR(Service_Audio, "Host Audio Renderer -- Failed to receive shutdown "
                                 "message response from ADSP!");
    }
    main_thread.request_stop();
    main_thread.join();

    for (auto& stream : streams) {
        if (stream) {
            stream->Stop();
            sink.CloseStream(stream);
            stream = nullptr;
        }
    }
    running = false;
}

void AudioRenderer::Signal() {
    signalled_tick = system.CoreTiming().GetGlobalTimeNs().count();
    Send(Direction::DSP, Message::Render);
}

void AudioRenderer::Wait() {
    auto msg = Receive(Direction::Host);
    if (msg != Message::RenderResponse) {
        LOG_ERROR(Service_Audio,
                  "Did not receive the expected render response from the AudioRenderer! Expected "
                  "{}, got {}",
                  Message::RenderResponse, msg);
    }
    PostDSPClearCommandBuffer();
}

void AudioRenderer::Send(Direction dir, u32 message) {
    mailbox.Send(dir, std::move(message));
}

u32 AudioRenderer::Receive(Direction dir) {
    return mailbox.Receive(dir);
}

void AudioRenderer::SetCommandBuffer(s32 session_id, CpuAddr buffer, u64 size, u64 time_limit,
                                     u64 applet_resource_user_id, Kernel::KProcess* process,
                                     bool reset) noexcept {
    command_buffers[session_id].buffer = buffer;
    command_buffers[session_id].size = size;
    command_buffers[session_id].time_limit = time_limit;
    command_buffers[session_id].applet_resource_user_id = applet_resource_user_id;
    command_buffers[session_id].process = process;
    command_buffers[session_id].reset_buffer = reset;
}

void AudioRenderer::PostDSPClearCommandBuffer() noexcept {
    for (auto& buffer : command_buffers) {
        buffer.buffer = 0;
        buffer.size = 0;
        buffer.reset_buffer = false;
    }
}

u32 AudioRenderer::GetRemainCommandCount(s32 session_id) const noexcept {
    return command_buffers[session_id].remaining_command_count;
}

void AudioRenderer::ClearRemainCommandCount(s32 session_id) noexcept {
    command_buffers[session_id].remaining_command_count = 0;
}

u64 AudioRenderer::GetRenderingStartTick(s32 session_id) const noexcept {
    return (1000 * command_buffers[session_id].render_time_taken_us) + signalled_tick;
}

void AudioRenderer::CreateSinkStreams() {
    u32 channels{sink.GetDeviceChannels()};
    for (u32 i = 0; i < MaxRendererSessions; i++) {
        std::string name{fmt::format("ADSP_RenderStream-{}", i)};
        streams[i] =
            sink.AcquireSinkStream(system, channels, name, ::AudioCore::Sink::StreamType::Render);
#ifdef __OPENORBIS__
        // SinkStream::WaitFreeSpace gives up after 7 ms when queued_buffers >= max_queue_size, and
        // then lets the command list run anyway. The PS4 sink keeps two buffers of lead ahead of the
        // device, so a ring of 4 leaves the queue sitting at the limit permanently: every ADSP command
        // list paid the full 7 ms. Measured on PS4: 1021 KReadableEvent waits per 10 s at 7.09 ms
        // average, i.e. ~66% of every frame, and waits-per-frame tracked audio buffers-per-frame
        // (3.96 vs 3.9 at 24 fps). A ring larger than any per-frame burst lets the ADSP acknowledge
        // immediately; playback pacing stays with the sink's own lead, so this adds no latency.
        streams[i]->SetRingSize(32);
#else
        streams[i]->SetRingSize(4);
#endif
    }
}

void AudioRenderer::Main(std::stop_token stop_token) {
    Common::SetCurrentThreadName("DSP_AudioRenderer_Main");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);

    // TODO: Create buffer map/unmap thread + mailbox
    // TODO: Create gMix devices, initialize them here

    if (mailbox.Receive(Direction::DSP) != Message::InitializeOK) {
        LOG_ERROR(Service_Audio, "ADSP Audio Renderer -- Failed to receive initialize message from host!");
        return;
    }

    mailbox.Send(Direction::Host, Message::InitializeOK);

    // 0.12 seconds (2,304,000 / 19,200,000)
    constexpr u64 max_process_time{2'304'000ULL};

    while (!stop_token.stop_requested()) {
        auto msg{mailbox.Receive(Direction::DSP)};
        switch (msg) {
        case Message::Shutdown:
            mailbox.Send(Direction::Host, Message::Shutdown);
            return;

        case Message::Render: {
            if (system.IsShuttingDown()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                mailbox.Send(Direction::Host, Message::RenderResponse);
                continue;
            }
            std::array<bool, MaxRendererSessions> buffers_reset{};
            std::array<u64, MaxRendererSessions> render_times_taken{};
            const auto start_time{system.CoreTiming().GetGlobalTimeUs().count()};

            for (u32 index = 0; index < MaxRendererSessions; index++) {
                auto& command_buffer{command_buffers[index]};
                auto& command_list_processor{command_list_processors[index]};

                // Check this buffer is valid, as it may not be used.
                if (command_buffer.buffer != 0) {
                    // If there are no remaining commands (from the previous list),
                    // this is a new command list, initialize it.
                    if (command_buffer.remaining_command_count == 0) {
                        command_list_processor.Initialize(system, *command_buffer.process,
                            command_buffer.buffer,
                            command_buffer.size, streams[index]);
                    }

                    if (command_buffer.reset_buffer && !buffers_reset[index]) {
                        streams[index]->ClearQueue();
                        buffers_reset[index] = true;
                    }

                    u64 max_time{max_process_time};
                    if (index == 1 && command_buffer.applet_resource_user_id ==
                                          command_buffers[0].applet_resource_user_id) {
                        max_time = max_process_time - render_times_taken[0];
                        if (render_times_taken[0] > max_process_time) {
                            max_time = 0;
                        }
                    }

                    max_time = (std::min)(command_buffer.time_limit, max_time);
                    command_list_processor.SetProcessTimeMax(max_time);

#ifdef __OPENORBIS__
                    const auto ps4_wait_start = std::chrono::steady_clock::now();
#endif
                    if (index == 0) {
                        streams[index]->WaitFreeSpace(stop_token);
                    }
#ifdef __OPENORBIS__
                    const auto ps4_process_start = std::chrono::steady_clock::now();
#endif

                    // Process the command list
                    {
                        render_times_taken[index] =
                            command_list_processor.Process(index) - start_time;
                    }
#ifdef __OPENORBIS__
                    // Split the ADSP's time between waiting for the sink and actually running the
                    // guest's render command list. The game blocks on this thread's reply, so a
                    // 7 ms average here is either our flow control or the guest's own mixer, and
                    // the aggregate frame numbers cannot tell those apart.
                    if (index == 0) {
                        struct Ps4AdspStats {
                            u64 calls{};
                            u64 wait_us{};
                            u64 process_us{};
                            std::chrono::steady_clock::time_point last{
                                std::chrono::steady_clock::now()};
                        };
                        static Ps4AdspStats stats{};
                        const auto ps4_done = std::chrono::steady_clock::now();
                        stats.calls++;
                        stats.wait_us += static_cast<u64>(
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                ps4_process_start - ps4_wait_start)
                                .count());
                        stats.process_us += static_cast<u64>(
                            std::chrono::duration_cast<std::chrono::microseconds>(ps4_done -
                                                                                 ps4_process_start)
                                .count());
                        if (ps4_done - stats.last >= std::chrono::seconds{10}) {
                            const double per_call =
                                stats.calls != 0 ? 1.0 / static_cast<double>(stats.calls) : 0.0;
                            LOG_INFO(Service_Audio,
                                     "PS4 ADSP render: {} lists, {:.2f} ms/list waiting for sink "
                                     "space, {:.2f} ms/list processing, {:.0f} us wait, {:.0f} us "
                                     "process",
                                     stats.calls,
                                     static_cast<double>(stats.wait_us) / 1000.0 * per_call,
                                     static_cast<double>(stats.process_us) / 1000.0 * per_call,
                                     static_cast<double>(stats.wait_us) * per_call,
                                     static_cast<double>(stats.process_us) * per_call);
                            stats = Ps4AdspStats{};
                        }
                    }
#endif

                    const auto end_time{system.CoreTiming().GetGlobalTimeUs().count()};

                    command_buffer.remaining_command_count =
                        command_list_processor.GetRemainingCommandCount();
                    command_buffer.render_time_taken_us = end_time - start_time;
                }
            }
            mailbox.Send(Direction::Host, Message::RenderResponse);
        } break;
        default:
            LOG_WARNING(Service_Audio, "ADSP AudioRenderer received an invalid message, msg={:02X}!", msg);
            break;
        }
    }
}

} // namespace AudioCore::ADSP::AudioRenderer
