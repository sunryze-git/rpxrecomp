#include "import_trace.h"
#include <cassert>
#include <fstream>
#include <sstream>
#include <string>

static std::istringstream read_log(const std::filesystem::path &path) {
    gzFile file = gzopen(path.c_str(), "rb");
    assert(file);
    std::string data;
    char buf[8192];
    int n;
    while ((n = gzread(file, buf, sizeof(buf))) > 0) data.append(buf, n);
    assert(n == 0 && gzclose(file) == Z_OK);
    return std::istringstream(data);
}

int main() {
    char dir[] = "/tmp/import-trace-XXXXXX";
    assert(mkdtemp(dir));
    auto first = std::filesystem::path(dir) / "0.log.gz";
    auto second = std::filesystem::path(dir) / "1.log.gz";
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
        auto log = read_log(first);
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
        auto log = read_log(first);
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
        auto log = read_log(first);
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
    assert(std::getline(read_log(first), line) && line.find(" f=3 ") != std::string::npos);
    assert(line.find("unimplemented lib::func") != std::string::npos);
    assert(std::getline(read_log(second), line) && line.find(" f=2 ") != std::string::npos);
    {
        const RecompImport receive{0, "coreinit", "OSReceiveMessage", 0, 1, nullptr};
        const RecompImport yield{0, "coreinit", "OSYieldThread", 0, 1, nullptr};
        ImportTrace trace(dir, 16);
        auto empty = [](PPCContext *c) { c->r[3] = 0; };
        auto success = [](PPCContext *c) { c->r[3] = 1; };
        c.r[3] = 123;
        assert(!trace.root_poll(receive, &c, 5, empty));
        assert(trace.root_poll(receive, &c, 5, empty) && !c.r[3]);
        c.r[3] = 123;
        assert(trace.root_poll(receive, &c, 5, success) && c.r[3] == 1);
        assert(!trace.root_poll(receive, &c, 5, empty));
        assert(!trace.root_poll(receive, &c, 6, empty));
        c.r[5] = 1;
        assert(!trace.root_poll(receive, &c, 6, empty));
        assert(!trace.root_poll(yield, &c, 6, empty));
        assert(trace.root_poll(yield, &c, 6, empty));
        trace.frame({5, 42, 100, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 1.25, false,
                     1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
        trace.frame({.frame = 6});
    }
    auto log = read_log(first);
    assert(std::getline(log, line) && line.find("OSReceiveMessage(0000007B,") != std::string::npos);
    assert(std::getline(log, line) && line.ends_with("OSReceiveMessage -> 00000001"));
    assert(!std::getline(log, line));
    std::ifstream frames(std::filesystem::path(dir) / "frames.csv");
    assert(std::getline(frames, line) && line.starts_with("us,frame,interval_ns"));
    assert(std::getline(frames, line) && line.ends_with(",5,100,10,20,30,40,42,50,60,70,80,90,100,110,120,"
                                                       "1.250000,0,1,1,0,0,1,2,3,4,5,6,7,8,9,10"));
    assert(std::getline(frames, line) && line.ends_with(",0,0,0,0"));
    std::filesystem::remove_all(dir);
}
