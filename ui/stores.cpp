#include "stores.h"
#include <QDesktopServices>
#include <QUrl>

namespace {
bool open_folder(const QString &path) { return QDesktopServices::openUrl(QUrl::fromLocalFile(path)); }
}

void DesktopNandStore::showInFiles() { open_folder(path()); }

void DesktopNandStore::showDumps() {
    if (dumpsPath().isEmpty()) return;
    QDir().mkpath(dumpsPath());
    open_folder(dumpsPath());
}

void DesktopNandStore::showBackups() {
    QDir().mkpath(backupsPath());
    open_folder(backupsPath());
}

void DesktopNandStore::showSaves(const QString &id) {
    if (hasSaves(id)) open_folder(saveDirectory(id));
}

void DesktopNandStore::showTitle(const QString &id) {
    if (const QString folder = titleDirectory(id); !folder.isEmpty()) open_folder(folder);
}

void DesktopModStore::openModsFolder() {
    if (!QDir().mkpath(modsDir()) || !open_folder(modsDir())) finish("Could not open the mods folder");
}

void DesktopModStore::openModFolder(const QString &modId) {
    const auto entry = installed(modId);
    if (entry.isEmpty()) finishMissing(modId);
    else if (!open_folder(entry["dir"].toString())) finish("Could not open the folder for " + modId);
}
