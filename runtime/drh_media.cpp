// Adapted from Barista's MediaStreamer (https://github.com/BetaZay/Barista), GPLv2. See drh/README.md.
#include "drh_media.h"
#ifdef __linux__
#include "drc_report.h"
#include "drh/encoder/format_slot_scheduler.h"
#include "drh/encoder/serial_video_sender.h"
#include "drh/encoder/video_packet_schedule.h"
#include "drh/encoder/x264/encoder.h"
#include "drh/motion_calibration.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace drh {
namespace {
namespace bd = barista::drh;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr size_t kWidth = bd::DrcVideoWidth, kHeight = bd::DrcVideoHeight, kRawFrameSize = bd::DrcVideoFrameBytes;
// The real console and Vanilla control captures split raw DRH chunks at 1694 bytes. Together with the
// 16-byte VSTRM header, this remains below the runtime session's 1800-byte IP MTU.
constexpr size_t kMaxVideoPayload = 1694;
// Real-console PCM: 416 stereo frames at 48 kHz (1664 bytes per packet).
constexpr size_t kAudioSamplesPerPacket = 416 * 2;
// As Barista's AppHook queue: at most 100 ms, and about 26 ms gathered before playing after an underrun,
// so that the guest's mixing jitter does not reach the speakers as gaps.
constexpr size_t kMaxQueuedSamples = 48000 * 2 / 10, kPrefillSamples = 3 * kAudioSamplesPerPacket;
constexpr auto kAudioPacketPeriod = std::chrono::nanoseconds(416 * 1000000000ULL / 48000);
constexpr auto kVideoFramePeriod = 16683us;
// The GamePad repeats its resync request until it has decoded the IDR, so requests arrive for a few
// frames after one. Hold off forcing another IDR during that window so keyframes do not chain.
constexpr uint64_t kResyncHoldoffFrames = 6;
constexpr size_t kInputWithMotion = 152;

std::vector<uint8_t> BuildAudioPacket(std::span<const uint8_t> pcm, uint16_t sequence, uint32_t timestamp,
                                      bool vibrate) {
    std::vector<uint8_t> packet(8 + pcm.size());
    packet[0] = uint8_t(0x20 | (vibrate ? 0x08 : 0) | ((sequence >> 8) & 3)); // PCM 48 kHz, stereo, audio data
    packet[1] = uint8_t(sequence);
    packet[2] = uint8_t(pcm.size() >> 8);
    packet[3] = uint8_t(pcm.size());
    for (unsigned i = 0; i < 4; ++i) packet[4 + i] = uint8_t(timestamp >> (8 * i));
    std::copy(pcm.begin(), pcm.end(), packet.begin() + 8);
    return packet;
}

std::vector<uint8_t> BuildVideoFormatPacket(uint32_t timestamp) {
    std::vector<uint8_t> packet(32);
    packet[0] = 0x04; // video-format packet
    // Match all 2,032 authenticated reference format packets: their outer length field is zero despite
    // the 24-byte body. The remaining outer bytes are constant in that capture; their meaning is not
    // established.
    packet[4] = 0x11;
    packet[5] = 0x11;
    packet[6] = 0x81;
    packet[7] = 0x08;
    for (unsigned i = 0; i < 4; ++i) packet[8 + i] = uint8_t(timestamp >> (8 * i));
    // Reference clock fields: 16000, 16000, 21000, 21000 (little endian).
    for (size_t offset : {size_t{12}, size_t{16}}) {
        packet[offset] = 0x80;
        packet[offset + 1] = 0x3e;
    }
    for (size_t offset : {size_t{20}, size_t{24}}) {
        packet[offset] = 0x08;
        packet[offset + 1] = 0x52;
    }
    return packet;
}

// Options in the order observed in authenticated console traffic.
std::vector<uint8_t> BuildVideoPacket(std::span<const uint8_t> payload, uint16_t sequence, uint32_t timestamp,
                                      bool init, bool frame_begin, bool chunk_end, bool frame_end, bool idr) {
    std::vector<uint8_t> packet(16 + payload.size());
    packet[0] = uint8_t(0xf0 | ((sequence >> 8) & 3));
    packet[1] = uint8_t(sequence);
    packet[2] = uint8_t(0x08 | (init ? 0x80 : 0) | (frame_begin ? 0x40 : 0) | (chunk_end ? 0x20 : 0) |
                        (frame_end ? 0x10 : 0) | ((payload.size() >> 8) & 7));
    packet[3] = uint8_t(payload.size());
    for (unsigned i = 0; i < 4; ++i) packet[4 + i] = uint8_t(timestamp >> (8 * (3 - i)));
    size_t option = 8;
    if (idr) packet[option++] = 0x80;
    packet[option++] = 0x82;
    packet[option++] = 0; // 59.94 Hz
    packet[option++] = 0x83; // force decoding
    packet[option++] = 0x85;
    packet[option] = 6; // macroblock rows per chunk
    std::copy(payload.begin(), payload.end(), packet.begin() + 16);
    return packet;
}

void StampVideoFrame(uint32_t timestamp, std::vector<uint8_t> &format, std::vector<std::vector<uint8_t>> &packets) {
    for (unsigned byte = 0; byte < 4; ++byte) {
        format[8 + byte] = uint8_t(timestamp >> (8 * byte));
        for (auto &packet : packets) packet[4 + byte] = uint8_t(timestamp >> (8 * (3 - byte)));
    }
}

// The init bit is set on the first session frame and on every IDR.
constexpr bool VideoInitFlag(bool initialized, bool idr) { return !initialized || idr; }
// Video and audio leave on the pad's clock; a few milliseconds of scheduling delay show on the pad.
// SDL asks RealtimeKit when the process may not raise the priority itself.
void raise_priority(const char *name) {
    if (!SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL))
        log_line("GamePad: %s thread keeps normal priority (%s)", name, SDL_GetError());
}
} // namespace

