// Writes a fixture file for the Qt host tests.
#pragma once
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <cstdio>
#include <cstdlib>

inline void write(const QString &path, const QByteArray &data) {
    const bool made = QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!made || !file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) {
        fprintf(stderr, "cannot write %s\n", qPrintable(path));
        abort();
    }
}
