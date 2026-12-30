#include "modcatalog.h"
#include "../runtime/mods.h"
#include "nandstore.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QVersionNumber>
#include <algorithm>

namespace {
const char catalog_index[] = "https://raw.githubusercontent.com/sunryze-git/rpxrecomp-mods/index/index.json";
const char catalog_files[] = "https://raw.githubusercontent.com/sunryze-git/rpxrecomp-mods/";
constexpr int index_format = 1;
constexpr qint64 max_index = 20'000'000;
// The catalog's own limits for a mod.
constexpr qint64 max_bytes = 100'000'000;
constexpr int max_files = 2'000;
constexpr int parallel = 6;
constexpr int timeout_ms = 30'000;

bool matches(const QString &text, const char *pattern) {
    return QRegularExpression(QRegularExpression::anchoredPattern(QLatin1String(pattern))).match(text).hasMatch();
}

// A path that stays in its folder on every system.
bool safePath(const QString &path) {
    static const QRegularExpression bad(R"([\x00-\x1f\x7f<>:"|?*\\])");
    if (path.contains(bad)) return false;
    // Windows gives these names to devices.
    static const QRegularExpression device("^(con|prn|aux|nul|com[0-9]|lpt[0-9])(\\.|$)",
                                           QRegularExpression::CaseInsensitiveOption);
    return std::ranges::all_of(path.split('/'), [](const QString &part) {
        return !part.isEmpty() && !part.endsWith('.') && !part.endsWith(' ') && !part.contains(device);
    });
}

QStringList texts(const QJsonValue &value) {
    QStringList list;
    for (const auto &item : value.toArray()) list << item.toString();
    return list;
}

// Whether this Cafe is older. A build between releases does not say, and then no mod is held back.
bool olderThan(const QString &needed) {
    static const QRegularExpression release("^v?([0-9]+\\.[0-9]+\\.[0-9]+)");
    const auto own = release.match(QCoreApplication::applicationVersion());
    return own.hasMatch() && QVersionNumber::fromString(own.captured(1)) < QVersionNumber::fromString(needed);
}

QString failure(const QNetworkReply *reply) {
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    qWarning("mods: %s: %s", qPrintable(reply->url().toString()),
             qPrintable(status ? QString("status %1").arg(status) : reply->errorString()));
    if (status == 429) return "The server is busy. Try again in a few minutes";
    if (status && status != 200) return "The mods are not available right now. Try again later";
    return "Check your internet connection";
}
} // namespace

ModCatalog::ModCatalog(QObject *parent) : QObject(parent), index_url(catalog_index), files_url(catalog_files) {}

ModCatalog::~ModCatalog() {
    // Ending a request emits its signals, which must not reach a half destroyed object.
    if (index_reply) index_reply->disconnect(this);
    dropReplies();
}

void ModCatalog::setSource(const QUrl &index, const QString &files) {
    index_url = index;
    files_url = files;
}

QNetworkReply *ModCatalog::get(const QUrl &url) {
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setHeader(QNetworkRequest::UserAgentHeader, "Cafe");
    // Qt refuses to unpack more than 10 MB. As sent, the limits here count the real bytes.
    request.setRawHeader("Accept-Encoding", "identity");
    request.setTransferTimeout(timeout_ms);
    return network.get(request);
}

void ModCatalog::load() {
    if (index_reply || !current.isEmpty()) return;
    problem.clear();
    failed_id.clear();
    index_reply = get(index_url);
    connect(index_reply, &QNetworkReply::readyRead, this, [this] {
        const bool too_large = index_reply->bytesAvailable() > max_index;
        // The page of an error may never end.
        if (!too_large && index_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200) return;
        index_reply->setProperty("tooLarge", too_large);
        index_reply->abort();
    });
    connect(index_reply, &QNetworkReply::finished, this, [this] {
        QNetworkReply *reply = std::exchange(index_reply, nullptr);
        reply->deleteLater();
        const bool ok = reply->error() == QNetworkReply::NoError &&
                        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
        load_problem = ok                                     ? readIndex(reply->readAll())
                       : reply->property("tooLarge").toBool() ? "The list is too large"
                                                              : failure(reply);
        emit changed();
    });
    emit changed();
}

