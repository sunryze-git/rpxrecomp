// Encode synthetic sequences with the GamePad encoders, decode them with FFmpeg using the GamePad's
// implicit SPS, PPS and slice headers, and report quality, size and encode time.
// Usage: drh_encoder_test [frames per sequence] (fewer frames for a quick check).
#include "drh/encoder/x264/native_encoder.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/motion_vector.h>
}
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace bd = barista::drh;
namespace {
using Bytes = std::vector<uint8_t>;
constexpr int kW = bd::DrcVideoWidth, kH = bd::DrcVideoHeight, kVisible = 854;
constexpr int kIdrInterval = 60; // Periodic IDR for the synthetic test; drh_media only sends IDRs on demand.

[[noreturn]] void fail(const std::string &what) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::exit(1);
}

// --- Synthetic sources: 864x480 I420 with the last visible column repeated, as drc::convert. ---

uint32_t hash(int x, int y, uint32_t seed) {
    uint32_t h = uint32_t(x) * 0x8da6b343u ^ uint32_t(y) * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    return h ^ (h >> 15);
}

// Multi-octave value noise in [0, 1].
float noise(float x, float y, uint32_t seed) {
    float sum = 0, scale = 0, amplitude = 1, frequency = 1.f / 64;
    for (int octave = 0; octave < 6; ++octave, amplitude *= 0.55f, frequency *= 2) {
        const float fx = x * frequency, fy = y * frequency;
        const int ix = int(std::floor(fx)), iy = int(std::floor(fy));
        float tx = fx - ix, ty = fy - iy;
        tx = tx * tx * (3 - 2 * tx);
        ty = ty * ty * (3 - 2 * ty);
        auto v = [&](int dx, int dy) { return float(hash(ix + dx, iy + dy, seed + octave) & 0xffff) / 65535.f; };
        const float top = v(0, 0) + (v(1, 0) - v(0, 0)) * tx, bottom = v(0, 1) + (v(1, 1) - v(0, 1)) * tx;
        sum += amplitude * (top + (bottom - top) * ty);
        scale += amplitude;
    }
    return sum / scale;
}

uint8_t clip(float v) { return uint8_t(std::lround(std::fmin(255.f, std::fmax(0.f, v)))); }

struct Picture {
    Bytes yuv = Bytes(bd::DrcVideoFrameBytes);
    uint8_t *plane(int p) { return yuv.data() + (p == 0 ? 0 : p == 1 ? kW * kH : kW * kH * 5 / 4); }
    // f(plane, x, y) in plane coordinates for the visible area; padding repeats the edge.
    void fill(const std::function<uint8_t(int, int, int)> &f) {
        for (int p = 0; p < 3; ++p) {
            const int w = p ? kW / 2 : kW, h = p ? kH / 2 : kH, visible = p ? kVisible / 2 + 1 : kVisible;
            uint8_t *row = plane(p);
            for (int y = 0; y < h; ++y, row += w)
                for (int x = 0; x < w; ++x) row[x] = x < visible ? f(p, x, y) : row[visible - 1];
        }
    }
};

// A photo-like texture: soft noise with sharper ridges and colored regions.
struct Texture {
    static constexpr int kSize = 1400;
    std::vector<float> planes[3];
    Texture() {
        for (int p = 0; p < 3; ++p) planes[p].resize(kSize * kSize);
        for (int y = 0; y < kSize; ++y)
            for (int x = 0; x < kSize; ++x) {
                const float base = noise(float(x), float(y), 1);
                const float ridge = 1 - std::fabs(2 * noise(x * 1.7f, y * 1.7f, 9) - 1);
                planes[0][y * kSize + x] = 30 + 170 * base + 50 * ridge * ridge * ridge;
                planes[1][y * kSize + x] = 128 + 60 * (noise(x * 0.5f, y * 0.5f, 3) - 0.5f);
                planes[2][y * kSize + x] = 128 + 60 * (noise(x * 0.5f, y * 0.5f, 5) - 0.5f);
            }
    }
    // Bilinear sample in luma coordinates.
    float at(int p, float x, float y) const {
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        const float fx = x - ix, fy = y - iy;
        auto v = [&](int dx, int dy) {
            return planes[p][std::clamp(iy + dy, 0, kSize - 1) * kSize + std::clamp(ix + dx, 0, kSize - 1)];
        };
        return (v(0, 0) * (1 - fx) + v(1, 0) * fx) * (1 - fy) + (v(0, 1) * (1 - fx) + v(1, 1) * fx) * fy;
    }
};