Media::Media(Sockets sockets, Peer peer)
    : transport(sockets, std::move(peer), [this](std::span<const uint8_t> report) { take_input(report); }),
      worker([this](std::stop_token stop) { run(stop); }) {}

bool Media::connected() const {
    const auto link = transport.status();
    return link.associated || link.ready;
}

void Media::take_input(std::span<const uint8_t> report) {
    // The calibrated IMU values follow the report as floats: acceleration in g, then degrees per second.
    const auto motion = bd::CalibrateMotion(report, transport.motion_calibration());
    std::array<uint8_t, kInputWithMotion> bytes;
    std::copy(report.begin(), report.end(), bytes.begin());
    for (size_t axis = 0; axis < 3; ++axis) {
        std::memcpy(&bytes[128 + axis * 4], &motion.accelerationG[axis], 4);
        std::memcpy(&bytes[140 + axis * 4], &motion.angularVelocityDegreesPerSecond[axis], 4);
    }
    const auto now = Clock::now();
    const uint16_t next = report[0] << 8 | report[1];
    std::lock_guard guard(mutex);
    if (now - received > 500ms) {
        latest = {};
        received = {};
    } else if (sequence == next) {
        return;
    }
    display::barista::drc::decode(latest, bytes, std::chrono::duration<float>(now - received).count());
    streaming = !(report[83] & 1);
    sequence = next;
    received = now;
}

int Media::status() {
    const auto link = transport.status();
    std::lock_guard guard(mutex);
    if (!link.associated && !link.ready) return 1;
    if (!link.ready || received == Clock::time_point{} || Clock::now() - received > 500ms) return 2;
    return streaming ? 4 : 3;
}

void Media::video(std::vector<uint8_t> rgba) {
    std::lock_guard guard(mutex);
    pending = std::move(rgba);
}

std::optional<display::pad::Sample> Media::input(float deadzone) {
    std::lock_guard guard(mutex);
    if (!transport.status().ready || received == Clock::time_point{} || Clock::now() - received > 500ms) return {};
    auto result = latest;
    auto &s = result.pad;
    display::pad::stick(std::lround(s.left_x * 32767), std::lround(-s.left_y * 32767), s.left_x, s.left_y, deadzone);
    display::pad::stick(std::lround(s.right_x * 32767), std::lround(-s.right_y * 32767), s.right_x, s.right_y, deadzone);
    s.buttons |= display::pad::directions(s);
    return result;
}

// Streams while the link is up and restarts the encoder for every new session.
void Media::run(std::stop_token stop) {
    while (!stop.stop_requested()) {
        if (!transport.session_ready()) {
            std::this_thread::sleep_for(20ms);
            continue;
        }
        stream(stop);
        for (int i = 0; i < 100 && !stop.stop_requested() && transport.session_ready(); ++i)
            std::this_thread::sleep_for(20ms);
    }
}

