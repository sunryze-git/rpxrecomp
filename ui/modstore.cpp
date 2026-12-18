#include "modstore.h"
#include "nandstore.h"
#include "../runtime/mods.h"
#include "../runtime/platform.h"
#include <QDesktopServices>
#include <QDirIterator>
#include <QFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QUrl>

namespace {
QString localPath(const QString &location) {
    const QUrl url(location);
    return url.isLocalFile() ? url.toLocalFile() : location;
}

bool regular(const QString &path) {
    const QFileInfo file(path);
    return !file.isSymLink() && file.isFile();
}

QStringList titleIds(const mods::Mod &mod) {
    QStringList ids;
    for (auto id : mod.title_ids) ids << QString::number(id, 16).rightJustified(16, '0');
    return ids;
}

QVariantMap inspect(const mods::Mod &mod) {
    int files = 0;
    if (!mod.content_dir.empty() && !QFileInfo(QString::fromStdString(mod.content_dir)).isSymLink()) {
        QDirIterator it(QString::fromStdString(mod.content_dir), QDir::Files | QDir::Hidden | QDir::NoSymLinks,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            ++files;
        }
    }
    const int data = mod.data_patches.size(), patches = mod.patches.size(), hooks = mod.code_hooks.size();
    QStringList changes;
    if (mod.refresh_hz) changes << QString::number(mod.refresh_hz) + " Hz";
    if (files) changes << QString::number(files) + (files == 1 ? " content file" : " content files");
    if (data) changes << QString::number(data) + (data == 1 ? " data patch" : " data patches");
    if (patches) changes << QString::number(patches) + (patches == 1 ? " code patch" : " code patches");
    if (hooks) changes << QString::number(hooks) + (hooks == 1 ? " code hook" : " code hooks");
    if (!mod.plugin_path.empty()) changes << "plugin";
    return {{"id", QString::fromStdString(mod.id)}, {"name", QString::fromStdString(mod.name)},
            {"dir", QString::fromStdString(mod.dir)}, {"enabled", mod.enabled}, {"priority", mod.priority},
            {"refreshHz", int(mod.refresh_hz)}, {"titleIds", titleIds(mod)}, {"contentFiles", files},
            {"dataPatchCount", data}, {"codePatchCount", patches}, {"codeHookCount", hooks},
            {"hasPlugin", !mod.plugin_path.empty()}, {"requiresRebuild", patches > 0 || hooks > 0},
            {"summary", changes.isEmpty() ? QString("No runtime or code changes") : changes.join(", ")}};
}
} // namespace

ModStore::ModStore(QObject *parent) : QObject(parent) { refresh(); }

void ModStore::refresh() {
    root = QString::fromStdString(mods::default_mods_dir(NandStore::location().toStdString()));
    entries.clear();
    problems.clear();
    std::vector<std::string> warnings;
    for (const auto &mod : mods::discover_all_mods(root.toStdString(), &warnings)) entries << inspect(mod);
    for (const auto &warning : warnings) problems << QString::fromStdString(warning);
    emit changed();
}

QVariantList ModStore::modsForTitle(const QString &titleId) const {
    QVariantList result;
    for (const auto &entry : entries)
        if (titleId.isEmpty() || entry["titleIds"].toStringList().contains(titleId, Qt::CaseInsensitive))
            result << entry;
    return result;
}

int ModStore::titleModCount(const QString &titleId) const { return modsForTitle(titleId).size(); }

int ModStore::titleEnabledModCount(const QString &titleId) const {
    int count = 0;
    for (const auto &entry : modsForTitle(titleId))
        if (entry.toMap()["enabled"].toBool()) ++count;
    return count;
}

bool ModStore::titleNeedsRebuild(const QString &titleId) const { return pending.contains(titleId.toLower()); }

QStringList ModStore::titlesNeedingRebuild() const {
    QStringList ids = pending.values();
    ids.sort();
    return ids;
}

void ModStore::clearRebuildNeeded(const QString &titleId) {
    if (titleId.isEmpty()) pending.clear();
    else pending.remove(titleId.toLower());
    emit changed();
}

void ModStore::markRebuild(const QVariantMap &entry) {
    if (entry["requiresRebuild"].toBool())
        for (const auto &id : entry["titleIds"].toStringList()) pending.insert(id);
}

QVariantMap ModStore::installed(const QString &id) const {
    for (const auto &entry : entries) {
        if (entry["id"] != id) continue;
        const QFileInfo dir(entry["dir"].toString());
        if (dir.isDir() && !dir.isSymLink() && dir.canonicalPath() == QFileInfo(root).canonicalFilePath())
            return entry;
    }
    return {};
}

bool ModStore::finish(const QString &message, bool ok) {
    outcome = message;
    success = ok;
    if (ok) refresh();
    else emit changed();
    return ok;
}

