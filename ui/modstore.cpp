#include "modstore.h"
#include "nandstore.h"
#include "../runtime/mods.h"
#include "../runtime/platform.h"
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDirIterator>
#include <QFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QTemporaryDir>
#include <QUrl>
#include <algorithm>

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

const QString built_key = "mods/built";

QString codeHash(const mods::Mod &mod) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const auto &path : mod.patches) {
        QFile file(QString::fromStdString(path));
        if (file.open(QIODevice::ReadOnly)) hash.addData(QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256));
    }
    for (const uint32_t hook : mod.code_hooks) hash.addData(QByteArray::number(hook) + ' ');
    return hash.result().toHex();
}

// What a plugin in `dir` can run or load: every file but the manifest, or empty if one cannot be read.
QString nativeHash(const mods::Mod &mod, const QString &dir) {
    QStringList paths;
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext()) paths << QDir(dir).relativeFilePath(it.next());
    paths.removeAll("mod.toml");
    paths.removeAll("mod.toml.previous");
    paths.sort();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const auto add = [&](const QString &text) { hash.addData(text.toUtf8() + '\0'); };
    add(QDir(QString::fromStdString(mod.dir)).relativeFilePath(QString::fromStdString(mod.plugin_path)));
    for (const QString &path : paths) {
        QFile file(dir + "/" + path);
        QCryptographicHash content(QCryptographicHash::Sha256);
        if (!file.open(QIODevice::ReadOnly) || !content.addData(&file)) return {};
        add(path);
        add(content.result().toHex());
    }
    return hash.result().toHex();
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
    QStringList programs;
    for (const auto &program : mod.programs) programs << QString::fromStdString(program);
    return {{"id", QString::fromStdString(mod.id)}, {"name", QString::fromStdString(mod.name)},
            {"package", QString::fromStdString(mod.package)}, {"version", QString::fromStdString(mod.version)},
            {"programs", programs}, {"dir", QString::fromStdString(mod.dir)}, {"enabled", mod.enabled}, {"priority", mod.priority},
            {"refreshHz", int(mod.refresh_hz)}, {"titleIds", titleIds(mod)}, {"contentFiles", files},
            {"dataPatchCount", data}, {"codePatchCount", patches}, {"codeHookCount", hooks},
            {"hasPlugin", !mod.plugin_path.empty()},
            {"pluginHash", mod.plugin_path.empty() ? QString() : nativeHash(mod, QString::fromStdString(mod.dir))}, {"requiresRebuild", patches > 0 || hooks > 0},
            {"codeHash", patches > 0 || hooks > 0 ? codeHash(mod) : QString()},
            {"summary", changes.isEmpty() ? QString("No runtime or code changes") : changes.join(", ")}};
}
} // namespace

ModStore::ModStore(QObject *parent) : QObject(parent) { refresh(); }

void ModStore::refresh() {
    read();
    emit changed();
}

void ModStore::read() {
    built.clear();
    QSettings saved("cafe", "cafe");
    saved.beginGroup(built_key);
    for (const auto &id : saved.childKeys()) built[id] = saved.value(id).toString();
    root = QString::fromStdString(mods::default_mods_dir(NandStore::location().toStdString()));
    entries.clear();
    problems.clear();
    std::vector<std::string> warnings;
    for (const auto &mod : mods::discover_all_mods(root.toStdString(), &warnings)) {
        entries << inspect(mod);
        if (mod.title_ids.empty()) warnings.push_back(mod.dir + "/mod.toml: no title_ids, so it applies to no game");
    }
    for (const auto &warning : warnings) problems << QString::fromStdString(warning);
}

void ModStore::clearStatus() {
    if (outcome.isEmpty()) return;
    outcome.clear();
    emit changed();
}

QVariantList ModStore::modsForTitle(const QString &titleId) const {
    QVariantList result;
    const QString program = titleId.isEmpty() ? QString() : NandStore::programHash(titleId);
    for (auto entry : entries) {
        if (!titleId.isEmpty() && !entry["titleIds"].toStringList().contains(titleId, Qt::CaseInsensitive)) continue;
        const auto programs = entry["programs"].toStringList();
        entry["otherVersion"] = !program.isEmpty() && !programs.isEmpty() && !programs.contains(program);
        result << entry;
    }
    return result;
}

int ModStore::titleModCount(const QString &titleId) const { return modsForTitle(titleId).size(); }