using Source = std::function<void(int frame, Picture &)>;

Source gradient() {
    return [](int t, Picture &pic) {
        pic.fill([t](int p, int x, int y) {
            const float s = p ? 2.f : 1.f;
            if (p == 0) return clip(128 + 90 * std::sin((x * 0.9f + y * 0.4f) * 0.012f + t * 0.05f));
            return clip(128 + 50 * std::sin((p == 1 ? x : y) * s * 0.01f - t * 0.03f));
        });
    };
}

// Lines of words in a 5x7 pixel font drawn at twice its size, scrolling up two pixels per frame.
Source text() {
    return [](int t, Picture &pic) {
        pic.fill([t](int p, int x, int y) {
            const int s = p ? 2 : 1, lx = x * s - 24, ly = y * s + 2 * t;
            const int line = ly / 22, column = lx / 12, gx = lx % 12 / 2, gy = ly % 22 / 2 - 2;
            const bool title = line % 8 == 0;
            const int length = title ? 20 : 40 + int(hash(line, 0, 3) % 30);
            const uint32_t letter = hash(column, line, 7);
            const bool space = letter % 6 == 0 || lx < 0 || column >= length;
            // 64 glyphs whose rows are 5-bit patterns.
            const uint32_t row = hash(int(letter >> 8) % 64, gy, 11) % 32;
            const bool ink = !space && gx < 5 && gy >= 0 && gy < 7 && (row >> gx & 1);
            if (p == 0) return uint8_t(ink ? (title ? 60 : 30) : 232);
            if (p == 1) return uint8_t(ink && title ? 170 : 128);
            return uint8_t(ink && title ? 80 : 128);
        });
    };
}

// The texture fading to black and back over 60 frames.
Source fade(std::shared_ptr<const Texture> texture) {
    return [texture](int t, Picture &pic) {
        const float level = std::fabs(1 - (t % 60) / 30.f);
        pic.fill([&](int p, int x, int y) {
            const float s = p ? 2.f : 1.f, v = texture->at(p, x * s + 100, y * s + 100);
            return clip(p ? 128 + (v - 128) * level : 16 + (v - 16) * level);
        });
    };
}

// The texture panning at a fractional speed.
Source pan(std::shared_ptr<const Texture> texture) {
    return [texture](int t, Picture &pic) {
        const float ox = 20 + 2.6f * t, oy = 40 + 1.3f * t;
        pic.fill([&](int p, int x, int y) {
            const float s = p ? 2.f : 1.f;
            return clip(texture->at(p, x * s + ox, y * s + oy));
        });
    };
}

// --- Annex B reconstruction with the GamePad's implicit headers (libdrc, Vanilla). ---

constexpr uint8_t kSps[] = {0x67, 0x64, 0x00, 0x20, 0xac, 0x2b, 0x40, 0x6c, 0x1e, 0xf3, 0x68};
constexpr uint8_t kPps[] = {0x68, 0xee, 0x06, 0x0c, 0xe8};

void append_nal(Bytes &out, std::span<const uint8_t> nal) {
    out.insert(out.end(), {0, 0, 0, 1});
    out.insert(out.end(), nal.begin(), nal.end());
}

Bytes slice_nal(std::span<const uint8_t> payload, bool idr, unsigned frame_num) {
    const uint32_t header = idr ? 0x25b804ffu : 0x21e003ffu | (frame_num & 0xff) << 13;
    Bytes nal{uint8_t(header >> 24), uint8_t(header >> 16), uint8_t(header >> 8), uint8_t(header)};
    int zeros = 0;
    for (uint8_t byte : payload) {
        if (zeros >= 2 && byte <= 3) {
            nal.push_back(3);
            zeros = 0;
        }
        nal.push_back(byte);
        zeros = byte ? 0 : zeros + 1;
    }
    return nal;
}

