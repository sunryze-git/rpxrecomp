#pragma once
#include <QMap>
#include <QObject>
#include <QQmlEngine>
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
    Q_INVOKABLE void clearStatus();
    Q_INVOKABLE QVariantList modsForTitle(const QString &titleId) const;
    Q_INVOKABLE int titleModCount(const QString &titleId) const;
    Q_INVOKABLE int titleEnabledModCount(const QString &titleId) const;
    // Whether the title was built with other code mods than the enabled ones. Kept across restarts.
    Q_INVOKABLE bool titleNeedsRebuild(const QString &titleId) const;
    Q_INVOKABLE QStringList titlesNeedingRebuild() const;
    Q_INVOKABLE void clearRebuildNeeded(const QString &titleId = {});
    // A mod with native code is turned on only with the pluginHash that the user agreed to.
    Q_INVOKABLE bool setEnabled(const QString &modId, bool enabled, const QString &agreedPlugin = {});
    // Uses a preset of a Cemu pack for one of its options, by their numbers in `options`. Without an option, all go
    // back to the default.
    Q_INVOKABLE bool choose(const QString &modId, int option = -1, int preset = -1);
    Q_INVOKABLE bool isModFolder(const QString &location) const;
    // Replaces the installed mod with the same ID, if its manifest gives one. A native plugin that was not
    // installed before is left off.
    Q_INVOKABLE bool importMod(const QString &location, const QString &fallbackTitleId = {});
    // The mod (id) that importMod installed last.
    Q_INVOKABLE QString lastImported() const { return last_imported; }
    Q_INVOKABLE bool removeMod(const QString &modId);
    Q_INVOKABLE void openModsFolder();
    Q_INVOKABLE void openModFolder(const QString &modId);

signals:
    void changed();

private:
    // Reads the mods and the saved record of the builds, which another open Cafe can change.
    void read();
    QVariantMap installed(const QString &id) const;
    bool finishMissing(const QString &id);
    // What the enabled mods would compile into the title now, as hashes.
    QString codeMods(const QString &titleId) const;
    // Call before a change to a code mod of these titles.
    void keepBuilt(const QStringList &titleIds);
    bool finish(const QString &message, bool ok = false);

    QString root, outcome, last_imported;
    QStringList problems;
    QList<QVariantMap> entries;
    QMap<QString, QString> built; // by title ID, its code mods at the last build, once they changed since
    bool success = false;
};
