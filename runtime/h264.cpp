#include "runtime.h"
#include "ppc.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <climits>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <unordered_map>
#include <vector>

namespace {
constexpr int32_t kOk = 0;
constexpr int32_t kBadStream = 0x01000000;
constexpr int32_t kInvalidParameter = 0x01010000;
constexpr int32_t kOutOfMemory = 0x01020000;
// H264DECExecute decoded no picture. Without bit 0x80 the program keeps the image it passed.
constexpr int32_t kNoPicture = 0x01100000;
constexpr uint32_t kFrameCallback = 1;
constexpr uint32_t kOutputPerFrame = 0x20000002;
constexpr uint32_t kStartAnywhere = 0x20000030;
constexpr uint32_t kUserMemory = 0x70000001;

struct FrameInfo {
    double timestamp;
    uint32_t image;
};

using Frame = std::shared_ptr<AVFrame>;

struct Decoder {
    AVCodecContext *codec = nullptr;
    AVFrame *frame = nullptr;
    uint32_t memory = 0;
    // Accepted pictures that FFmpeg has not returned yet, and the ones to output.
    std::vector<Frame> decoding;
    std::deque<Frame> ready;
    unsigned submitted = 0;
    // Whether a picture that decoding can start at arrived since H264DECBegin or the last error.
    bool started = false;
    ~Decoder() {
        av_frame_free(&frame);
        avcodec_free_context(&codec);
    }
};
struct State {
    std::unordered_map<uint32_t, std::shared_ptr<Decoder>> decoders;
};
ProcessLocal<State> g_state;

std::shared_ptr<Decoder> decoder(uint32_t memory) {
    auto it = g_state->decoders.find(memory);
    return it == g_state->decoders.end() ? nullptr : it->second;
}

bool same_packet(const AVFrame &a, const AVFrame &b) {
    return a.opaque_ref->data == b.opaque_ref->data;
}

// FFmpeg asks for a buffer for each new picture, and for each one missing before it, but not for the
// second field of a picture.
int get_buffer(AVCodecContext *codec, AVFrame *frame, int flags) {
    int result = avcodec_default_get_buffer2(codec, frame, flags);
    if (result < 0) return result;
    Frame picture(av_frame_clone(frame), [](AVFrame *f) { av_frame_free(&f); });
    if (!picture) return AVERROR(ENOMEM);
    auto &decoding = static_cast<Decoder *>(codec->opaque)->decoding;
    if (!decoding.empty() && same_packet(*decoding.back(), *picture)) decoding.pop_back();
    decoding.push_back(std::move(picture));
    return result;
}

int32_t output_frame(PPCContext *c, Decoder &d, const AVFrame &frame) {
    if (!frame.opaque_ref || (frame.format != AV_PIX_FMT_YUV420P && frame.format != AV_PIX_FMT_YUVJ420P))
        return kBadStream;
    FrameInfo metadata;
    memcpy(&metadata, frame.opaque_ref->data, sizeof(metadata));
    uint32_t frame_buffer = metadata.image;
    const int width = frame.width, height = frame.height;
    const int stride = (width + 255) & ~255;
    if (width <= 0 || height <= 0 || width > 2800 || height > 1408 ||
        uint64_t(frame_buffer) + uint64_t(stride) * (height + (height + 1) / 2) > (1ull << 32))
        return kInvalidParameter;
    {
        uint8_t *dst = host<uint8_t>(frame_buffer);
        for (int y = 0; y < height; ++y)
            memcpy(dst + (size_t)y * stride, frame.data[0] + y * frame.linesize[0], width);
        uint8_t *uv = dst + (size_t)stride * height;
        for (int y = 0; y < (height + 1) / 2; ++y)
            for (int x = 0; x < (width + 1) / 2; ++x) {
                uv[(size_t)y * stride + x * 2] = frame.data[1][y * frame.linesize[1] + x];
                uv[(size_t)y * stride + x * 2 + 1] = frame.data[2][y * frame.linesize[2] + x];
            }
    }
    if (uint32_t callback = ld32(d.memory + 0x10)) {
        uint32_t result_addr = system_arena().alloc(0x88, 8);
        if (!result_addr) return kOutOfMemory;
        uint32_t results_addr = result_addr + 0x78;
        uint32_t output_addr = result_addr + 0x7c;
        memset(host<uint8_t>(result_addr), 0, 0x78);
        st32(result_addr, 100);
        stf64(result_addr + 8, metadata.timestamp);
        st32(result_addr + 0x10, width);
        st32(result_addr + 0x14, height);
        st32(result_addr + 0x18, stride);
        st32(result_addr + 0x1c, frame.crop_top || frame.crop_bottom || frame.crop_left || frame.crop_right);
        st32(result_addr + 0x20, frame.crop_top);
        st32(result_addr + 0x24, frame.crop_bottom);
        st32(result_addr + 0x28, frame.crop_left);
        st32(result_addr + 0x2c, frame.crop_right);
        st32(result_addr + 0x44, frame_buffer);
        st32(results_addr, result_addr);
        st32(output_addr, 1);
        st32(output_addr + 4, results_addr);
        st32(output_addr + 8, ld32(d.memory + 0x18));

        // The guest callback may wait for another thread that needs the runtime lock.
        sched_leave();
        guest_call(c, callback, output_addr);
        sched_enter();
        system_arena().free(result_addr);
    }
    return kOk;
}

int32_t receive_frames(PPCContext *c, Decoder &d, bool drain) {
    for (;;) {
        int result = avcodec_receive_frame(d.codec, d.frame);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
        if (result < 0) return kBadStream;
        auto picture = std::find_if(d.decoding.begin(), d.decoding.end(),
                                    [&](const Frame &f) { return same_packet(*f, *d.frame); });
        if (picture != d.decoding.end()) {
            av_frame_unref(picture->get());
            av_frame_move_ref(picture->get(), d.frame);
            d.ready.push_back(std::move(*picture));
            d.decoding.erase(picture);
        }
        av_frame_unref(d.frame);
    }
    if (drain) {
        // FFmpeg does not return a field without its other field, but the program needs its image back.
        std::move(d.decoding.begin(), d.decoding.end(), std::back_inserter(d.ready));
        d.decoding.clear();
    }
    // Buffered playback holds five submissions before returning the first picture.
    while (!d.ready.empty() && (drain || ld8(d.memory + 0x14) || d.submitted > 5)) {
        auto frame = std::move(d.ready.front());
        d.ready.pop_front();
        if (d.submitted) --d.submitted;
        int32_t result = output_frame(c, d, *frame);
        if (result != kOk) return result;
        if (decoder(d.memory).get() != &d) break;
    }
    return kOk;
}

int32_t drain_decoder(PPCContext *c, Decoder &d) {
    int result = avcodec_send_packet(d.codec, nullptr);
    if (result < 0 && result != AVERROR_EOF) return kBadStream;
    int32_t status = receive_frames(c, d, true);
    avcodec_flush_buffers(d.codec);
    d.decoding.clear();
    d.submitted = 0;
    return status;
}

struct Nal {
    uint32_t start, header;
    uint8_t type;
};

bool next_nal(const uint8_t *data, uint32_t size, uint32_t &cursor, Nal &nal) {
    while (cursor + 3 < size) {
        uint32_t i = cursor++;
        if (data[i] || data[i + 1] || data[i + 2] != 1) continue;
        nal = {i && !data[i - 1] ? i - 1 : i, i + 3, uint8_t(data[i + 3] & 31)};
        cursor = i + 4;
        return true;
    }
    return false;
}

struct BitReader {
    std::vector<uint8_t> rbsp;
    size_t bit = 0;
    explicit BitReader(const uint8_t *data, size_t size) {
        unsigned zeros = 0;
        for (size_t i = 0; i < size; ++i) {
            uint8_t byte = data[i];
            if (zeros >= 2 && byte == 3) {
                zeros = 0;
                continue;
            }
            rbsp.push_back(byte);
            zeros = byte == 0 ? zeros + 1 : 0;
        }
    }
    uint32_t read(unsigned count) {
        if (count > 32 || bit + count > rbsp.size() * 8) throw 0;
        uint32_t value = 0;
        while (count--) {
            value = (value << 1) | ((rbsp[bit / 8] >> (7 - bit % 8)) & 1);
            ++bit;
        }
        return value;
    }
    uint32_t ue() {
        unsigned zeros = 0;
        while (read(1) == 0)
            if (++zeros > 31) throw 0;
        return zeros ? ((1u << zeros) - 1 + read(zeros)) : 0;
    }
    int32_t se() {
        uint32_t value = ue();
        return value & 1 ? (int32_t)((value + 1) / 2) : -(int32_t)(value / 2);
    }
    void scaling_list(unsigned size) {
        int last = 8, next = 8;
        for (unsigned i = 0; i < size; ++i) {
            if (next) next = (last + uint32_t(se())) & 255;
            if (next) last = next;
        }
    }
};

// Whether an SEI unit has a recovery point (payload type 6) at the picture that follows it. Like
// h264.rpl (0x0200B410), this ignores one that needs more frames and does not check the payload size.
bool recovery_point(const uint8_t *data, size_t size) {
    try {
        BitReader bits(data, size);
        for (;;) {
            uint32_t type = 0, length = 0, byte;
            do type += byte = bits.read(8);
            while (byte == 255);
            do length += byte = bits.read(8);
            while (byte == 255);
            size_t end = bits.bit + size_t(length) * 8;
            if (type == 6 && bits.ue() == 0) return true;
            bits.bit = end;
        }
    } catch (...) {
        return false;
    }
}

// Whether the unit has a picture to decode. h264.rpl skips the slices after H264DECBegin until an
// IDR picture or a recovery point (0x0200453C), but reads the parameter sets, so this cuts size to those.
bool find_picture(Decoder &d, const uint8_t *data, uint32_t &size) {
    uint32_t cursor = 0;
    Nal nal;
    while (next_nal(data, size, cursor, nal)) {
        if (nal.type == 6) {
            uint32_t following = cursor;
            Nal next;
            uint32_t end = next_nal(data, size, following, next) ? next.start : size;
            // Another core can change the data, and with it where the next unit starts.
            if (end > cursor) d.started |= recovery_point(data + cursor, end - cursor);
        }
        d.started |= nal.type == 5;
        if (nal.type != 1 && nal.type != 5) continue;
        if (d.started || ld32(d.memory + 0x1c) == 1) return true;
        size = nal.start;
        return false;
    }
    return false;
}

bool sps_dimensions(const uint8_t *data, size_t size, int &width, int &height) {
    uint32_t cursor = 0;
    Nal nal;
    while (next_nal(data, size, cursor, nal)) {
        if (nal.type != 7) continue;
        uint32_t start = cursor;
        uint32_t end = next_nal(data, size, cursor, nal) ? nal.start : size;
        if (end <= start) return false;
        try {
            BitReader bits(data + start, std::min(end - start, 4096u));
            uint32_t profile = bits.read(8);
            bits.read(8);
            bits.read(8);
            if (bits.ue() >= 32) return false;
            if (profile == 100) {
                uint32_t chroma = bits.ue();
                if (chroma > 1) return false;
                bits.ue();
                bits.ue();
                bits.read(1);
                if (bits.read(1))
                    for (unsigned n = 0; n < 8; ++n)
                        if (bits.read(1)) bits.scaling_list(n < 6 ? 16 : 64);
            } else if (profile != 66 && profile != 77)
                return false;
            if (bits.ue() > 12) return false;
            uint32_t poc = bits.ue();
            if (poc > 2) return false;
            if (poc == 0)
                bits.ue();
            else if (poc == 1) {
                bits.read(1);
                bits.se();
                bits.se();
                uint32_t count = bits.ue();
                if (count > 255) return false;
                for (uint32_t n = 0; n < count; ++n) bits.se();
            }
            if (bits.ue() > 16) return false;
            bits.read(1);
            uint32_t mb_width = bits.ue(), map_height = bits.ue();
            bool frame_only = bits.read(1) != 0;
            if (mb_width >= 175 || map_height >= (frame_only ? 88u : 44u)) return false;
            width = 16 * (mb_width + 1);
            height = 16 * (map_height + 1) * (frame_only ? 1 : 2);
            return width > 0 && height > 0;
        } catch (...) {
            return false;
        }
    }
    return false;
}
} // namespace