bool ModStore::setEnabled(const QString &modId, bool enabled) {
    const auto entry = installed(modId);
    if (entry.isEmpty()) return finish("Could not find an installed mod named " + modId);
    const QString path = entry["dir"].toString() + "/mod.toml";
    QFile input(path);
    if (!regular(path) || !input.open(QIODevice::ReadOnly)) return finish("Could not read " + path);
    const QByteArray bytes = input.readAll();
    if (input.error() != QFile::NoError) return finish(input.errorString());
    input.close();

    // Replace just the boolean token so comments, indentation and line endings survive.
    auto lines = bytes.split('\n');
    const QByteArray value = enabled ? "true" : "false";
    int header = -1;
    bool inMod = false, found = false;
    for (int i = 0; i < lines.size(); ++i) {
        auto &line = lines[i];
        const auto text = line.first(line.indexOf('#') < 0 ? line.size() : line.indexOf('#')).trimmed();
        if (text.startsWith('[') && text.endsWith(']')) {
            inMod = text.mid(1, text.size() - 2).trimmed() == "mod";
            if (inMod) header = i;
        } else if (inMod && text.contains('=') && text.left(text.indexOf('=')).trimmed() == "enabled") {
            const auto old = text.mid(text.indexOf('=') + 1).trimmed();
            if (old != "true" && old != "false") return finish("Invalid enabled value in " + path);
            line.replace(line.indexOf(old, line.indexOf('=') + 1), old.size(), value);
            found = true;
        }
    }
    if (header < 0) return finish("Missing [mod] section in " + path);
    if (!found) lines.insert(header + 1, "enabled = " + value + (lines[header].endsWith('\r') ? "\r" : ""));
    QSaveFile output(path);
    const QByteArray updated = lines.join('\n');
    if (!output.open(QIODevice::WriteOnly) || output.write(updated) != updated.size() || !output.commit())
        return finish("Could not save " + path + ": " + output.errorString());
    if (entry["enabled"].toBool() != enabled) markRebuild(entry);
    return finish((enabled ? "Enabled " : "Disabled ") + entry["name"].toString(), true);
}

bool ModStore::isModFolder(const QString &location) const {
    const QString path = localPath(location);
    return QFileInfo(path).isDir() && (regular(path + "/mod.toml") || regular(path + "/rules.txt"));
}

namespace {
bool copyTree(const QString &source, const QString &destination) {
    if (!QDir(source).isReadable() || !QDir().mkpath(destination)) return false;
    const auto files = QDir(source).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoSymLinks | QDir::NoDotAndDotDot);
    for (const auto &file : files) {
        const QString target = destination + "/" + file.fileName();
        if (file.isDir()) {
            if (!copyTree(file.filePath(), target)) return false;
        } else if (file.isFile() && !QFile::copy(file.filePath(), target)) return false;
    }
    return true;
}

QString importPack(const QString &source, const QString &destination, const QString &fallback, bool &hasPresetVars) {
    QFile rules(source + "/rules.txt");
    if (!rules.open(QIODevice::ReadOnly | QIODevice::Text)) return rules.errorString();
    QString name, titles;
    bool definition = false, firstLine = true;
    hasPresetVars = false;
    QTextStream stream(&rules);
    while (!stream.atEnd()) {
        QString raw = stream.readLine();
        if (firstLine) {
            firstLine = false;
            if (raw.startsWith(QChar(0xFEFF))) raw.remove(0, 1);
        }
        const QString line = raw.section('#', 0, 0).trimmed();
        if (line.startsWith('[')) {
            definition = line == "[Definition]";
            continue;
        }
        if (!line.contains('=')) continue;
        const QString key = line.section('=', 0, 0).trimmed(), value = line.section('=', 1).trimmed();
        if (key.startsWith('$')) hasPresetVars = true;
        if (!definition) continue;
        if (key == "name") name = value;
        if (key == "titleIds") titles = value;
    }
    if (name.isEmpty()) name = QFileInfo(source).fileName();
    const QRegularExpression title(R"(^[0-9a-fA-F]{16}\z)");
    QStringList ids;
    for (auto id : titles.split(',')) {
        id = id.trimmed();
        if (id.isEmpty()) continue;
        if (id.startsWith("0x", Qt::CaseInsensitive)) id.remove(0, 2);
        if (!title.match(id).hasMatch()) return "Invalid title ID in rules.txt";
        ids << id.toLower();
    }
    if (ids.isEmpty()) {
        if (!title.match(fallback).hasMatch()) return "Choose a game for this pack or specify titleIds in rules.txt";
        ids << fallback.toLower();
    }

    const QStringList patches = QDir(source).entryList({"patches.txt", "patch_*.asm"}, QDir::Files | QDir::NoSymLinks);
    const QFileInfo content(source + "/content");
    if (content.isDir() && !content.isSymLink()) {
        if (!copyTree(content.filePath(), destination + "/content")) return "Could not copy the pack's content";
    } else if (patches.isEmpty()) return "Shader-only Cemu graphic packs are not supported yet";
    for (const auto &patch : patches) {
        if (patch.contains(QRegularExpression(R"([,"\\\r\n])"))) return "Unsupported patch filename";
        if (!QFile::copy(source + "/" + patch, destination + "/" + patch)) return "Could not copy " + patch;
    }

    // The runtime's manifest reader does not decode TOML string escapes.
    name.replace('"', '\'').replace('\\', '/').replace(QRegularExpression("[[:cntrl:]]"), " ");
    QString manifest = "[mod]\nname = \"" + name + "\"\ntitle_ids = [\"" + ids.join("\", \"") + "\"]\nenabled = true\n";
    if (!patches.isEmpty()) manifest += "patches = [\"" + patches.join("\", \"") + "\"]\n";
    QFile output(destination + "/mod.toml");
    const auto data = manifest.toUtf8();
    if (!output.open(QIODevice::WriteOnly) || output.write(data) != data.size() || !output.flush())
        return "Could not write mod.toml";
    return {};
}
} // namespace

