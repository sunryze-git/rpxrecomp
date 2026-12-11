#include "logs.h"
#include <QRegularExpression>
#include <QTime>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace {
constexpr size_t kKept = 2000;

std::mutex lock;
std::deque<std::pair<QString, QString>> pending; // time, text
LogModel *model;
bool wake_queued;

void post(const QString &text) {
    std::lock_guard guard(lock);
    pending.emplace_back(QTime::currentTime().toString("HH:mm:ss"), text);
    if (pending.size() > kKept) pending.pop_front();
    if (model && !wake_queued) {
        wake_queued = true;
        QMetaObject::invokeMethod(model, "take", Qt::QueuedConnection);
    }
}

void read_lines(int pipe_fd, int original_fd) {
    QByteArray partial;
    char buffer[4096];
    while (true) {
        const ssize_t count = read(pipe_fd, buffer, sizeof buffer);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return;
        for (ssize_t done = 0; done < count;) {
            const ssize_t written = write(original_fd, buffer + done, size_t(count - done));
            if (written <= 0) break;
            done += written;
        }
        partial.append(buffer, count);
        for (qsizetype end; (end = partial.indexOf('\n')) >= 0; partial.remove(0, end + 1))
            post(QString::fromUtf8(partial.left(end)).trimmed());
        if (partial.size() > 65536) partial.clear();
    }
}
} // namespace

void LogModel::capture() {
    // A restarted host inherits the real stderr through the environment, not our dead pipe.
    const char *inherited = getenv("CAFE_STDERR_FD");
    int original = inherited ? atoi(inherited) : dup(STDERR_FILENO);
    int fds[2];
    if (original < 0 || pipe2(fds, O_CLOEXEC) != 0) return;
    if (!inherited) setenv("CAFE_STDERR_FD", std::to_string(original).c_str(), 1);
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    std::thread(read_lines, fds[0], original).detach();
}

LogModel::LogModel(QObject *parent) : QAbstractListModel(parent) {
    {
        std::lock_guard guard(lock);
        model = this;
    }
    take();
}

LogModel::~LogModel() {
    std::lock_guard guard(lock);
    model = nullptr;
}

void LogModel::take() {
    std::deque<std::pair<QString, QString>> fresh;
    {
        std::lock_guard guard(lock);
        fresh.swap(pending);
        wake_queued = false;
    }
    if (fresh.empty()) return;
    static const QRegularExpression problem("\\b(error|failed|fatal|crash)", QRegularExpression::CaseInsensitiveOption);
    beginInsertRows({}, int(lines.size()), int(lines.size() + fresh.size() - 1));
    for (auto &[time, text] : fresh) lines.push_back({time, text, problem.match(text).hasMatch()});
    endInsertRows();
    if (lines.size() > kKept) {
        const int extra = int(lines.size() - kKept);
        beginRemoveRows({}, 0, extra - 1);
        lines.erase(lines.begin(), lines.begin() + extra);
        endRemoveRows();
    }
}

int LogModel::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(lines.size()); }

QVariant LogModel::data(const QModelIndex &index, int role) const {
    if (index.row() < 0 || index.row() >= rowCount()) return {};
    const Line &line = lines[index.row()];
    switch (role) {
    case TimeRole: return line.time;
    case TextRole: return line.text;
    case ErrorRole: return line.error;
    }
    return {};
}

QHash<int, QByteArray> LogModel::roleNames() const {
    return {{TimeRole, "time"}, {TextRole, "text"}, {ErrorRole, "error"}};
}
