// Progress of a title build, from the lines that runtime/recomp.mk and scripts/setup.sh print when the
// environment sets RPX_PROGRESS:
//   rpx-progress: stage <index> <count> <name>   setup.sh starts building one of <count> things (from 1)
//   rpx-progress: build <objects>                make starts compiling <objects> object files
//   rpx-progress: object                         one object file is compiled
//   rpx-progress: link                           make links the program
// Times are milliseconds from any steady clock, so that tests can supply their own.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

class BuildProgress {
public:
    enum class Phase { Preparing, Compiling, Linking };

    static constexpr std::string_view prefix = "rpx-progress: ";
    // A smoothed finish time moves this far toward each new estimate.
    static constexpr double smoothing = 0.3;
    // Objects that must be done before their rate says anything about the rest.
    static constexpr int minimumSamples = 3;
    // Part of a program's bar that compiling covers, then linking, before it is done.
    static constexpr double compileShare = 0.95;
    static constexpr double linkShare = 0.99;

    void reset(int64_t now) {
        *this = BuildProgress{};
        stageStarted = now;
    }

    // Returns whether the line was a progress line.
    bool feed(std::string_view line, int64_t now) {
        if (!line.starts_with(prefix)) return false;
        line.remove_prefix(prefix.size());
        const std::string_view word = line.substr(0, line.find(' '));
        const std::string_view rest = word.size() < line.size() ? line.substr(word.size() + 1) : std::string_view{};
        if (word == "stage") {
            const size_t first = rest.find(' '), second = first == rest.npos ? first : rest.find(' ', first + 1);
            const int index = number(rest.substr(0, first)), count = first == rest.npos ? 0 : number(rest.substr(first + 1, second - first - 1));
            if (index < 1 || count < index) return false;
            // The runtime build is not like a title's, so it says nothing of the others.
            if (stage > 0 && name != "host") {
                finishedStages++;
                finishedTime += now - stageStarted;
            }
            stage = index;
            stages = count;
            name = second == rest.npos ? std::string() : std::string(rest.substr(second + 1));
            stageStarted = now;
            phase = Phase::Preparing;
            objects = done = 0;
            update(now);
        } else if (word == "build") {
            const int count = number(rest);
            if (count < 1) return false;
            phase = Phase::Compiling;
            objects = count;
            done = 0;
            compileStarted = lastDone = now;
            update(now);
        } else if (word == "object") {
            if (phase != Phase::Compiling) return false;
            done = std::min(done + 1, objects);
            lastDone = now;
            update(now);
        } else if (word == "link") {
            phase = Phase::Linking;
            update(now);
        } else {
            return false;
        }
        return true;
    }

    Phase currentPhase() const { return phase; }
    int stageIndex() const { return stage; }
    int stageCount() const { return stages; }
    const std::string &stageName() const { return name; }
    int objectsDone() const { return done; }
    int objectsTotal() const { return objects; }
    // Whether there is no measure yet: nothing is running that reports its progress.
    bool indeterminate() const { return stages == 0 && phase == Phase::Preparing; }

    // How far the whole job is, from 0 to 1. A job that has not finished stays under 1.
    double fraction() const {
        double part = 0;
        if (phase == Phase::Compiling && objects > 0) part = compileShare * done / objects;
        else if (phase == Phase::Linking) part = linkShare;
        if (stages == 0) return part;
        return std::min((stage - 1 + part) / stages, linkShare);
    }
    int percent() const { return int(std::lround(fraction() * 100)); }

    // Milliseconds left, or -1 until there is enough to say.
    int64_t remaining(int64_t now) const { return haveFinish ? std::max<int64_t>(0, int64_t(finish) - now) : -1; }

    // "Estimating...", "< 1 minute", "1 minute", "5 minutes", "1 hour 5 minutes".
    static std::string describe(int64_t milliseconds) {
        if (milliseconds < 0) return "Estimating...";
        const int64_t seconds = (milliseconds + 500) / 1000;
        if (seconds < 60) return "< 1 minute";
        const int64_t minutes = (seconds + 30) / 60;
        const auto plural = [](int64_t n, const char *unit) { return std::to_string(n) + " " + unit + (n == 1 ? "" : "s"); };
        if (minutes < 60) return plural(minutes, "minute");
        const int64_t hours = minutes / 60, spare = minutes % 60;
        return plural(hours, "hour") + (spare ? " " + plural(spare, "minute") : std::string());
    }

private:
    static int number(std::string_view text) {
        const std::string copy(text);
        char *end = nullptr;
        const long value = std::strtol(copy.c_str(), &end, 10);
        return !copy.empty() && *end == '\0' && value >= 0 && value < 1'000'000 ? int(value) : -1;
    }

    // Folds a new estimate of the finish time into the smoothed one, so that the countdown does not
    // jump with each object.
    void update(int64_t now) {
        const double estimate = estimateFinish(now);
        if (estimate < 0) {
            if (phase == Phase::Preparing) haveFinish = false;
            return;
        }
        // The link ends the job, so there is nothing left to smooth.
        finish = haveFinish && phase != Phase::Linking ? finish + smoothing * (estimate - finish) : estimate;
        haveFinish = true;
    }

    // When the current stage ends, or -1 if it is not known.
    double stageFinish(int64_t now) const {
        if (phase == Phase::Linking) return double(now);
        if (phase == Phase::Compiling && done >= minimumSamples && lastDone > compileStarted) {
            const double rate = double(done) / double(lastDone - compileStarted);
            return double(lastDone) + (objects - done) / rate;
        }
        return -1;
    }

    // When the whole job ends: the later stages take as long as the earlier ones did, on average.
    double estimateFinish(int64_t now) const {
        const double current = stageFinish(now);
        if (stages == 0) return current;
        if (finishedStages == 0) return stage == stages ? current : -1;
        const double average = double(finishedTime) / finishedStages;
        const double left = std::max(0.0, double(stages - stage) * average);
        return (current >= 0 ? current : double(std::max<int64_t>(stageStarted + int64_t(average), now))) + left;
    }

    Phase phase = Phase::Preparing;
    int stage = 0, stages = 0, objects = 0, done = 0, finishedStages = 0;
    std::string name;
    int64_t stageStarted = 0, compileStarted = 0, lastDone = 0, finishedTime = 0;
    double finish = 0;
    bool haveFinish = false;
};
