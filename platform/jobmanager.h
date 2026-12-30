#pragma once
#include <QList>
#include <QString>
#include <QVariantList>
#include <algorithm>

// One worker owns the build tools. A launch is a request to use a job's result,
// so changing the requested title need not throw away an expensive build.
class JobManager {
public:
    struct Job {
        int key = 0;
        QString kind, id, name, source;
        bool outdated = false, guest_only = false, stopping = false;
    };

    Job active;
    QList<Job> waiting;
    int launch = 0, guest = 0;

    int submit(Job job, bool first = false) {
        const auto matches = [&](const Job &other) {
            if (job.kind == "import") return other.kind == job.kind && other.source == job.source;
            if (job.kind == "build") return other.kind == job.kind;
            // It also builds the game, but a build does not get the update.
            if (job.kind == "update" && other.kind != job.kind) return false;
            // A running title cannot wait for an update, which starts when it stops.
            if (job.guest_only && other.kind == "update" && other.key != active.key) return false;
            return !job.id.isEmpty() && other.id == job.id;
        };
        if (!active.stopping && matches(active)) {
            active.guest_only &= job.guest_only;
            return active.key;
        }
        for (auto &other : waiting) {
            if (!matches(other)) continue;
            // A forced rebuild must not become a cache hit when Play joins it.
            other.guest_only &= job.guest_only;
            other.outdated |= job.outdated || job.kind == "rebuild";
            const int key = other.key;
            if (first) prioritize(key);
            return key;
        }
        job.key = ++serial;
        if (first) waiting.prepend(job);
        else waiting.append(job);
        return job.key;
    }

    void prioritize(int key) {
        const auto it = find(key);
        if (it != waiting.end()) waiting.move(it - waiting.begin(), 0);
    }

    bool remove(int key) {
        const auto it = find(key);
        if (it == waiting.end()) return false;
        waiting.erase(it);
        return true;
    }

    Job lookup(int key) const {
        if (!key) return {};
        if (active.key == key) return active;
        for (const auto &job : waiting)
            if (job.key == key) return job;
        return {};
    }

    QVariantList tasks() const {
        QVariantList list;
        const auto add = [&](const Job &job) {
            list.append(QVariantMap{{"key", job.key},
                                    {"kind", job.kind},
                                    {"titleId", job.id},
                                    {"name", job.name},
                                    {"active", job.key == active.key}});
        };
        if (active.key) add(active);
        for (const auto &job : waiting) add(job);
        return list;
    }

private:
    QList<Job>::iterator find(int key) {
        return std::find_if(waiting.begin(), waiting.end(), [key](const Job &job) { return job.key == key; });
    }
    int serial = 0;
};