void Media::stream(std::stop_token stop) {
    log_line("GamePad: streaming media");
    std::atomic_bool halt{false};
    display::barista::audio.enable(true);
    std::thread video_thread([&] { video_loop(halt); }), audio_thread([&] { audio_loop(halt); });
    while (!stop.stop_requested() && !halt && transport.session_ready()) std::this_thread::sleep_for(20ms);
    halt = true;
    video_thread.join();
    audio_thread.join();
    display::barista::audio.enable(false);
    log_line("GamePad: media stopped");
}

void Media::video_loop(std::atomic_bool &halt) {
    if (!SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH))
        log_line("GamePad: video encode thread keeps normal priority (%s)", SDL_GetError());
    const auto options = bd::x264::OptionsFromEnvironment();
    auto encoder = bd::x264::CreateEncoder(options);
    if (!encoder || !encoder->IsValid()) {
        log_line("GamePad: could not initialize the video encoder");
        halt = true;
        return;
    }
    if (options.quality)
        log_line("GamePad: quality video encoder, %s motion, %d kbit/s",
                 options.motion == bd::x264::Motion::Zero      ? "zero"
                 : options.motion == bd::x264::Motion::Integer ? "integer"
                                                               : "quarter-pel",
                 options.kbps);
    else
        log_line("GamePad: native video encoder, QP %d", options.gamepadQp);
    std::vector<uint8_t> frame(kRawFrameSize), rgba, converted;
    std::fill(frame.begin(), frame.begin() + kWidth * kHeight, 16);
    std::fill(frame.begin() + kWidth * kHeight, frame.end(), 128);
    uint16_t sequence = 0;
    uint64_t frame_number = 0, last_idr_frame = 0, late_starts = 0, backpressure_drops = 0, failures = 0;
    bool initialized = false, force_idr = true;
    bool awaiting_keyframe = false; // Sender thread only.
    std::atomic_bool request_keyframe{false};
    // Covers IDR encoding and delivery, the empty format slot, and the first resumed P. This is a host
    // lifecycle, not a claim about the pad's internal state.
    std::mutex recovery_mutex;
    bool recovering = true;
    uint64_t recovery_generation = 0;
    uint64_t interval_frames = 0, interval_us = 0, interval_max_us = 0, interval_over = 0;
    uint64_t interval_idrs = 0, interval_idr_bytes = 0, interval_resyncs = 0, interval_coalesced = 0;
    auto next_status = Clock::now() + 5s;

    bd::SerialVideoSender sender;
    bd::FormatSlotScheduler formats(halt, [&](std::optional<uint32_t> legacy) -> std::optional<uint32_t> {
        static thread_local bool raised = false;
        if (!std::exchange(raised, true)) raise_priority("video format");
        const uint32_t stamp = legacy ? *legacy : bd::FormatVideoTimestamp(transport.timestamp_us());
        std::string error;
        bool would_block = false;
        if (!transport.send(Channel::Audio, BuildVideoFormatPacket(stamp), error, &would_block)) {
            if (would_block) return std::nullopt;
            throw std::runtime_error("format send failed: " + error);
        }
        return stamp;
    }, [&](const std::string &reason) {
        halt = true;
        log_line("GamePad: format scheduler failed, stopping media (%s)", reason.c_str());
    });

    while (!halt) {
        {
            std::lock_guard guard(mutex);
            rgba.swap(pending);
        }
        if (!rgba.empty()) {
            if (display::barista::drc::convert(rgba, converted)) frame.swap(converted);
            else log_line("GamePad: video conversion failed (%s)", SDL_GetError());
            rgba.clear();
        }
        uint64_t frame_recovery_generation;
        {
            std::lock_guard lock(recovery_mutex);
            const bool resync_requested = transport.take_video_resync();
            const bool coalesced =
                resync_requested && (recovering || frame_number - last_idr_frame <= kResyncHoldoffFrames);
            interval_resyncs += resync_requested;
            interval_coalesced += coalesced;
            // Like the Wii U console, only emit IDRs at session start, after backpressure drops, or
            // when the GamePad requests one; periodic IDRs triggered unnecessary resync replies.
            force_idr = request_keyframe.exchange(false) || (resync_requested && !coalesced) || force_idr;
            if (force_idr) {
                recovering = true;
                ++recovery_generation;
            }
            frame_recovery_generation = recovery_generation;
        }
        // libdrc timestamps the input before encoding, then transmits the completed frame on the
        // following frame boundary.
        uint32_t timestamp = transport.timestamp_us();
        std::string error;
        const auto encode_started = Clock::now();
        auto encoded = encoder->Encode(frame, force_idr, error);
        const uint64_t encode_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - encode_started).count();
        ++interval_frames;
        interval_us += encode_us;
        interval_max_us = std::max(interval_max_us, encode_us);
        interval_over += encode_us > uint64_t(kVideoFramePeriod.count());
        if (!encoded) {
            if (++failures <= 3 || failures % 100 == 0) log_line("GamePad: video encoder rejected frame (%s)", error.c_str());
            force_idr = true;
            std::this_thread::sleep_for(kVideoFramePeriod);
            continue;
        }
        const bool idr = encoded->idr;
        auto chunks = std::move(encoded->chunks);
        if (idr) {
            last_idr_frame = frame_number;
            ++interval_idrs;
            for (const auto &chunk : chunks) interval_idr_bytes += chunk.bytes.size();
            if (!force_idr) {
                std::lock_guard lock(recovery_mutex);
                recovering = true;
                frame_recovery_generation = ++recovery_generation;
            }
        }
        auto format = BuildVideoFormatPacket(timestamp);
        std::vector<std::vector<uint8_t>> frame_packets;
        std::vector<std::chrono::microseconds> packet_offsets;
        for (size_t chunk_index = 0; chunk_index < chunks.size(); ++chunk_index) {
            auto remaining = std::span<const uint8_t>(chunks[chunk_index].bytes);
            const size_t packet_count = (remaining.size() + kMaxVideoPayload - 1) / kMaxVideoPayload;
            size_t chunk_packet = 0;
            bool first_packet = true;
            while (!remaining.empty()) {
                const size_t count = std::min(kMaxVideoPayload, remaining.size());
                const bool last_packet = count == remaining.size();
                frame_packets.push_back(BuildVideoPacket(remaining.first(count), sequence++, timestamp,
                    VideoInitFlag(initialized, idr), chunk_index == 0 && first_packet, last_packet,
                    chunk_index + 1 == chunks.size() && last_packet, idr));
                sequence &= 0x3ff;
                packet_offsets.push_back(bd::VideoPacketOffset(chunk_index, chunk_packet++, packet_count));
                remaining = remaining.subspan(count);
                first_packet = false;
            }
        }

        bd::FormatSlotScheduler::Slot slot;
        if (!formats.Reserve(idr, std::nullopt, slot) || halt) break;
        // The format packet and the video carry one timestamp, the video starting kFormatVideoLead later.
        const auto frame_deadline = slot.published + bd::kFormatVideoLead;
        timestamp = slot.timestamp;
        StampVideoFrame(timestamp, format, frame_packets);
        if (!sender.Submit([&, frame_packets = std::move(frame_packets), packet_offsets = std::move(packet_offsets),
                            idr, frame_deadline, frame_recovery_generation] {
            // Only video runs here. All video stays serialized with immutable timestamps.
            static thread_local bool raised = false;
            if (!std::exchange(raised, true)) raise_priority("video send");
            std::this_thread::sleep_until(frame_deadline);
            if (halt) return;
            const auto send_started = Clock::now();
            const auto late_us = std::chrono::duration_cast<std::chrono::microseconds>(send_started - frame_deadline).count();
            if (late_us >= 1000 && (++late_starts <= 3 || late_starts % 120 == 0))
                log_line("GamePad: video start late by %lldus (late starts %llu)", static_cast<long long>(late_us),
                         static_cast<unsigned long long>(late_starts));
            if (!idr) {
                // The producer can already have encoded a dependent frame when the preceding send
                // fails. Only a complete IDR restores the chain.
                if (awaiting_keyframe) return;
                std::lock_guard lock(recovery_mutex);
                // Clear requests from the settling IDR and gap before the resumed P starts. Requests
                // during this P may describe a new failure. An older P cannot reopen a newer recovery.
                if (recovering && frame_recovery_generation == recovery_generation) {
                    transport.take_video_resync();
                    recovering = false;
                }
            }
            for (size_t index = 0; index < frame_packets.size(); ++index) {
                // The format packet already committed this frame's timeline. A late first packet
                // must not add its delay to every later chunk.
                std::this_thread::sleep_until(frame_deadline + packet_offsets[index]);
                if (halt) return;
                std::string send_error;
                bool would_block;
                while (!transport.send(Channel::Video, frame_packets[index], send_error, &would_block)) {
                    if (!would_block) {
                        log_line("GamePad: video send failed, stopping media (%s)", send_error.c_str());
                        halt = true;
                        return;
                    }
                    // All datagrams share one frame budget. Retry the exact packet without advancing
                    // its sequence number or sending the tail.
                    if (Clock::now() >= send_started + kVideoFramePeriod) {
                        awaiting_keyframe = true;
                        request_keyframe = true;
                        if (++backpressure_drops <= 3 || backpressure_drops % 120 == 0)
                            log_line("GamePad: video send backpressure, dropped a frame (drops %llu)",
                                     static_cast<unsigned long long>(backpressure_drops));
                        return;
                    }
                    std::this_thread::sleep_for(250us);
                    if (halt) return;
                }
            }
            if (idr) awaiting_keyframe = false;
        })) {
            log_line("GamePad: video sender failed, stopping media");
            halt = true;
            break;
        }
        initialized = true;
        force_idr = force_idr && !idr;
        ++frame_number;
        if (Clock::now() >= next_status) {
            log_line("GamePad: video %llu frames, encode avg %lluus max %lluus, %llu over budget, %llu IDR avg %llu "
                     "bytes, %llu resyncs (%llu during recovery)",
                     static_cast<unsigned long long>(interval_frames),
                     static_cast<unsigned long long>(interval_us / std::max<uint64_t>(1, interval_frames)),
                     static_cast<unsigned long long>(interval_max_us), static_cast<unsigned long long>(interval_over),
                     static_cast<unsigned long long>(interval_idrs),
                     static_cast<unsigned long long>(interval_idr_bytes / std::max<uint64_t>(1, interval_idrs)),
                     static_cast<unsigned long long>(interval_resyncs),
                     static_cast<unsigned long long>(interval_coalesced));
            interval_frames = interval_us = interval_max_us = interval_over = 0;
            interval_idrs = interval_idr_bytes = interval_resyncs = interval_coalesced = 0;
            next_status += 5s;
        }
    }
    if (!sender.Finish()) {
        log_line("GamePad: video sender failed while finishing");
        halt = true;
    }
    formats.Finish();
}