Bytes annexb(std::span<const uint8_t> payload, bool idr, unsigned frame_num) {
    Bytes out;
    if (idr) {
        append_nal(out, kSps);
        append_nal(out, kPps);
    }
    append_nal(out, slice_nal(payload, idr, frame_num));
    return out;
}

struct Decoder {
    AVCodecContext *context = nullptr;
    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    explicit Decoder(bool strict = true) {
        context = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
        context->thread_count = 1;
        context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        context->apply_cropping = 0; // Compare the padding columns with the encoder's reference too.
        if (strict) context->err_recognition = AV_EF_EXPLODE | AV_EF_BITSTREAM | AV_EF_BUFFER | AV_EF_CAREFUL;
        else context->error_concealment = 0, context->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;
        AVDictionary *opts = nullptr;
        av_dict_set(&opts, "flags2", "+export_mvs", 0);
        const int opened = avcodec_open2(context, nullptr, &opts);
        av_dict_free(&opts);
        if (opened < 0) fail("cannot open the H.264 decoder");
    }
    ~Decoder() {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&context);
    }
    // Returns the decoded 864x480 I420 picture, or nothing on a decoder error.
    std::optional<Bytes> decode(const Bytes &stream) {
        Bytes padded = stream;
        padded.resize(stream.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        packet->data = padded.data();
        packet->size = int(stream.size());
        if (avcodec_send_packet(context, packet) < 0 || avcodec_receive_frame(context, frame) < 0) return {};
        if (frame->width != kW || frame->height != kH || frame->format != AV_PIX_FMT_YUV420P ||
            (frame->decode_error_flags && context->err_recognition))
            return {};
        Bytes out(bd::DrcVideoFrameBytes);
        uint8_t *dst = out.data();
        for (int p = 0; p < 3; ++p) {
            const int w = p ? kW / 2 : kW, h = p ? kH / 2 : kH;
            for (int y = 0; y < h; ++y, dst += w) std::memcpy(dst, frame->data[p] + y * frame->linesize[p], w);
        }
        return out;
    }
};

Bytes reference(const bd::x264::NativeEncoder &encoder) {
    const auto ref = encoder.ReferencePicture();
    Bytes out(bd::DrcVideoFrameBytes);
    uint8_t *dst = out.data();
    for (int p = 0; p < 3; ++p) {
        const int w = p ? kW / 2 : kW, h = p ? kH / 2 : kH;
        for (int y = 0; y < h; ++y, dst += w) std::memcpy(dst, ref.yuv[p] + y * ref.stride[p], w);
    }
    return out;
}

// --- Metrics ---

double psnr_y(const Bytes &a, const Bytes &b) {
    double sse = 0;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kVisible; ++x) {
            const int d = a[y * kW + x] - b[y * kW + x];
            sse += d * d;
        }
    const double mse = sse / (kVisible * kH);
    return mse ? 10 * std::log10(255.0 * 255.0 / mse) : 99;
}

// Mean SSIM of the visible luma over 8x8 windows on a 4-pixel grid.
double ssim_y(const Bytes &a, const Bytes &b) {
    constexpr double c1 = 6.5025, c2 = 58.5225;
    double total = 0;
    int count = 0;
    for (int y = 0; y + 8 <= kH; y += 4)
        for (int x = 0; x + 8 <= kVisible; x += 4) {
            double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
            for (int j = 0; j < 8; ++j)
                for (int i = 0; i < 8; ++i) {
                    const double va = a[(y + j) * kW + x + i], vb = b[(y + j) * kW + x + i];
                    sa += va, sb += vb, saa += va * va, sbb += vb * vb, sab += va * vb;
                }
            const double ma = sa / 64, mb = sb / 64, va = saa / 64 - ma * ma, vb = sbb / 64 - mb * mb,
                         cov = sab / 64 - ma * mb;
            total += (2 * ma * mb + c1) * (2 * cov + c2) / ((ma * ma + mb * mb + c1) * (va + vb + c2));
            ++count;
        }
    return total / count;
}