QString ModCatalog::readIndex(const QByteArray &data) {
    const QJsonObject index = QJsonDocument::fromJson(data).object();
    if (index["format"].isDouble() && index["format"].toInt() != index_format)
        return "The list needs a newer version of Cafe";
    const QString from = index["commit"].toString();
    if (index["format"].toInt() != index_format || !index["mods"].isArray() || !matches(from, "[0-9a-f]{40}"))
        return "The list is damaged. Try again later";
    QList<Entry> read;
    QSet<QString> ids;
    for (const auto &mod : index["mods"].toArray()) {
        Entry entry;
        if (!parse(mod.toObject(), entry) || ids.contains(entry.shown["id"].toString())) continue;
        ids << entry.shown["id"].toString();
        read << entry;
    }
    left_out = index["mods"].toArray().size() - read.size();
    mods = read;
    commit = from;
    have_index = true;
    return {};
}

bool ModCatalog::parse(const QJsonObject &mod, Entry &entry) {
    const QString id = mod["id"].toString(), version = mod["version"].toString(), source = mod["source"].toString();
    if (!matches(id, "[a-z0-9][a-z0-9-]{0,63}") || !matches(version, "(0|[1-9][0-9]{0,8})(\\.(0|[1-9][0-9]{0,8})){2}"))
        return false;
    const QStringList titles = texts(mod["title_ids"]);
    if (!std::ranges::all_of(titles, [](const QString &title) { return matches(title, "[0-9a-f]{16}"); })) return false;
    QSet<QString> paths;
    bool has_manifest = false;
    for (const auto &value : mod["files"].toArray()) {
        const QJsonObject item = value.toObject();
        const File file{item["path"].toString(), item["sha256"].toString(), item["size"].toInteger(-1)};
        if (!safePath(file.path) || !matches(file.sha256, "[0-9a-f]{64}") || file.size < 0 || file.size > max_bytes)
            return false;
        paths << file.path.toCaseFolded();
        has_manifest |= file.path == "mod.toml";
        entry.size += file.size;
        entry.files << file;
        if (entry.files.size() > max_files || entry.size > max_bytes) return false;
    }
    if (paths.size() != entry.files.size() || !has_manifest) return false;
    entry.shown = {{"id", id},
                   {"version", version},
                   {"name", mod["name"].toString()},
                   {"author", mod["author"].toString()},
                   {"license", mod["license"].toString()},
                   {"summary", mod["summary"].toString()},
                   {"source", source.startsWith("https://") ? source : QString()},
                   {"changes", texts(mod["changes"])},
                   {"titleIds", titles},
                   {"programs", texts(mod["programs"])},
                   {"minCafe", mod["min_cafe"].toString()},
                   {"size", double(entry.size)},
                   {"files", int(entry.files.size())}};
    return true;
}

QVariantList ModCatalog::modsForTitle(const QString &titleId) const {
    QVariantList result;
    const QString program = NandStore::programHash(titleId);
    for (const auto &mod : mods) {
        if (!mod.shown["titleIds"].toStringList().contains(titleId, Qt::CaseInsensitive)) continue;
        QVariantMap shown = mod.shown;
        const auto programs = shown["programs"].toStringList();
        shown["otherVersion"] = !program.isEmpty() && !programs.isEmpty() && !programs.contains(program);
        shown["needsCafe"] = olderThan(shown["minCafe"].toString());
        result << shown;
    }
    return result;
}

void ModCatalog::install(const QString &id, const QString &modsDir) {
    const auto mod = std::ranges::find_if(mods, [&](const Entry &entry) { return entry.shown["id"] == id; });
    if (!current.isEmpty() || index_reply || mod == mods.end()) return;
    problem.clear();
    failed_id.clear();
    current = id;
    waiting = mod->files;
    size = mod->size;
    done = 0;
    QDir().mkpath(modsDir);
    staging = std::make_unique<QTemporaryDir>(modsDir + "/.download-XXXXXX");
    if (!staging->isValid()) return stop("Could not create a folder in " + modsDir);
    next();
    emit changed();
}

