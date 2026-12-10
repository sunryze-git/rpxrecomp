// Host test of /dev/bsp: an attribute write takes no more input than the request gives.
#include "../runtime/ios_bsp.cpp"
#include <sys/mman.h>

namespace {
std::unique_ptr<ios::Device> g_device;
}

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { abort(); }
void log_line(const char *, ...) {}
void ios::register_device(const char *, std::unique_ptr<Device> device) { g_device = std::move(device); }
void iosu::set_ppc_execute(uint8_t) {}

namespace {

constexpr uint32_t kRequest = 0x1000, kOut = 0x2000, kSramSize = 64;

int32_t sram(uint32_t cmd, uint32_t in_len) {
    ios::Ioctl request{cmd, {kRequest, in_len}, {kOut, kSramSize}};
    return g_device->ioctl(0, request);
}

} // namespace

int main() {
    ppc_mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                              -1, 0);
    strcpy((char *)MEM(kRequest + kEntity), "RTC");
    strcpy((char *)MEM(kRequest + kAttribute), "RTC_SRAM");
    st32(kRequest + kSize, kSramSize);
    memset(MEM(kRequest + kPayload), 0xAB, kSramSize);
    int32_t short_write = sram(kWrite, kPayload + 4);
    int32_t write = sram(kWrite, kPayload + kSramSize);
    int32_t read = sram(kRead, kPayload);
    bool kept = ld8(kOut) == 0xAB && ld8(kOut + kSramSize - 1) == 0xAB;
    if (short_write != ios::kInvalid || write != ios::kOk || read != ios::kOk || !kept) {
        fprintf(stderr, "bsp: short write %d, write %d, read %d, kept %d\n", short_write, write, read, kept);
        return 1;
    }
    puts("bsp_test: ok");
}