// The bytes up to each chunk end must decode the chunk's six macroblock rows. Replace the rest of
// the slice with complementary filler bytes, decode without concealment after the same earlier
// frames, and compare those rows with the full decode. The filler keeps FFmpeg, which reads a few
// bytes ahead, from stopping early (trailing zero bytes would end the NAL unit). The lowest three
// luma lines (two chroma) of the last row are deblocked against the next row.
void check_chunk_prefixes(const std::vector<Bytes> &earlier, const bd::EncodedVideoFrame &frame,
                          unsigned frame_num, const Bytes &full, const std::string &label) {
    Bytes payload;
    for (size_t chunk = 0; chunk + 1 < frame.chunks.size(); ++chunk) {
        payload.insert(payload.end(), frame.chunks[chunk].bytes.begin(), frame.chunks[chunk].bytes.end());
        for (uint8_t filler : {0x55, 0xaa}) {
            Bytes truncated = payload;
            truncated.resize(payload.size() + 64, filler);
            Decoder decoder(false);
            for (const auto &stream : earlier) decoder.decode(stream);
            auto prefix = decoder.decode(annexb(truncated, frame.idr, frame_num));
            if (!prefix) fail(label + ": chunk prefix does not decode");
            const int rows = int(chunk + 1) * 6;
            for (int p = 0; p < 3; ++p) {
                const int w = p ? kW / 2 : kW, lines = rows * (p ? 8 : 16) - (p ? 2 : 3);
                const size_t offset = p == 0 ? 0 : p == 1 ? kW * kH : kW * kH * 5 / 4;
                const auto a = prefix->begin() + offset, end = a + size_t(w) * lines;
                if (const auto at = std::mismatch(a, end, full.begin() + offset).first; at != end)
                    fail(label + ": chunk " + std::to_string(chunk) + " ends before its macroblock rows (plane " +
                         std::to_string(p) + " line " + std::to_string((at - a) / w) + ")");
            }
        }
    }
}

struct Result {
    double psnr = 0, ssim = 0, ms = 0, max_ms = 0;
    size_t bytes = 0, max_bytes = 0, idr_bytes = 0;
    int frames = 0, idrs = 0;
};

