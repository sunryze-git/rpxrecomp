// The virtual NAND on disk and its save backups, and the commands that create the NAND, pull the console
// dump and build titles from it (rpxrecomp, tar and scripts/setup.sh). One command runs at a time.
#pragma once
#include "buildprogress.h"
#include "cafe_ui.h"
#include <QFile>
#include <QObject>
#include <QElapsedTimer>
#include <QProcess>
#include <QQmlEngine>
#include <QTimer>
#include <functional>
#include <memory>

class NandStore : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(QString dumps READ dumpsPath NOTIFY changed)
    Q_PROPERTY(QString firmware READ firmwarePath NOTIFY changed)
    Q_PROPERTY(QString backups READ backupsPath CONSTANT)
    Q_PROPERTY(bool canVerify READ canVerify CONSTANT)
    Q_PROPERTY(bool exists READ exists NOTIFY changed)
    Q_PROPERTY(bool hasDump READ hasDump NOTIFY changed)
    Q_PROPERTY(bool hasFirmware READ hasFirmware NOTIFY changed)
    Q_PROPERTY(int titles READ titles NOTIFY changed)
    Q_PROPERTY(QString staleBundle READ staleBundle NOTIFY changed)
    Q_PROPERTY(int built READ built NOTIFY changed)
    // The Cafe program on disk is another build than the running one, so titles would start with a runtime
    // this window does not match. Cafe's own builds leave it alone.
    Q_PROPERTY(bool restartNeeded READ restartNeeded NOTIFY changed)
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
    // The name of that title, kept like its ID after the build ends.
    Q_PROPERTY(QString rebuildingName READ rebuildingName NOTIFY changed)
    // Whether the running command compiles titles (build, rebuild or import), and how far it is.
    Q_PROPERTY(bool compiling READ compiling NOTIFY changed)
    // The progress popup was hidden, so the build runs on in the background, until the command ends.
    Q_PROPERTY(bool progressHidden READ progressHidden NOTIFY changed)
    // cancel() was called and the command has not ended yet.
    Q_PROPERTY(bool canceling READ canceling NOTIFY changed)
    Q_PROPERTY(QString progressTitle READ progressTitle NOTIFY progressChanged)
    Q_PROPERTY(QString progressDetail READ progressDetail NOTIFY progressChanged)
    // "Step 3 of 17" for a build of several titles, or empty.
    Q_PROPERTY(QString progressStep READ progressStep NOTIFY progressChanged)
    Q_PROPERTY(int progressPercent READ progressPercent NOTIFY progressChanged)
    Q_PROPERTY(bool progressIndeterminate READ progressIndeterminate NOTIFY progressChanged)
    // "Estimating...", "< 1 minute", "3 minutes". It changes every second while a command runs.
    Q_PROPERTY(QString progressEta READ progressEta NOTIFY progressChanged)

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
    QString firmwarePath() const { return firmware; }
    QString backupsPath() const;
    bool canVerify() const { return !tool.isEmpty(); }
    bool exists() const { return initialized; }
    bool hasDump() const { return dumped; }
    bool hasFirmware() const { return firmware_ready; }
    int titles() const { return installed; }
    QString staleBundle() const;
    int built() const;
    bool restartNeeded() const { return needs_restart; }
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
    QString rebuildingName() const { return building_name; }
    bool compiling() const;
    bool progressHidden() const { return hidden; }
    bool canceling() const { return canceled && process; }
    QString progressTitle() const;
    QString progressDetail() const;
    QString progressStep() const;
    int progressPercent() const { return progress.percent(); }
    bool progressIndeterminate() const { return progress.indeterminate(); }
    QString progressEta() const;
    // Called after Cafe built a title, to list it. Set by the interface.
    static inline std::function<void()> onTitlesBuilt;
    // How many titles the library lists. Set by the interface.
    static inline std::function<int()> listed;
    // The running Cafe program. Tests replace it.
    static inline QString program;

    Q_INVOKABLE void showInFiles();
    Q_INVOKABLE void showBackups();
    Q_INVOKABLE void showDumps();
    Q_INVOKABLE void setDumpPath(const QString &location);
    Q_INVOKABLE void setFirmwarePath(const QString &location);
    Q_INVOKABLE void recheck();
    // Looks for another Cafe on disk, and returns restartNeeded. Reads the program only when its file changed.
    Q_INVOKABLE bool programReplaced();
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
    Q_INVOKABLE void showProgress();
    Q_INVOKABLE void hideProgress();

signals:
    void changed();
    // The progress of a compiling command moved, or a second passed.
    void progressChanged();
    // A command ended, with its outcome.
    void finished(const QString &message);

private:
    void refresh();
    bool sameProgram();
    bool sourceChanged() const;
    void finish(const QString &message, bool ok);
    // `then` runs after a command that succeeded, in place of ending the job. `environment` holds
    // NAME=value entries added to the command's environment, and `step` is what the job shows meanwhile.
    void run(const QString &name, const QString &program, const QStringList &arguments, const QString &done,
             const QString &failed, std::function<void()> then = {}, const QStringList &environment = {},
             const QString &step = {});
    void buildInstalled(const QString &id, const QString &name);
    void buildTitleBundle(const QString &job, const QString &id, const QString &name, const QString &directory);
    QString building, building_name;
    QString saveDirectory(const QString &id) const;
    QString titleDirectory(const QString &id) const;
    QString root, repo, tool, setup, shell, agent, default_dumps, default_firmware, dumps, firmware, running, status, ended, outcome, lastLine, reasonPrefix, subject;
    bool initialized = false, dumped = false, firmware_ready = false, needs_restart = false, success = false, canceled = false, hidden = false;
    QByteArray program_identity;
    QFile started_program;
    std::unique_ptr<QFile> checked_program;
    int installed = 0;
    QProcess *process = nullptr;
    BuildProgress progress;
    QElapsedTimer clock;
    QTimer ticker;
};
