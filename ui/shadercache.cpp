#include "shadercache.h"
#include <QDir>
#include <QDirIterator>
#include <QLocale>

namespace {
// Where the runtime puts its pipeline caches when the user has not moved them.
QString cache_directory() {
#ifdef Q_OS_WIN
    const QString base = QDir::fromNativeSeparators(qEnvironmentVariable("LOCALAPPDATA"));
#else
    const QString xdg = qEnvironmentVariable("XDG_CACHE_HOME");
    const QString base = xdg.startsWith('/') ? xdg : QDir::homePath() + "/.cache";
#endif
    return base + "/rpxrecomp/latte/vulkan";
}
} // namespace

ShaderCache::ShaderCache(QObject *parent)
    : QObject(parent), directory(cache_directory()), relocated(qEnvironmentVariableIsSet("RECOMP_LATTE_CACHE_DIR")) {
    refresh();
}

void ShaderCache::refresh() {
    qint64 bytes = 0;
    for (QDirIterator files(directory, QDir::Files, QDirIterator::Subdirectories); files.hasNext();) {
        files.next();
        bytes += files.fileInfo().size();
    }
    text = bytes ? QLocale().formattedDataSize(bytes) : QString("Empty");
    emit changed();
}

void ShaderCache::clear() {
    if (!relocated) QDir(directory).removeRecursively();
    refresh();
}