void Media::audio_loop(std::atomic_bool &halt) {
    raise_priority("audio");
    std::array<uint8_t, kAudioSamplesPerPacket * sizeof(int16_t)> pcm;
    std::vector<int16_t> samples, chunk;
    uint16_t sequence = 0;
    bool primed = false;
    auto next_packet = Clock::now();
    while (!halt) {
        // Missed slots are never replayed as a burst: schedule from now after a stall.
        next_packet = std::max(next_packet, Clock::now());
        std::this_thread::sleep_until(next_packet);
        if (halt) break;
        display::barista::audio.take(chunk);
        samples.insert(samples.end(), chunk.begin(), chunk.end());
        if (samples.size() > kMaxQueuedSamples) samples.erase(samples.begin(), samples.end() - kMaxQueuedSamples);
        if (samples.size() >= kPrefillSamples) primed = true;
        // An underrun plays what is left, padded with silence, and waits for the prefill again.
        const size_t count = primed ? std::min(samples.size(), kAudioSamplesPerPacket) : 0;
        if (count < kAudioSamplesPerPacket) primed = false;
        std::fill(pcm.begin(), pcm.end(), 0);
        for (size_t i = 0; i < count; ++i) {
            pcm[2 * i] = uint8_t(samples[i]);
            pcm[2 * i + 1] = uint8_t(uint16_t(samples[i]) >> 8);
        }
        samples.erase(samples.begin(), samples.begin() + count);
        std::string error;
        (void)transport.send(Channel::Audio, BuildAudioPacket(pcm, sequence++, transport.timestamp_us(), rumble), error);
        sequence &= 0x3ff;
        next_packet += kAudioPacketPeriod;
    }
}

} // namespace drh
#endif
