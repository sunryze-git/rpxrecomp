#include "buildprogress.h"
#include <cassert>

namespace {
using Phase = BuildProgress::Phase;

// Smoothing is in floating point.
bool near(double a, double b) { return a - b < 2 && b - a < 2; }

// A title whose `objects` object files each take `each` ms to compile, one after another.
void compile(BuildProgress &p, int objects, int64_t &now, int64_t each) {
    assert(p.feed("rpx-progress: build " + std::to_string(objects), now));
    for (int i = 0; i < objects; ++i) {
        now += each;
        assert(p.feed("rpx-progress: object", now));
    }
}
} // namespace

int main() {
    // Only progress lines count, and malformed ones change nothing.
    BuildProgress p;
    int64_t now = 1000;
    p.reset(now);
    assert(!p.feed("== rpxrecomp", now) && !p.feed("make: Entering directory", now) && !p.feed("", now));
    assert(!p.feed("rpx-progress: build", now) && !p.feed("rpx-progress: build 0", now) &&
           !p.feed("rpx-progress: build x", now));
    assert(!p.feed("rpx-progress: stage 0 3 host", now) && !p.feed("rpx-progress: stage 4 3 host", now) &&
           !p.feed("rpx-progress: stage 2", now));
    assert(!p.feed("rpx-progress: object", now) && !p.feed("rpx-progress: nonsense", now));
    assert(p.indeterminate() && p.percent() == 0 && p.currentPhase() == Phase::Preparing && p.remaining(now) == -1);

    // An update: its MB, then the build of its game starts over.
    BuildProgress update;
    update.reset(now);
    assert(!update.feed("rpx-progress: download 1", now) && !update.feed("rpx-progress: download 3 2", now));
    for (int i = 0; i <= 5; ++i)
        assert(update.feed("rpx-progress: download " + std::to_string(20 * i) + " 200", now + 1000 * i));
    assert(update.currentPhase() == Phase::Downloading && !update.indeterminate() && update.percent() == 50 &&
           update.remaining(now + 5000) == 5000);

    // A single title: code generation has no measure, then compiling, then the link.
    assert(p.feed("rpx-progress: build 40", now));
    assert(!p.indeterminate() && p.currentPhase() == Phase::Compiling && p.objectsTotal() == 40 && p.percent() == 0);
    for (int i = 0; i < 2; ++i) {
        now += 1000;
        assert(p.feed("rpx-progress: object", now));
    }
    // Two samples are too few for an estimate.
    assert(p.objectsDone() == 2 && p.remaining(now) == -1);
    now += 1000;
    p.feed("rpx-progress: object", now);
    assert(p.objectsDone() == 3 && p.percent() == 7);
    // 3 objects in 3 s leaves 37 more: 37 s.
    assert(p.remaining(now) == 37000);
    assert(p.remaining(now + 7000) == 30000 && p.remaining(now + 100000) == 0);
    assert(BuildProgress::describe(p.remaining(now)) == "< 1 minute");

    // A slow object (10 s) moves the estimate only part of the way, so that the countdown does not jump:
    // the raw finish is 36 / (4 objects in 13 s) = 117 s later, and the smoothed one moves 30% of the
    // way from the old finish.
    now += 10000;
    p.feed("rpx-progress: object", now);
    assert(near(p.remaining(now), 41000 + 0.3 * (now + 117000 - 41000) - now));

    // Linking ends the job at once.
    p.feed("rpx-progress: link", now);
    assert(p.currentPhase() == Phase::Linking && p.percent() == 99 && p.remaining(now) == 0);

    // Steady objects give a steady countdown.
    BuildProgress steady;
    steady.reset(now = 0);
    steady.feed("rpx-progress: build 100", now);
    int64_t previous = -1;
    for (int i = 1; i <= 99; ++i) {
        now += 2000;
        steady.feed("rpx-progress: object", now);
        if (i < 3) continue;
        assert(near(steady.remaining(now), (100 - i) * 2000));
        assert(previous < 0 || near(previous - steady.remaining(now), 2000));
        previous = steady.remaining(now);
    }

    // Objects beyond the total do not push the bar past it.
    BuildProgress over;
    over.reset(now = 0);
    over.feed("rpx-progress: build 2", now);
    for (int i = 0; i < 5; ++i) over.feed("rpx-progress: object", ++now);
    assert(over.objectsDone() == 2 && over.percent() == 95);

    // Several stages: the first, the runtime, says nothing about the rest.
    BuildProgress all;
    now = 0;
    all.reset(now);
    assert(all.feed("rpx-progress: stage 1 4 host", now));
    assert(all.stageIndex() == 1 && all.stageCount() == 4 && all.stageName() == "host" && !all.indeterminate());
    assert(all.percent() == 0 && all.remaining(now) == -1);
    now += 500000;
    all.feed("rpx-progress: stage 2 4 iosu", now);
    assert(all.percent() == 25 && all.stageName() == "iosu" && all.remaining(now) == -1);
    compile(all, 10, now, 1000);
    // Compiled but not linked: a quarter, plus 95% of another quarter.
    assert(all.percent() == 49);
    all.feed("rpx-progress: link", now);
    now += 5000;
    all.feed("rpx-progress: stage 3 4 menu", now);
    // One stage (15 s) is done, so the two left take about 15 s each.
    assert(all.stageName() == "menu" && all.percent() == 50 && all.remaining(now) == 30000);
    compile(all, 20, now, 500);
    // Half plus 95% of a quarter.
    assert(all.percent() == 74);
    all.feed("rpx-progress: link", now);
    now += 4000;
    all.feed("rpx-progress: stage 4 4 chat", now);
    assert(all.percent() == 75 && all.stageName() == "chat");
    all.feed("rpx-progress: link", now);
    assert(all.percent() == 99 && all.remaining(now) == 0);

    // Cafe's own builds leave out the runtime, so the first stage counts, and the last has its own rate.
    BuildProgress core;
    core.reset(now = 0);
    core.feed("rpx-progress: stage 1 2 iosu", now);
    core.feed("rpx-progress: stage 2 2 root", now += 60000);
    assert(core.remaining(now) == 60000);
    BuildProgress last;
    last.reset(now = 0);
    last.feed("rpx-progress: stage 1 1 root", now);
    last.feed("rpx-progress: build 40", now);
    for (int i = 0; i < 3; ++i) last.feed("rpx-progress: object", now += 1000);
    assert(near(last.remaining(now), 37000));

    // Names hold spaces and are optional.
    BuildProgress named;
    named.reset(0);
    named.feed("rpx-progress: stage 1 2 two words", 0);
    assert(named.stageName() == "two words");
    named.feed("rpx-progress: stage 2 2", 0);
    assert(named.stageName().empty());

    assert(BuildProgress::describe(-1) == "Estimating...");
    assert(BuildProgress::describe(0) == "< 1 minute" && BuildProgress::describe(59000) == "< 1 minute");
    assert(BuildProgress::describe(60000) == "1 minute" && BuildProgress::describe(89000) == "1 minute");
    assert(BuildProgress::describe(90000) == "2 minutes" && BuildProgress::describe(5 * 60000) == "5 minutes");
    assert(BuildProgress::describe(3600000) == "1 hour" &&
           BuildProgress::describe(3600000 + 5 * 60000) == "1 hour 5 minutes");
    assert(BuildProgress::describe(2 * 3600000 + 60000) == "2 hours 1 minute");
    // Preparing shaders: reading the files, then compiling. Its other lines are not progress.
    BuildProgress shaders;
    shaders.reset(now = 0);
    for (const char *line : {"read", "read 1", "read 5/4", "read 0/0", "read x/4", "compile /4", "files 4/4",
                             "files 3, unreadable 0", "complete: 4 of 4 done"})
        assert(!shaders.feedShaders(line, now));
    assert(shaders.indeterminate() && !shaders.feed("read 1/4", now));
    assert(shaders.feedShaders("read 1/2", now) && shaders.currentPhase() == Phase::ReadingShaders &&
           shaders.percent() == 5);
    assert(shaders.feedShaders("read 2/2", now) && shaders.percent() == 10 && shaders.remaining(now) == -1);
    // What an earlier run did says nothing about the speed: 10 in 10 s leaves 40 s for 40.
    assert(shaders.feedShaders("compile 50/100", now) && shaders.currentPhase() == Phase::CompilingShaders &&
           shaders.remaining(now) == -1);
    // Regressing phases or counts are ignored.
    assert(!shaders.feedShaders("read 1/2", now) && shaders.currentPhase() == Phase::CompilingShaders &&
           shaders.percent() == 55);
    assert(!shaders.feedShaders("compile 40/100", now) && shaders.objectsDone() == 50 && shaders.percent() == 55);
    assert(shaders.feedShaders("compile 60/100", now += 10000) && shaders.objectsDone() == 60 &&
           near(shaders.remaining(now), 40000));
    assert(shaders.feedShaders("compile 100/100", now) && shaders.percent() == 99);
}