bool ModStore::importMod(const QString &location, const QString &fallbackTitleId) {
    if (!isModFolder(location)) return finish("Choose a mod folder containing mod.toml or rules.txt");
    const QString source = QFileInfo(localPath(location)).canonicalFilePath();
    if (source.isEmpty()) return finish("Could not locate the mod folder");
    const bool native = regular(source + "/mod.toml");
    mods::Mod mod;
    std::string error;
    if (native && !mods::parse_manifest((source + "/mod.toml").toStdString(), source.toStdString(), mod, error))
        return finish("Invalid mod.toml: " + QString::fromStdString(error));

    if (root.isEmpty() || !QDir().mkpath(root)) return finish("Could not create the mods folder");
    const QString parent = QFileInfo(root).canonicalFilePath();
    const QString relative = QDir(source).relativeFilePath(parent);
    if (parent.isEmpty() ||
        (QDir::isRelativePath(relative) && relative != ".." && !relative.startsWith("../") && !relative.startsWith("..\\")))
        return finish("The mods folder cannot be inside the source folder");
    QString slug = QFileInfo(source).fileName().replace(QRegularExpression("[^a-zA-Z0-9_-]+"), "-");
    if (slug.isEmpty() || slug == "-") slug = "mod";
    const QString base = parent + "/" + slug;
    QString destination = base;
    for (int n = 2; QFileInfo::exists(destination) || QFileInfo(destination).isSymLink(); ++n)
        destination = base + "-" + QString::number(n);

    QTemporaryDir staging(parent + "/.import-XXXXXX");
    if (!staging.isValid()) return finish(staging.errorString());
    const QString staged = staging.path() + "/mod";
    if (!QDir().mkdir(staged)) return finish("Could not create the mod folder");
    bool hasPresetVars = false;
    if (native) {
        if (!copyTree(source, staged)) return finish("Could not copy the mod folder");
    } else {
        const auto problem = importPack(source, staged, fallbackTitleId, hasPresetVars);
        if (!problem.isEmpty()) return finish(problem);
    }
    if (!mods::parse_manifest((staged + "/mod.toml").toStdString(), staged.toStdString(), mod, error))
        return finish("Invalid mod.toml: " + QString::fromStdString(error));
    if (native) {
        for (const auto &patch : mod.patches)
            if (!regular(QString::fromStdString(patch)))
                return finish("Mod patch file is missing or a symbolic link");
        if (!mod.plugin_path.empty() && !regular(QString::fromStdString(mod.plugin_path)))
            return finish("Mod plugin file is missing or a symbolic link");
    }
    if (!mods::parse_manifest((staged + "/mod.toml").toStdString(), destination.toStdString(), mod, error))
        return finish("Invalid mod.toml: " + QString::fromStdString(error));
    if (!QDir().rename(staged, destination)) return finish("Could not install the mod in " + destination);
    if (mod.enabled) markRebuild(inspect(mod));
    const QString imported = "Imported " + QString::fromStdString(mod.name);
    return finish(hasPresetVars ? imported + " (rules.txt preset variables are not imported yet)" : imported, true);
}

bool ModStore::removeMod(const QString &modId) {
    const auto entry = installed(modId);
    if (entry.isEmpty()) return finish("Could not find an installed mod named " + modId);
    if (!QDir(entry["dir"].toString()).removeRecursively()) {
        refresh();
        return finish("Could not remove " + modId);
    }
    if (entry["enabled"].toBool()) markRebuild(entry);
    return finish("Removed " + entry["name"].toString(), true);
}

void ModStore::openModsFolder() {
    if (!QDir().mkpath(root) || !QDesktopServices::openUrl(QUrl::fromLocalFile(root)))
        finish("Could not open the mods folder");
}

void ModStore::openModFolder(const QString &modId) {
    const auto entry = installed(modId);
    if (entry.isEmpty() || !QDesktopServices::openUrl(QUrl::fromLocalFile(entry["dir"].toString())))
        finish("Could not open the folder for " + modId);
}