HLE(H264DECMemoryRequirement) {
    if (!ARG(4) || (ARG(0) != 66 && ARG(0) != 77 && ARG(0) != 100) || ARG(1) >= 52 || ARG(2) < 32 || ARG(3) < 32 ||
        ARG(2) > 2800 || ARG(3) > 1408)
        RETURN(kInvalidParameter);
    uint32_t level = ARG(1), kbytes;
    if (level < 0xb)
        kbytes = 0x18c;
    else if (level == 0xb)
        kbytes = 0x384;
    else if (level <= 0x14)
        kbytes = 0x948;
    else if (level == 0x15)
        kbytes = 0x1290;
    else if (level <= 0x1e)
        kbytes = 0x1fa4;
    else if (level == 0x1f)
        kbytes = 0x4650;
    else if (level == 0x20) {
        st32(ARG(4), 0x1400000 + 0x447);
        RETURN(kOk);
    } else if (level <= 0x29)
        kbytes = 0x8000;
    else if (level == 0x2a) {
        st32(ARG(4), 0x2200000 + 0x447);
        RETURN(kOk);
    } else if (level <= 0x32)
        kbytes = 0x1af40;
    else
        kbytes = 0x2d000;
    st32(ARG(4), kbytes * 1024 + 0x447);
    RETURN(kOk);
}
HLE(H264DECInitParam) {
    if (!ARG(1) || ARG(0) < 0x28) RETURN(kInvalidParameter);
    memset(host<uint8_t>(ARG(1)), 0, 0x28);
    RETURN(kOk);
}
HLE(H264DECSetParam) {
    if (!ARG(0) || !ARG(2)) RETURN(kInvalidParameter);
    switch (ARG(1)) {
    case kFrameCallback:
        st32(ARG(0) + 0x10, ARG(2));
        break;
    case kOutputPerFrame:
        host<uint8_t>(ARG(0) + 0x14)[0] = host<uint8_t>(ARG(2))[0];
        break;
    case kUserMemory:
        st32(ARG(0) + 0x18, ARG(2));
        break;
    case kStartAnywhere:
        st32(ARG(0) + 0x1c, ld32(ARG(2)));
        break;
    default:
        RETURN(kInvalidParameter);
    }
    RETURN(kOk);
}
HLE(H264DECSetParam_FPTR_OUTPUT) {
    if (!ARG(0)) RETURN(kInvalidParameter);
    st32(ARG(0) + 0x10, ARG(1));
    RETURN(kOk);
}
HLE(H264DECSetParam_OUTPUT_PER_FRAME) {
    if (!ARG(0)) RETURN(kInvalidParameter);
    st8(ARG(0) + 0x14, ARG(1) != 0);
    RETURN(kOk);
}
HLE(H264DECSetParam_USER_MEMORY) {
    if (!ARG(0) || !ARG(1)) RETURN(kInvalidParameter);
    st32(ARG(0) + 0x18, ld32(ARG(1)));
    RETURN(kOk);
}
HLE(H264DECCheckMemSegmentation) {
    if (!ARG(0) || !ARG(1)) RETURN(kInvalidParameter);
    RETURN(uint64_t(ARG(0)) + ARG(1) > (1ull << 32) ? -1 : kOk);
}
HLE(H264DECOpen) {
    uint32_t memory = ARG(0);
    if (!memory) RETURN(kInvalidParameter);
    auto d = std::make_shared<Decoder>();
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    d->codec = codec ? avcodec_alloc_context3(codec) : nullptr;
    d->frame = av_frame_alloc();
    if (!d->codec || !d->frame) RETURN(kOutOfMemory);
    d->memory = memory;
    d->codec->max_pixels = 2800 * 1408;
    d->codec->apply_cropping = 0;
    // Each picture that H264DECExecute accepts returns its image, even when its references are missing.
    d->codec->flags |= AV_CODEC_FLAG_COPY_OPAQUE | AV_CODEC_FLAG_OUTPUT_CORRUPT;
    d->codec->opaque = d.get();
    d->codec->get_buffer2 = get_buffer;
    if (avcodec_open2(d->codec, codec, nullptr) < 0) RETURN(kOutOfMemory);
    g_state->decoders[memory] = std::move(d);
    RETURN(kOk);
}
HLE(H264DECBegin) {
    auto d = decoder(ARG(0));
    if (!d) RETURN(kInvalidParameter);
    avcodec_flush_buffers(d->codec);
    d->decoding.clear();
    d->ready.clear();
    d->submitted = 0;
    d->started = false;
    RETURN(kOk);
}
HLE(H264DECSetBitstream) {
    if (!ARG(0) || !ARG(1) || !ARG(2) || ARG(2) > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        uint64_t(ARG(1)) + ARG(2) > (1ull << 32))
        RETURN(kInvalidParameter);
    st32(ARG(0), ARG(1));
    st32(ARG(0) + 4, ARG(2));
    stf64(ARG(0) + 8, c->f[1]);
    RETURN(kOk);
}
HLE(H264DECExecute) {
    auto d = decoder(ARG(0));
    if (!d || !ARG(1)) RETURN(kInvalidParameter);
    uint32_t stream = ld32(ARG(0)), length = ld32(ARG(0) + 4);
    if (!stream || !length || length > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        uint64_t(stream) + length > (1ull << 32))
        RETURN(kInvalidParameter);
    bool picture = find_picture(*d, host<uint8_t>(stream), length);
    if (!length) RETURN(kNoPicture);
    AVPacket *packet = av_packet_alloc();
    if (!packet || av_new_packet(packet, length) < 0 ||
        !(packet->opaque_ref = av_buffer_alloc(sizeof(FrameInfo)))) {
        av_packet_free(&packet);
        RETURN(kOutOfMemory);
    }
    memcpy(packet->data, host<uint8_t>(stream), length);
    // Guest timestamps can repeat or arrive out of order. Keep the destination with the picture.
    FrameInfo info{ldf64(ARG(0) + 8), ARG(1)};
    memcpy(packet->opaque_ref->data, &info, sizeof(info));
    const size_t pictures = d->decoding.size();
    int ret = avcodec_send_packet(d->codec, packet);
    av_packet_free(&packet);
    // FFmpeg reports parameter sets without a picture as an error, but keeps them.
    if (!picture) RETURN(kNoPicture);
    if (ret < 0) {
        // h264.rpl waits for the next such picture after an error too (0x020031CC).
        d->started = false;
        d->decoding.resize(pictures);
        RETURN(kBadStream);
    }
    // As in h264.rpl, the picture uses the image passed with its first field. That the program keeps
    // the one passed with the second is an assumption: what the console returns for it is not known.
    const bool new_image = d->decoding.size() > pictures;
    d->submitted += new_image;
    int32_t result = receive_frames(c, *d, false);
    if (result != kOk) RETURN(result);
    RETURN(new_image ? 0xe4 : kNoPicture);
}
HLE(H264DECFlush) {
    auto d = decoder(ARG(0));
    RETURN(d ? drain_decoder(c, *d) : kInvalidParameter);
}
HLE(H264DECEnd) {
    auto d = decoder(ARG(0));
    RETURN(d ? drain_decoder(c, *d) : kInvalidParameter);
}
HLE(H264DECClose) {
    g_state->decoders.erase(ARG(0));
    RETURN(kOk);
}