Result run(const Source &source, const bd::x264::EncoderOptions &options, int frames, const std::string &label) {
    bd::x264::NativeEncoder encoder(options);
    if (!encoder.IsValid()) fail(label + ": encoder did not initialize");
    Decoder decoder;
    Result result;
    Picture picture;
    std::vector<Bytes> gop; // Annex B frames since the last IDR.
    unsigned frame_num = 0;
    std::string error;
    for (int t = 0; t < frames; ++t) {
        source(t, picture);
        const bool want_idr = t % kIdrInterval == 0;
        const auto started = std::chrono::steady_clock::now();
        auto frame = encoder.Encode(picture.yuv, want_idr, error);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        const std::string at = label + " frame " + std::to_string(t);
        if (!frame) fail(at + ": " + error);
        if (frame->idr != want_idr) fail(at + ": unexpected frame type");
        Bytes payload;
        for (size_t i = 0; i < frame->chunks.size(); ++i) {
            const auto &chunk = frame->chunks[i];
            if (chunk.bytes.empty() || chunk.nalType != (frame->idr ? 5 : 1) ||
                chunk.firstMacroblock != int(i * bd::DrcVideoMacroblocksPerChunk) ||
                chunk.lastMacroblock != int((i + 1) * bd::DrcVideoMacroblocksPerChunk - 1))
                fail(at + ": bad chunk " + std::to_string(i));
            payload.insert(payload.end(), chunk.bytes.begin(), chunk.bytes.end());
        }
        frame_num = frame->idr ? 0 : frame_num + 1;
        if (frame->idr) gop.clear();
        const Bytes stream = annexb(payload, frame->idr, frame_num);
        const auto decoded = decoder.decode(stream);
        if (!decoded) fail(at + ": decoder error");
        if (const auto *sd = av_frame_get_side_data(decoder.frame, AV_FRAME_DATA_MOTION_VECTORS)) {
            const auto *mvs = reinterpret_cast<const AVMotionVector *>(sd->data);
            const size_t count = sd->size / sizeof(*mvs);
            for (size_t i = 0; i < count; ++i) {
                const int scale = mvs[i].motion_scale ? mvs[i].motion_scale : 1;
                const int dx_q = mvs[i].motion_x * 4 / scale, dy_q = mvs[i].motion_y * 4 / scale;
                if (dx_q < -64 * 4 || dx_q > 63 * 4 || dy_q < -48 * 4 || dy_q > 48 * 4)
                    fail(at + ": motion vector (" + std::to_string(dx_q) + "," + std::to_string(dy_q) +
                         ") qpel exceeds GamePad range");
            }
        }
        if (const Bytes expected = reference(encoder); *decoded != expected) {
            const size_t i = std::mismatch(decoded->begin(), decoded->end(), expected.begin()).first - decoded->begin();
            const int p = i < size_t(kW * kH) ? 0 : i < size_t(kW * kH * 5 / 4) ? 1 : 2, w = p ? kW / 2 : kW;
            const size_t offset = i - (p == 0 ? 0 : p == 1 ? kW * kH : kW * kH * 5 / 4);
            fail(at + ": decoded picture differs from the encoder's reference in plane " + std::to_string(p) +
                 " at " + std::to_string(offset % w) + "," + std::to_string(offset / w));
        }
        if (frame->idr && Decoder().decode(stream) != decoded) fail(at + ": IDR does not decode on its own");
        if (t % (kIdrInterval / 2) == 0 || t + 1 == frames) check_chunk_prefixes(gop, *frame, frame_num, *decoded, at);
        gop.push_back(stream);
        result.psnr += psnr_y(picture.yuv, *decoded);
        result.ssim += ssim_y(picture.yuv, *decoded);
        result.ms += ms;
        result.max_ms = std::max(result.max_ms, ms);
        result.bytes += payload.size();
        result.max_bytes = std::max(result.max_bytes, payload.size());
        if (frame->idr) result.idr_bytes += payload.size(), ++result.idrs;
        ++result.frames;
    }
    return result;
}
} // namespace

int main(int argc, char **argv) {
    const int frames = argc > 1 ? std::atoi(argv[1]) : 120;
    if (frames < 1) fail("frame count must be positive");
    av_log_set_level(AV_LOG_FATAL);
    const auto texture = std::make_shared<const Texture>();
    const std::pair<const char *, Source> sequences[] = {
        {"gradient", gradient()}, {"text", text()}, {"fade", fade(texture)}, {"pan", pan(texture)}};
    using bd::x264::Motion;
    // q-match targets the native encoder's average rate on the same sequence.
    const std::pair<const char *, bd::x264::EncoderOptions> encoders[] = {
        {"native", {.quality = false}},
        {"quality", {.quality = true}},
        {"q-match", {.quality = true}},
        {"q-int", {.quality = true, .motion = Motion::Integer}},
        {"q-zero", {.quality = true, .motion = Motion::Zero}},
    };
    std::printf("%-9s %-8s %7s %7s %8s %8s %8s %6s %6s\n", "sequence", "encoder", "PSNR-Y", "SSIM-Y", "bytes/f",
                "max B", "IDR B", "ms/f", "max ms");
    for (const auto &[sequence, source] : sequences) {
        double native_kbps = 0;
        for (auto [name, options] : encoders) {
            if (name == std::string("q-match")) options.kbps = std::max(int(native_kbps), 1000);
            const auto r = run(source, options, frames, std::string(sequence) + "/" + name);
            if (!options.quality) native_kbps = r.bytes * 8 * 59.94 / 1000 / r.frames;
            std::printf("%-9s %-8s %7.2f %7.4f %8zu %8zu %8zu %6.2f %6.2f\n", sequence, name, r.psnr / r.frames,
                        r.ssim / r.frames, r.bytes / r.frames, r.max_bytes, r.idrs ? r.idr_bytes / r.idrs : 0,
                        r.ms / r.frames, r.max_ms);
        }
    }
    return 0;
}
