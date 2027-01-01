#pragma once
#include <QMap>
#include <QObject>
#include <QVariant>

class ModStore : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString modsDir READ modsDir NOTIFY changed)
    Q_PROPERTY(int count READ count NOTIFY changed)
    Q_PROPERTY(QString status READ status NOTIFY changed)
    Q_PROPERTY(bool succeeded READ succeeded NOTIFY changed)
    Q_PROPERTY(QStringList warnings READ warnings NOTIFY changed)
    // Why the mods folder cannot be read, or empty. The mods in it are not known then.
    Q_PROPERTY(QString folderProblem READ folderProblem NOTIFY changed)

public:
    explicit ModStore(QObject *parent = nullptr);
    QString modsDir() const { return root; }
    int count() const { return entries.size(); }
    QString status() const { return outcome; }
    bool succeeded() const { return success; }
    QStringList warnings() const { return problems; }
    QString folderProblem() const { return folder_problem; }

    Q_INVOKABLE void refresh();
    Q_INVOKABLE void clearStatus();
    Q_INVOKABLE QVariantList modsForTitle(const QString &titleId) const;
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

signals:
    void changed();

protected:
    QVariantMap installed(const QString &id) const;
    bool finishMissing(const QString &id);
    bool finish(const QString &message, bool ok = false);

private:
    // Another client can change mods and the saved record of builds.
    void read();
    // What the enabled mods would compile into the title now, as hashes.
    QString codeMods(const QString &titleId) const;
    // Call before a change to a code mod of these titles.
    void keepBuilt(const QStringList &titleIds);

    QString root, folder_problem, outcome, last_imported;
    QStringList problems;
    QList<QVariantMap> entries;
    QMap<QString, QString> built; // fallback for bundles without a record of their code mods
    bool success = false;
};