HLE(H264DECCheckDecunitLength) {
    uint32_t size = ARG(2), offset = ARG(3);
    if (!ARG(0) || !ARG(1) || !ARG(4) || size > INT_MAX || offset > size || size < 4) RETURN(kInvalidParameter);
    const uint8_t *data = host<uint8_t>(ARG(1));
    uint32_t cursor = offset;
    Nal nal;
    bool picture = false;
    while (next_nal(data, size, cursor, nal)) {
        bool slice = nal.type == 1 || nal.type == 5;
        if (slice && cursor == size) RETURN(kBadStream);
        // A first_mb_in_slice of zero starts with a one bit in Exp-Golomb coding.
        if (picture && ((slice && (data[cursor] & 0x80)) || (nal.type >= 6 && nal.type <= 9))) {
            st32(ARG(4), nal.start - offset);
            RETURN(kOk);
        }
        picture |= slice;
    }
    if (!picture) RETURN(kBadStream);
    st32(ARG(4), size - offset);
    RETURN(kOk);
}

HLE(H264DECCheckSkipableFrame) {
    if (!ARG(0) || !ARG(2) || ARG(1) < 4 || ARG(1) > INT_MAX) RETURN(kInvalidParameter);
    const uint8_t *data = host<uint8_t>(ARG(0));
    uint32_t cursor = 0;
    Nal nal;
    while (next_nal(data, ARG(1), cursor, nal)) {
        if (data[nal.header] & 0x60) {
            st32(ARG(2), 0);
            RETURN(kOk);
        }
    }
    st32(ARG(2), 1);
    RETURN(kOk);
}

