#include "logs.h"
#include <QClipboard>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QTime>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>
#ifdef Q_OS_WIN
#include <io.h>
#include <windows.h>
#else
#include <sys/socket.h>
#endif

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

LogCapture::LogCapture() {
    int fds[2];
#ifdef Q_OS_WIN
    // Descriptors do not carry over to a restarted host, which starts on the real stderr.
    const char *inherited = nullptr;
    original = _dup(STDERR_FILENO);
    if (original < 0) return;
    if (_pipe(fds, 65536, _O_BINARY | _O_NOINHERIT) != 0) {
        close(original);
        return;
    }
#else
    // A restarted host inherits the real stderr through the environment, not our dead pipe.
    const char *inherited = getenv("CAFE_STDERR_FD");
    original = inherited ? atoi(inherited) : fcntl(STDERR_FILENO, F_DUPFD, 3);
    if (original < 3 || fcntl(original, F_GETFD) < 0) return;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
        if (!inherited) close(original);
        return;
    }
#endif
    if (dup2(fds[1], STDERR_FILENO) < 0) {
        close(fds[0]);
        close(fds[1]);
        if (!inherited) close(original);
        return;
    }
#ifdef Q_OS_WIN
    // The commands Cafe starts would hold the pipe open, and the reader would never see its end.
    SetHandleInformation(HANDLE(_get_osfhandle(STDERR_FILENO)), HANDLE_FLAG_INHERIT, 0);
#endif
    writer = fds[1];
    if (!inherited) qputenv("CAFE_STDERR_FD", QByteArray::number(original));
    reader = std::thread([fd = fds[0], output = original] {
        read_lines(fd, output);
        close(fd);
    });
}

LogCapture::~LogCapture() {
    if (!reader.joinable()) return;
    while (dup2(original, STDERR_FILENO) < 0 && errno == EINTR) {}
    // Drain queued lines before Qt shuts down, even if another writer duplicated stderr.
#ifndef Q_OS_WIN
    shutdown(writer, SHUT_WR);
#endif
    close(writer);
    reader.join();
    qunsetenv("CAFE_STDERR_FD");
    close(original);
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

bool LogModel::matches(const Line &line) const {
    if (errors_only && !line.error) return false;
    const QString needle = query.trimmed();
    return needle.isEmpty() || line.text.contains(needle, Qt::CaseInsensitive);
}

void LogModel::rebuildVisible() {
    visible.clear();
    visible.reserve(lines.size());
    for (size_t i = 0; i < lines.size(); ++i)
        if (matches(lines[i])) visible.push_back(i);
}

void LogModel::setErrorsOnly(bool value) {
    if (value == errors_only) return;
    beginResetModel();
    errors_only = value;
    rebuildVisible();
    endResetModel();
    emit filterChanged();
}

void LogModel::setFilter(const QString &value) {
    if (value == query) return;
    beginResetModel();
    query = value;
    rebuildVisible();
    endResetModel();
    emit filterChanged();
}

QString LogModel::formattedText() const {
    QStringList out;
    out.reserve(int(visible.size()));
    for (size_t idx : visible) {
        const Line &line = lines[idx];
        out << (line.time + "  " + line.text);
    }
    return out.join('\n');
}

void LogModel::copyText(const QString &text) const {
    if (auto *clipboard = QGuiApplication::clipboard()) clipboard->setText(text);
}

void LogModel::copyAll() const { copyText(formattedText()); }

void LogModel::clear() {
    if (lines.empty()) return;
    beginResetModel();
    lines.clear();
    visible.clear();
    error_count = 0;
    endResetModel();
    emit countsChanged();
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
    std::vector<size_t> added;
    added.reserve(fresh.size());
    for (auto &[time, text] : fresh) {
        const bool is_err = problem.match(text).hasMatch();
        if (is_err) ++error_count;
        const size_t idx = lines.size();
        lines.push_back({time, text, is_err});
        if (matches(lines.back())) added.push_back(idx);
    }
    if (!added.empty()) {
        const int start = int(visible.size());
        beginInsertRows({}, start, start + int(added.size()) - 1);
        visible.insert(visible.end(), added.begin(), added.end());
        endInsertRows();
    }
    if (lines.size() > kKept) {
        const size_t extra = lines.size() - kKept;
        for (size_t i = 0; i < extra; ++i)
            if (lines[i].error) --error_count;
        lines.erase(lines.begin(), lines.begin() + ptrdiff_t(extra));
        size_t removed = 0;
        while (removed < visible.size() && visible[removed] < extra) ++removed;
        if (removed > 0) {
            beginRemoveRows({}, 0, int(removed - 1));
            visible.erase(visible.begin(), visible.begin() + ptrdiff_t(removed));
            endRemoveRows();
        }
        for (size_t &idx : visible) idx -= extra;
    }
    emit countsChanged();
}

int LogModel::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(visible.size()); }

QVariant LogModel::data(const QModelIndex &index, int role) const {
    if (index.row() < 0 || index.row() >= rowCount()) return {};
    const Line &line = lines[visible[index.row()]];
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
