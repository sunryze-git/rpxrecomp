// The virtual NAND on disk and its save backups, and the commands that create the NAND, pull the console
// dump and build titles from it (rpxrecomp, tar and scripts/setup.sh). One command runs at a time.
#pragma once
#include "cafe_ui.h"
#include <QObject>
#include <QProcess>
#include <QQmlEngine>
#include <functional>

class NandStore : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(QString dumps READ dumpsPath CONSTANT)
    Q_PROPERTY(QString backups READ backupsPath CONSTANT)
    Q_PROPERTY(bool canVerify READ canVerify CONSTANT)
    Q_PROPERTY(bool exists READ exists NOTIFY changed)
    Q_PROPERTY(bool hasDump READ hasDump NOTIFY changed)
    Q_PROPERTY(int titles READ titles NOTIFY changed)
    Q_PROPERTY(int built READ built CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    // The running command (verify, init, reset, backup, pull, build, rebuild or import), or empty.
    Q_PROPERTY(QString job READ job NOTIFY changed)
    // What a running setup.sh is doing, from its step lines.
    Q_PROPERTY(QString step READ step NOTIFY changed)
    // The last command that ended, how it went, and whether it succeeded.
    Q_PROPERTY(QString lastJob READ lastJob NOTIFY changed)
    Q_PROPERTY(QString result READ result NOTIFY changed)
    Q_PROPERTY(bool succeeded READ succeeded NOTIFY changed)
    // Empty when rpxrecomp and the console dump needed to create a NAND were found.
    Q_PROPERTY(QString missingTools READ missingTools NOTIFY changed)
    // Why pulling or building is unavailable, or empty.
    Q_PROPERTY(QString pullBlocked READ pullBlocked CONSTANT)
    Q_PROPERTY(QString buildBlocked READ buildBlocked NOTIFY changed)
    Q_PROPERTY(QString importBlocked READ importBlocked NOTIFY changed)
    Q_PROPERTY(QString rebuildingId READ rebuildingId NOTIFY changed)
    // The last build replaced a title the running Cafe had loaded, so it needs a restart to use the new build.
    Q_PROPERTY(bool staleBuild READ staleBuild NOTIFY changed)

public:
    explicit NandStore(QObject *parent = nullptr);
    ~NandStore() override;
    static void setHost(const CafeUiHost *host);
    // RECOMP_NAND, or the default virtual NAND.
    static QString location();
    // The status line for a line setup.sh prints, or empty for one that is not a step.
    static QString describeStep(const QString &line);

    QString path() const { return root; }
    QString dumpsPath() const { return dumps; }
    QString backupsPath() const;
    bool canVerify() const { return !tool.isEmpty(); }
    bool exists() const { return initialized; }
    bool hasDump() const { return dumped; }
    int titles() const { return installed; }
    int built() const;
    bool busy() const { return process != nullptr; }
    QString job() const { return running; }
    QString step() const { return status; }
    QString lastJob() const { return ended; }
    QString result() const { return outcome; }
    bool succeeded() const { return success; }
    QString missingTools() const;
    QString pullBlocked() const;
    QString buildBlocked() const;
    QString importBlocked() const;
    QString rebuildingId() const { return building; }
    bool staleBuild() const { return stale; }
    // Called after Cafe built a title, to list it. Set by the interface.
    static inline std::function<void()> onTitlesBuilt;
    // Whether the library lists a title (id in hex), so that a build of it replaces one in use.
    static inline std::function<bool(const QString &)> isListed;

    Q_INVOKABLE void showInFiles();
    Q_INVOKABLE void showBackups();
    Q_INVOKABLE void showDumps();
    Q_INVOKABLE void verify();
    Q_INVOKABLE void initialize();
    // Moves the NAND aside under a dated name before creating a new one from the dump.
    Q_INVOKABLE void reset();
    // Archives the saves of one title (id in hex), or of every title, into the backups folder.
    Q_INVOKABLE void backupSaves(const QString &id = {}, const QString &name = {});
    Q_INVOKABLE bool hasSaves(const QString &id) const;
    Q_INVOKABLE void showSaves(const QString &id);
    Q_INVOKABLE void showTitle(const QString &id);
    // Pulls a fresh dump from the console agent (console: its address, or empty to find it), then
    // brings the NAND up to date with it.
    Q_INVOKABLE void pull(const QString &console);
    // Builds the runtime and every system title from the dump next to the running Cafe.
    Q_INVOKABLE void build();
    // Installs a decrypted game dump (a folder path or file URL) into the NAND, then builds it.
    Q_INVOKABLE void importTitle(const QString &location);
    Q_INVOKABLE void rebuildTitle(const QString &id, const QString &name = {});
    Q_INVOKABLE void cancel();

signals:
    void changed();
    // A command ended, with its outcome.
    void finished(const QString &message);

private:
    void refresh();
    void finish(const QString &message, bool ok);
    // `then` runs after a command that succeeded, in place of ending the job. `environment` holds
    // NAME=value entries added to the command's environment, and `step` is what the job shows meanwhile.
    void run(const QString &name, const QString &program, const QStringList &arguments, const QString &done,
             const QString &failed, std::function<void()> then = {}, const QStringList &environment = {},
             const QString &step = {});
    void buildInstalled(const QString &id, const QString &name);
    void buildTitleBundle(const QString &job, const QString &id, const QString &name, const QString &directory);
    QString building;
    QString saveDirectory(const QString &id) const;
    QString titleDirectory(const QString &id) const;
    QString root, repo, tool, setup, shell, agent, dumps, firmware, running, status, ended, outcome, lastLine, reasonPrefix;
    bool initialized = false, dumped = false, success = false, canceled = false, stale = false;
    int installed = 0;
    QProcess *process = nullptr;
};