HLE(H264DECFindDecstartpoint) {
    if (!ARG(0) || !ARG(2) || ARG(1) < 4 || ARG(1) > INT_MAX) RETURN(kInvalidParameter);
    uint32_t cursor = 0;
    Nal nal;
    while (next_nal(host<uint8_t>(ARG(0)), ARG(1), cursor, nal)) {
        if (nal.type == 7) {
            st32(ARG(2), nal.start);
            RETURN(kOk);
        }
    }
    RETURN(kBadStream);
}

HLE(H264DECFindIdrpoint) {
    if (!ARG(0) || !ARG(2) || ARG(1) < 4 || ARG(1) > INT_MAX) RETURN(kInvalidParameter);
    uint32_t cursor = 0, params = ARG(1);
    Nal nal;
    while (next_nal(host<uint8_t>(ARG(0)), ARG(1), cursor, nal)) {
        if (nal.type == 1) params = ARG(1);
        if (nal.type == 7 || nal.type == 8) params = std::min(params, nal.start);
        if (nal.type == 5) {
            st32(ARG(2), std::min(params, nal.start));
            RETURN(kOk);
        }
    }
    RETURN(kBadStream);
}
HLE(H264DECGetImageSize) {
    if (!ARG(0) || !ARG(3) || !ARG(4) || (int32_t)ARG(1) < 0 || (int32_t)ARG(2) < 0 || ARG(2) > ARG(1))
        RETURN(kInvalidParameter);
    uint32_t length = ARG(1) - ARG(2);
    int width = 0, height = 0;
    if (!sps_dimensions(host<uint8_t>(ARG(0) + ARG(2)), length, width, height)) RETURN(kBadStream);
    st32(ARG(3), width);
    st32(ARG(4), height);
    RETURN(kOk);
}
