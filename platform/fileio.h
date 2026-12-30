// Files and their paths, as the platform's stores take, read and name them.
#pragma once
#include <QDateTime>
#include <QFile>
#include <QUrl>

namespace fileio {
// The path of a file URL, or the text itself.
inline QString localPath(const QString &location) {
    const QUrl url(location);
    return url.isLocalFile() ? url.toLocalFile() : location;
}

// The time now, as the names of backups have it.
inline QString stamp() { return QDateTime::currentDateTime().toString("yyyy-MM-dd HH-mm-ss"); }

// The whole file, or nothing when it cannot be opened.
inline QByteArray contents(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
} // namespace fileio