int ModStore::titleEnabledModCount(const QString &titleId) const {
    int count = 0;
    for (const auto &entry : modsForTitle(titleId))
        if (entry.toMap()["enabled"].toBool()) ++count;
    return count;
}

bool ModStore::titleNeedsRebuild(const QString &titleId) const {
    const auto last = built.constFind(titleId.toLower());
    return last != built.cend() && *last != codeMods(titleId);
}

QStringList ModStore::titlesNeedingRebuild() const {
    QStringList ids = built.keys();
    ids.removeIf([this](const QString &id) { return !titleNeedsRebuild(id); });
    return ids;
}

void ModStore::clearRebuildNeeded(const QString &titleId) {
    const QString id = titleId.toLower();
    if (id.isEmpty()) built.clear();
    else built.remove(id);
    QSettings("cafe", "cafe").remove(id.isEmpty() ? built_key : built_key + "/" + id);
    emit changed();
}

QString ModStore::codeMods(const QString &titleId) const {
    QStringList hashes;
    for (const auto &item : modsForTitle(titleId))
        if (const auto entry = item.toMap(); entry["enabled"].toBool() && entry["requiresRebuild"].toBool() && !entry["otherVersion"].toBool())
            hashes << entry["codeHash"].toString();
    return hashes.join(' ');
}

