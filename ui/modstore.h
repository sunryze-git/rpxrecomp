#pragma once
#include <QObject>
#include <QQmlEngine>
#include <QSet>
#include <QVariant>

class ModStore : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString modsDir READ modsDir NOTIFY changed)
    Q_PROPERTY(int count READ count NOTIFY changed)
    Q_PROPERTY(QString status READ status NOTIFY changed)
    Q_PROPERTY(bool succeeded READ succeeded NOTIFY changed)
    Q_PROPERTY(QStringList warnings READ warnings NOTIFY changed)

public:
    explicit ModStore(QObject *parent = nullptr);
    QString modsDir() const { return root; }
    int count() const { return entries.size(); }
    QString status() const { return outcome; }
    bool succeeded() const { return success; }
    QStringList warnings() const { return problems; }

    Q_INVOKABLE void refresh();
    Q_INVOKABLE QVariantList modsForTitle(const QString &titleId) const;
    Q_INVOKABLE int titleModCount(const QString &titleId) const;
    Q_INVOKABLE int titleEnabledModCount(const QString &titleId) const;
    Q_INVOKABLE bool titleNeedsRebuild(const QString &titleId) const;
    Q_INVOKABLE QStringList titlesNeedingRebuild() const;
    Q_INVOKABLE void clearRebuildNeeded(const QString &titleId = {});
    Q_INVOKABLE bool setEnabled(const QString &modId, bool enabled);
    Q_INVOKABLE bool isModFolder(const QString &location) const;
    Q_INVOKABLE bool importMod(const QString &location, const QString &fallbackTitleId = {});
    Q_INVOKABLE bool removeMod(const QString &modId);
    Q_INVOKABLE void openModsFolder();
    Q_INVOKABLE void openModFolder(const QString &modId);

signals:
    void changed();

private:
    QVariantMap installed(const QString &id) const;
    void markRebuild(const QVariantMap &entry);
    bool finish(const QString &message, bool ok = false);

    QString root, outcome;
    QStringList problems;
    QList<QVariantMap> entries;
    QSet<QString> pending;
    bool success = false;
};