void ModCatalog::next() {
    while (!waiting.isEmpty() && replies.size() < parallel) {
        const File file = waiting.takeFirst();
        const QString path = staging->filePath("mod/" + file.path);
        auto *out = new QFile(path);
        if (!QDir().mkpath(QFileInfo(path).path()) || !out->open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            delete out;
            return stop("Could not save " + file.path);
        }
        QUrl url(files_url + commit + "/mods/" + current + "/");
        url.setPath(url.path() + file.path);
        QNetworkReply *reply = get(url);
        out->setParent(reply);
        replies << reply;
        auto hash = std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
        const auto save = [this, reply, out, hash, file] {
            // The page of an error may never end.
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) return stop(failure(reply));
            const QByteArray data = reply->readAll();
            if (data.size() > file.size - out->size())
                return stop(file.path + " is not the file that the list describes. Try again later");
            hash->addData(data);
            if (out->write(data) != data.size()) return stop("Could not save " + file.path + ". Is the disk full?");
            done += data.size();
            emit progressed();
        };
        connect(reply, &QNetworkReply::readyRead, this, save);
        connect(reply, &QNetworkReply::finished, this, [this, reply, out, hash, file] {
            replies.removeOne(reply);
            reply->deleteLater();
            const bool written = out->flush();
            out->close();
            finishFile(reply, file, hash->result().toHex(), written);
        });
    }
    if (waiting.isEmpty() && replies.isEmpty()) finishDownload();
}

void ModCatalog::finishFile(QNetworkReply *reply, const File &file, const QByteArray &hash, bool written) {
    if (reply->error() != QNetworkReply::NoError ||
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
        return stop(failure(reply));
    if (!written) return stop("Could not save " + file.path + ". Is the disk full?");
    if (hash != file.sha256.toLatin1() || QFileInfo(staging->filePath("mod/" + file.path)).size() != file.size)
        return stop(file.path + " is not the file that the list describes. Try again later");
    next();
}

void ModCatalog::finishDownload() {
    const QString folder = staging->filePath("mod");
    const auto entry = std::ranges::find_if(mods, [&](const Entry &mod) { return mod.shown["id"] == current; });
    mods::Mod mod;
    std::string error;
    QStringList titles;
    if (mods::parse_manifest((folder + "/mod.toml").toStdString(), folder.toStdString(), mod, error))
        for (const auto title : mod.title_ids) titles << QString::number(title, 16).rightJustified(16, '0');
    // The list says what the person agreed to install.
    if (titles.isEmpty() || titles != entry->shown["titleIds"].toStringList() ||
        QString::fromStdString(mod.package) != current ||
        QString::fromStdString(mod.version) != entry->shown["version"].toString())
        return stop("The mod is not the one that the list describes. Try again later");
    if (!mod.plugin_path.empty() || !mod.code_hooks.empty())
        return stop("The mod contains native code, which the catalog does not allow");
    const auto kept = std::move(staging);
    const QString id = current;
    emit downloaded(folder, id);
    // The receiver may have cancelled, and started the next one.
    if (!staging && !current.isEmpty()) stop({});
}

void ModCatalog::cancel() {
    if (!current.isEmpty()) stop({});
}

void ModCatalog::dropReplies() {
    for (QNetworkReply *reply : std::exchange(replies, {})) {
        reply->disconnect(this);
        reply->abort();
        // Windows does not remove a file that is still open.
        for (QFile *file : reply->findChildren<QFile *>()) file->close();
        reply->deleteLater();
    }
}

void ModCatalog::stop(const QString &message) {
    dropReplies();
    waiting.clear();
    staging.reset();
    const QString id = std::exchange(current, {});
    problem = message;
    failed_id = message.isEmpty() ? QString() : id;
    emit changed();
    if (!message.isEmpty()) emit failed(message, id);
}