void ModStore::keepBuilt(const QStringList &titleIds) {
    read(); // Another open Cafe can have changed mods or built the title.
    QSettings saved("cafe", "cafe");
    for (const auto &id : titleIds) {
        if (built.contains(id)) continue;
        built[id] = codeMods(id);
        saved.setValue(built_key + "/" + id, built[id]);
    }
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

bool ModStore::finishMissing(const QString &id) {
    for (const auto &entry : entries)
        if (entry["id"] == id && QFileInfo(entry["dir"].toString()).isSymLink())
            return finish(entry["name"].toString() + " is a link to a folder outside the mods folder. Change it there.");
    return finish("Could not find an installed mod named " + id);
}

namespace {
// The line without its comment. As in the runtime's reader, a # in quotes starts none.
QByteArray uncommented(const QByteArray &line) {
    char quote = 0;
    for (qsizetype i = 0; i < line.size(); ++i) {
        if (quote) {
            if (line[i] == quote) quote = 0;
        } else if (line[i] == '"' || line[i] == '\'') quote = line[i];
        else if (line[i] == '#') return line.first(i);
    }
    return line;
}

// Turns a mod on or off in its manifest. Returns what went wrong, or nothing.
QString writeEnabled(const QString &path, bool enabled) {
    QFile input(path);
    if (!regular(path) || !input.open(QIODevice::ReadOnly)) return "Could not read " + path;
    const QByteArray bytes = input.readAll();
    if (input.error() != QFile::NoError) return input.errorString();
    input.close();

    // Replace just the boolean token so comments, indentation and line endings survive.
    auto lines = bytes.split('\n');
    const QByteArray value = enabled ? "true" : "false";
    int header = -1;
    bool inMod = false, found = false;
    for (int i = 0; i < lines.size(); ++i) {
        auto &line = lines[i];
        const auto text = uncommented(line).trimmed();
        if (text.startsWith('[') && text.endsWith(']')) {
            inMod = text.mid(1, text.size() - 2).trimmed() == "mod";
            if (inMod) header = i;
        } else if (inMod && text.contains('=') && text.left(text.indexOf('=')).trimmed() == "enabled") {
            const auto old = text.mid(text.indexOf('=') + 1).trimmed();
            if (old != "true" && old != "false") return "Invalid enabled value in " + path;
            line.replace(line.indexOf(old, line.indexOf('=') + 1), old.size(), value);
            found = true;
        }
    }
    if (header < 0) return "Missing [mod] section in " + path;
    if (!found) lines.insert(header + 1, "enabled = " + value + (lines[header].endsWith('\r') ? "\r" : ""));
    QSaveFile output(path);
    const QByteArray updated = lines.join('\n');
    if (!output.open(QIODevice::WriteOnly) || output.write(updated) != updated.size() || !output.commit())
        return "Could not save " + path + ": " + output.errorString();
    // The runtime's reader decides.
    mods::Mod mod;
    std::string error;
    if (!mods::parse_manifest(path.toStdString(), QFileInfo(path).path().toStdString(), mod, error) || mod.enabled != enabled)
        return QString("Could not turn the mod ") + (enabled ? "on" : "off") + ". Check the sections of " + path;
    return {};
}

// Keeps the replaced manifest beside a new one that differs, because it can hold the user's settings.
bool keepManifest(const QString &old, const QString &staged) {
    const auto read = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    const QString previous = "/mod.toml.previous";
    const QString source = read(old + "/mod.toml") != read(staged + "/mod.toml") ? old + "/mod.toml" : old + previous;
    if (!QFileInfo::exists(source)) return true;
    QFile::remove(staged + previous);
    return QFile::copy(source, staged + previous);
}
} // namespace

bool ModStore::setEnabled(const QString &modId, bool enabled, const QString &agreedPlugin) {
    read(); // Another open Cafe can have replaced the mod.
    const auto entry = installed(modId);
    if (entry.isEmpty()) return finishMissing(modId);
    if (enabled && entry["hasPlugin"].toBool() && entry["pluginHash"].toString().isEmpty())
        return finish("Could not read every file of " + entry["name"].toString());
    if (enabled && entry["hasPlugin"].toBool() && entry["pluginHash"] != agreedPlugin)
        return finish(entry["name"].toString() + " contains native code that you have not agreed to. Turn it on again to decide");
    if (entry["requiresRebuild"].toBool()) keepBuilt(entry["titleIds"].toStringList());
    const QString problem = writeEnabled(entry["dir"].toString() + "/mod.toml", enabled);
    if (!problem.isEmpty()) return finish(problem);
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

// Whether a patch file uses one of these variables without giving it a value itself.
bool needsPreset(const QString &path, const QStringList &presets) {
    static const QRegularExpression variable(R"(\$[A-Za-z_]\w*)"), definition(R"(^\s*(\$[A-Za-z_]\w*)\s*=)"), comment("[#;].*");
    QFile file(path);
    if (presets.isEmpty() || !file.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
    QSet<QString> used, defined;
    for (QString line : QString::fromUtf8(file.readAll()).split('\n')) {
        line.remove(comment);
        if (const auto match = definition.match(line); match.hasMatch()) {
            defined << match.captured(1);
            line.remove(0, match.capturedEnd());
        }
        for (const auto &match : variable.globalMatch(line)) used << match.captured();
    }
    return std::ranges::any_of(presets, [&](const QString &name) { return used.contains(name) && !defined.contains(name); });
}

QString importPack(const QString &source, const QString &destination, const QString &fallback, bool &hasPresetVars) {
    QFile rules(source + "/rules.txt");
    if (!rules.open(QIODevice::ReadOnly | QIODevice::Text)) return rules.errorString();
    QString name, titles;
    QStringList presets;
    bool definition = false, firstLine = true;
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
        if (key.startsWith('$')) presets << key.section(':', 0, 0).trimmed();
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
        if (needsPreset(source + "/" + patch, presets))
            return "This pack's code patches need the presets in its rules.txt, which Cafe does not support yet";
        if (!QFile::copy(source + "/" + patch, destination + "/" + patch)) return "Could not copy " + patch;
    }

    hasPresetVars = !presets.isEmpty();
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
    if (native && mod.title_ids.empty()) return finish("This mod's mod.toml does not say which game it is for (title_ids)");

    read(); // Another open Cafe can have changed the mods.
    if (root.isEmpty() || !QDir().mkpath(root)) return finish("Could not create the mods folder");
    const QString parent = QFileInfo(root).canonicalFilePath();
    const QString relative = QDir(source).relativeFilePath(parent);
    if (parent.isEmpty() ||
        (QDir::isRelativePath(relative) && relative != ".." && !relative.startsWith("../") && !relative.startsWith("..\\")))
        return finish("The mods folder cannot be inside the source folder");
    // A mod with an ID takes the place of the installed one.
    const QString package = QString::fromStdString(mod.package);
    QVariantMap old;
    for (const auto &entry : entries) {
        if (package.isEmpty() || entry["package"] != package) continue;
        if (!old.isEmpty()) return finish("Two copies of " + entry["name"].toString() + " are installed. Remove one first");
        old = installed(entry["id"].toString());
        if (old.isEmpty()) return finishMissing(entry["id"].toString());
    }
    QString slug = !package.isEmpty() ? package : QFileInfo(source).fileName().replace(QRegularExpression("[^a-zA-Z0-9_-]+"), "-");
    if (slug.isEmpty() || slug == "-") slug = "mod";
    const QString base = parent + "/" + slug;
    QString destination = old.isEmpty() ? base : old.value("dir").toString();
    for (int n = 2; old.isEmpty() && (QFileInfo::exists(destination) || QFileInfo(destination).isSymLink()); ++n)
        destination = base + "-" + QString::number(n);

    QTemporaryDir staging(parent + "/.import-XXXXXX");
    if (!staging.isValid()) return finish(staging.errorString());
    const QString staged = staging.path() + "/mod";
    if (!QDir().mkdir(staged)) return finish("Could not create the mod folder");
    bool hasPresetVars = false;
    if (native) {
        if (!copyTree(source, staged)) return finish("Could not copy the mod folder");
        QFile::remove(staged + "/mod.toml.previous"); // Only Cafe makes one, and nativeHash leaves it out.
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
        if (QFileInfo(QString::fromStdString(mod.plugin_path)).fileName().startsWith("mod.toml", Qt::CaseInsensitive))
            return finish("A mod's plugin cannot be its mod.toml");
    }
    // Native code that is new here stays off until the user turns it on.
    const bool wanted = old.isEmpty() ? mod.enabled : old.value("enabled").toBool();
    const QString native_hash = mod.plugin_path.empty() ? QString() : nativeHash(mod, staged);
    const bool held = wanted && !mod.plugin_path.empty() &&
                      (native_hash.isEmpty() || old.value("pluginHash").toString() != native_hash);
    if (mod.enabled != (wanted && !held))
        if (const QString problem = writeEnabled(staged + "/mod.toml", wanted && !held); !problem.isEmpty()) return finish(problem);
    if (!old.isEmpty() && !keepManifest(old.value("dir").toString(), staged)) return finish("Could not keep the old mod.toml");
    if (!mods::parse_manifest((staged + "/mod.toml").toStdString(), destination.toStdString(), mod, error))
        return finish("Invalid mod.toml: " + QString::fromStdString(error));
    if ((mod.enabled && !(mod.patches.empty() && mod.code_hooks.empty())) ||
        (old.value("enabled").toBool() && old.value("requiresRebuild").toBool()))
        keepBuilt(titleIds(mod) + old.value("titleIds").toStringList());
    // Without a swap in one step, the old one is out of its place for a moment.
    const QString replaced = staging.path() + "/old";
    const bool swapped = !old.isEmpty() && NandStore::exchange(staged, destination);
    if (!old.isEmpty() && !swapped && !NandStore::move(destination, replaced))
        return finish("Could not replace " + old.value("name").toString());
    if (!swapped && !NandStore::move(staged, destination)) {
        if (!old.isEmpty() && !NandStore::move(replaced, destination)) {
            staging.setAutoRemove(false);
            return finish("Could not install the mod. The old one is in " + replaced);
        }
        return finish("Could not install the mod in " + destination);
    }
    last_imported = QFileInfo(destination).fileName();
    const QString name = QString::fromStdString(mod.name);
    const QString off = held ? ". It contains native code, so it is off until you turn it on" : "";
    if (!old.isEmpty()) {
        QStringList text{"Replaced", name, old.value("version").toString(), "with", QString::fromStdString(mod.version)};
        if (mod.version.empty()) text.last() = "another copy";
        text.removeAll(QString());
        const bool kept = QFileInfo::exists(destination + "/mod.toml.previous");
        return finish(text.join(' ') + (kept ? ". The old mod.toml is now mod.toml.previous" : "") + off, true);
    }
    return finish("Imported " + name + (hasPresetVars ? " (rules.txt preset variables are not imported yet)" : "") + off, true);
}

bool ModStore::removeMod(const QString &modId) {
    const auto entry = installed(modId);
    if (entry.isEmpty()) return finishMissing(modId);
    if (entry["enabled"].toBool() && entry["requiresRebuild"].toBool()) keepBuilt(entry["titleIds"].toStringList());
    if (!QDir(entry["dir"].toString()).removeRecursively()) {
        refresh();
        return finish("Could not remove " + modId);
    }
    return finish("Removed " + entry["name"].toString(), true);
}

void ModStore::openModsFolder() {
    if (!QDir().mkpath(root) || !QDesktopServices::openUrl(QUrl::fromLocalFile(root)))
        finish("Could not open the mods folder");
}

void ModStore::openModFolder(const QString &modId) {
    const auto entry = installed(modId);
    if (entry.isEmpty()) finishMissing(modId);
    else if (!QDesktopServices::openUrl(QUrl::fromLocalFile(entry["dir"].toString())))
        finish("Could not open the folder for " + modId);
}
