#pragma once
#include <QHash>
#include <QNetworkAccessManager>
#include <QObject>
#include <QQmlEngine>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>
#include <memory>

class QNetworkReply;

// The catalog of mods on the internet. Nothing connects until load() is called.
class ModCatalog : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool loading READ loading NOTIFY changed)
    Q_PROPERTY(bool loaded READ loaded NOTIFY changed)
    // Why the last attempt to load the list failed, until one succeeds. An earlier list stays.
    Q_PROPERTY(QString loadError READ loadError NOTIFY changed)
    // The mods in the list that break a rule, which are not shown.
    Q_PROPERTY(int skipped READ skipped NOTIFY changed)
    // Why the last download failed, and which mod it was.
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QString failedId READ failedId NOTIFY changed)
    // The mod that is being downloaded, if one is.
    Q_PROPERTY(QString installing READ installing NOTIFY changed)
    Q_PROPERTY(double received READ received NOTIFY progressed)
    Q_PROPERTY(double total READ total NOTIFY changed)

public:
    explicit ModCatalog(QObject *parent = nullptr);
    ~ModCatalog() override;
    bool loading() const { return index_reply != nullptr; }
    bool loaded() const { return have_index; }
    QString loadError() const { return load_problem; }
    int skipped() const { return left_out; }
    QString error() const { return problem; }
    QString failedId() const { return failed_id; }
    QString installing() const { return current; }
    double received() const { return done; }
    double total() const { return size; }

    Q_INVOKABLE void load();
    // The mods for a title. One with otherVersion or needsCafe does not work here.
    Q_INVOKABLE QVariantList modsForTitle(const QString &titleId) const;
    // Downloads a mod to a hidden folder in `modsDir`, then emits downloaded.
    Q_INVOKABLE void install(const QString &id, const QString &modsDir);
    Q_INVOKABLE void cancel();

    // Where the index is, and the folder that has a folder for each commit.
    void setSource(const QUrl &index, const QString &files);

signals:
    void changed();
    void progressed();
    // `folder` holds the checked mod until the signal returns.
    void downloaded(const QString &folder, const QString &id);
    void failed(const QString &message, const QString &id);

private:
    struct File {
        QString path, sha256;
        qint64 size;
    };
    struct Entry {
        QVariantMap shown;
        QList<File> files;
        qint64 size = 0;
    };
    static bool parse(const QJsonObject &mod, Entry &entry);
    QString readIndex(const QByteArray &data);
    QNetworkReply *get(const QUrl &url);
    void next();
    void finishFile(QNetworkReply *reply, const File &file, const QByteArray &hash, bool written);
    void finishDownload();
    void stop(const QString &message);
    void dropReplies();

    QNetworkAccessManager network;
    QUrl index_url;
    QString files_url, commit, load_problem, problem, failed_id, current;
    QList<Entry> mods;
    QNetworkReply *index_reply = nullptr;
    QList<QNetworkReply *> replies;
    std::unique_ptr<QTemporaryDir> staging;
    QList<File> waiting;
    qint64 done = 0, size = 0;
    int left_out = 0;
    bool have_index = false;
};
