#include "gx2.h"
#include "gx2_vk_scan.h"
#include <algorithm>
#include <sys/mman.h>

using namespace gx2::vk;
std::vector<uint8_t> sample_scan(Device &, Recorder &, const ImagePtr &);

namespace {
class GuestMemory {
    static constexpr size_t size = uint64_t{1} << 32;
    void *base = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

public:
    GuestMemory() {
        if (base == MAP_FAILED) throw std::runtime_error("reserve guest scan fixture memory");
        ppc_mem = static_cast<uint8_t *>(base);
    }
    ~GuestMemory() {
        ppc_mem = nullptr;
        munmap(base, size);
    }
};

gx2::Surface scan_surface(uint32_t address, uint32_t width) {
    gx2::Surface s{};
    s.image = address;
    s.dim = s.depth = s.mip_levels = 1;
    s.width = width;
    s.height = 3;
    s.format = 0x1a;
    s.tile_mode = 1;
    gx2::calc_surface(s);
    return s;
}

ImagePtr upload_new_scan(Device &device, Recorder &recorder, const gx2::Surface &s) {
    ImagePtr image;
    std::vector<uint8_t> rows;
    upload_scan(device, recorder, s, {s.width, s.height}, image, rows);
    return image;
}
}

void check_scan_transfer(Device &device, Display &display, Process &outgoing, Process &home) {
    GuestMemory guest;
    Recorder source(device), consumer(device);
    Display::Producer root(display, source, outgoing);
    display.set_owner(&outgoing);
    std::array roots{scan_surface(0x10000, 7), scan_surface(0x20000, 5)};
    std::array saved{scan_surface(0xe3500000, 7), scan_surface(0xe38c0000, 5)};
    std::array<std::vector<uint8_t>, 2> expected;
    for (auto output : {display::kTv, display::kDrc}) {
        auto &s = roots[output];
        for (unsigned i = 0; i < s.width * s.height * 4; ++i)
            expected[output].push_back(static_cast<uint8_t>(13 * i + 29 * output));
        std::fill_n(MEM(saved[output].image), uint32_t(saved[output].image_size), 0xa7);
        gx2::write_level(s, 0, 0, expected[output]);
        root.copy_scan(output, upload_new_scan(device, source, s));
    }
    auto front = root.flip();
    for (auto output : {display::kTv, display::kDrc}) {
        if (source.readback(front.images[output]) != expected[output])
            throw std::runtime_error("root guest upload, scan copy or flip changed pixels");
        gx2::write_level(saved[output], 0, 0, expected[output]);
    }
    display.set_owner(&home);
    for (auto output : {display::kTv, display::kDrc}) {
        const auto &s = saved[output];
        if (s.pitch <= s.width || MEM(s.image)[s.width * 4] != 0xa7)
            throw std::runtime_error("foreground scan overwrote guest row padding");
        auto texture = upload_new_scan(device, consumer, s);
        if (sample_scan(device, consumer, texture) != expected[output])
            throw std::runtime_error("HOME shader read incorrect saved scan bytes");
    }
}
