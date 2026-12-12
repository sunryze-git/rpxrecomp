#include "import_trace.h"
#include <cassert>
#include <fstream>
#include <string>

int main() {
    char dir[] = "/tmp/import-trace-XXXXXX";
    assert(mkdtemp(dir));
    auto first = std::filesystem::path(dir) / "0.log";
    auto second = std::filesystem::path(dir) / "1.log";
    const RecompImport import{0, "lib", "func", 0, 1, nullptr};
    {
        ImportTrace trace(dir, 32768);
        auto produce = [&](uint32_t id) {
            PPCContext c{};
            c.lr = 0x12345678;
            c.r[3] = id;
            for (int i = 0; i < 4000; ++i) {
                trace.record(import, c, id, false);
                trace.record(import, c, id, true);
            }
        };
        std::thread a(produce, 1), b(produce, 2);
        a.join();
        b.join();
    }
    std::string line;
    {
        std::ifstream log(first);
        int counts[2]{};
        while (std::getline(log, line)) {
            int id = line.find(" f=1 ") != std::string::npos ? 1 : 2;
            assert(line.find(" f=" + std::to_string(id) + " t=") != std::string::npos);
            std::string arg = "0000000" + std::to_string(id);
            if (counts[id - 1]++ % 2)
                assert(line.ends_with("lib::func -> " + arg));
            else
                assert(line.ends_with("lib::func(" + arg + ", 00000000, 00000000, 00000000) lr=12345678"));
        }
        assert(counts[0] == 8000 && counts[1] == 8000);
    }
    PPCContext c{};
    {
        ImportTrace trace(dir, 32768);
        std::atomic<int> accepted{0};
        std::thread producer([&] {
            while (trace.record(import, c, 1, true)) ++accepted;
        });
        while (!accepted.load()) std::this_thread::yield();
        trace.stop();
        producer.join();
        assert(!trace.record(import, c, 1, true));
        std::ifstream log(first);
        int saved = 0;
        while (std::getline(log, line))
            if (!line.starts_with("#")) ++saved;
        assert(saved == accepted);
    }
    {
        ImportTrace trace(dir, 1);
        for (int i = 0; i < 10000; ++i) trace.record(import, c, 0, false);
    }
    {
        std::ifstream log(first);
        int saved = 0, lost = 0;
        while (std::getline(log, line)) {
            if (line.starts_with("# dropped ")) lost += std::stoi(line.substr(10));
            else ++saved;
        }
        assert(saved && lost && saved + lost == 10000);
    }
    {
        ImportTrace trace(dir, 8, 1);
        for (int i = 1; i <= 3; ++i) trace.record(import, c, i, false, true);
    }
    assert(std::getline(std::ifstream(first), line) && line.find(" f=3 ") != std::string::npos);
    assert(line.find("unimplemented lib::func") != std::string::npos);
    assert(std::getline(std::ifstream(second), line) && line.find(" f=2 ") != std::string::npos);
    std::filesystem::remove_all(dir);
}
