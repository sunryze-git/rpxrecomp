#include "shadercache.h"
#include "../runtime/platform.h"
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QLocale>

namespace {
// Where the runtime puts its pipeline caches when the user has not moved them.
QString cache_directory() {
#ifdef Q_OS_WIN
    const QString base = QDir::fromNativeSeparators(qEnvironmentVariable("LOCALAPPDATA"));
    if (!QDir::isAbsolutePath(base)) return {};
#else
    QString base = QString::fromStdString(platform::user_directory(platform::UserDirectory::Cache));
    // Qt can still find a home directory when HOME is unset.
    if (base.isEmpty()) base = QDir::homePath() + "/.cache";
#endif
    return base + "/rpxrecomp/latte/vulkan";
}
} // namespace

ShaderCache::ShaderCache(QObject *parent)
    : QObject(parent), directory(cache_directory()), relocated(qEnvironmentVariableIsSet("RECOMP_LATTE_CACHE_DIR")) {}

void ShaderCache::refresh() {
    total = 0;
    // Empty when there is no default directory, and QDir takes an empty path as the current one.
    if (!directory.isEmpty())
        for (QDirIterator files(directory, QDir::Files, QDirIterator::Subdirectories); files.hasNext();) {
            files.next();
            total += files.fileInfo().size();
        }
    text = total ? QLocale().formattedDataSize(total) : QString("Empty");
    emit changed();
}

bool ShaderCache::clear() {
    const QFileInfo path(directory);
    // removeRecursively follows a link at the root and empties its target.
    const bool local = !relocated && !directory.isEmpty() && !path.isSymLink() && !path.isJunction();
    const bool cleared = local && (!path.exists() || (path.isDir() && QDir(directory).removeRecursively()));
    refresh();
    return cleared;
}
