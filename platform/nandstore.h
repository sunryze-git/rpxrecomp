// The virtual NAND on disk and its save backups, and the commands that create the NAND, pull the console
// dump and build titles from it (rpxrecomp, tar and scripts/setup.sh). One command runs at a time.
#pragma once
#include "../runtime/title_source.h"
#include "buildprogress.h"
#include "jobmanager.h"
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

class NandStore : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(QString dumps READ dumpsPath NOTIFY changed)
    Q_PROPERTY(QString firmware READ firmwarePath NOTIFY changed)
    Q_PROPERTY(QString backups READ backupsPath CONSTANT)
    Q_PROPERTY(bool canVerify READ canVerify CONSTANT)
    Q_PROPERTY(bool exists READ exists NOTIFY changed)
    Q_PROPERTY(bool hasDump READ hasDump NOTIFY changed)
    Q_PROPERTY(bool hasFirmware READ hasFirmware NOTIFY changed)
    Q_PROPERTY(int titles READ titles NOTIFY changed)
    // The version, region, number of titles and size of the system software in the NAND, or empty without any.
    Q_PROPERTY(QString systemDetail READ systemDetail NOTIFY changed)
    // How many games the NAND has, not counting their updates and DLC.
    Q_PROPERTY(int games READ games NOTIFY changed)
    // When every game's saves were last backed up, as in "today, 21:14", or empty.
    Q_PROPERTY(QString lastBackup READ lastBackup NOTIFY changed)
    // Why the first bundle that has to be built again cannot be used, or empty, with the name of what it holds
    // and the ID of a game.
    Q_PROPERTY(QString staleBundle READ staleBundle NOTIFY changed)
    Q_PROPERTY(QString staleName READ staleName NOTIFY changed)
    Q_PROPERTY(QString staleId READ staleId NOTIFY changed)
    // What to choose, or what is wrong with the chosen dump and firmware and what to do. Empty when there is
    // nothing to say.
    Q_PROPERTY(QString dumpStatus READ dumpStatus NOTIFY changed)
    Q_PROPERTY(QString firmwareStatus READ firmwareStatus NOTIFY changed)
    // Something was chosen, and it cannot be used.
    Q_PROPERTY(bool dumpWrong READ dumpWrong NOTIFY changed)
    // Another dump was chosen since the storage was created.
    Q_PROPERTY(bool dumpChanged READ dumpChanged NOTIFY changed)
    Q_PROPERTY(bool firmwareWrong READ firmwareWrong NOTIFY changed)
    // The firmware is the one that Cafe downloaded.
    Q_PROPERTY(bool firmwareDownloaded READ firmwareDownloaded NOTIFY changed)
    // The player's otp.bin, which only the download reads, and what is wrong with the chosen one.
    Q_PROPERTY(QString keys READ keysPath NOTIFY changed)
    Q_PROPERTY(bool hasKeys READ hasKeys NOTIFY changed)
    Q_PROPERTY(QString keysStatus READ keysStatus NOTIFY changed)
    // Whether the chosen folder has the console's settings and tickets, which are all that the download lacks,
    // what is wrong with a chosen one that has not, and how many games its tickets are for.
    Q_PROPERTY(bool hasSettings READ hasSettings NOTIFY changed)
    Q_PROPERTY(QString settingsStatus READ settingsStatus NOTIFY changed)
    Q_PROPERTY(int ticketGames READ ticketGames NOTIFY changed)
    // jpn, usa or eur: what the player chose, or what the settings say. Empty when neither does.
    Q_PROPERTY(QString region READ region NOTIFY changed)
    Q_PROPERTY(bool regionKnown READ regionKnown NOTIFY changed)
    // How the download went: running (also while its storage is created), canceled, keys (they do not fit), missing
    // (some titles failed), failed, or empty.
    Q_PROPERTY(QString downloadState READ downloadState NOTIFY changed)
    // Its titles: how many there are and are saved, the one that loads now, and the names of those that failed.
    Q_PROPERTY(int downloadTotal READ downloadTotal NOTIFY changed)
    Q_PROPERTY(int downloadSaved READ downloadSaved NOTIFY changed)
    Q_PROPERTY(QString downloadTitle READ downloadTitle NOTIFY changed)
    Q_PROPERTY(QStringList downloadMissing READ downloadMissing NOTIFY changed)
    // All titles are there, and the firmware is next.
    Q_PROPERTY(bool downloadFirmware READ downloadFirmware NOTIFY changed)
    // Whether the storage keeps a copy of another firmware than the chosen one. Only replaceFirmwareCopy() changes it.
    Q_PROPERTY(bool firmwareCopyDiffers READ firmwareCopyDiffers NOTIFY changed)
    // The NAND is there and lacks nothing that games need. The system apps are optional and do not count.
    Q_PROPERTY(bool complete READ complete NOTIFY changed)
    // What the NAND lacks because its dump was incomplete, or empty.
    Q_PROPERTY(QString nandProblem READ nandProblem NOTIFY changed)
    // The system apps (HOME Menu, the Wii U Menu and others) that can run or be built, how many of them can
    // run, and how many only need rebuilding.
    Q_PROPERTY(int systemTotal READ systemTotal NOTIFY changed)
    Q_PROPERTY(int systemBuilt READ systemBuilt NOTIFY changed)
    Q_PROPERTY(int systemOutdated READ systemOutdated NOTIFY changed)
    // Incomplete system apps whose program is missing from both the storage and dump.
    Q_PROPERTY(QString systemUnavailable READ systemUnavailable NOTIFY changed)
    // The Cafe program on disk is another build than the running one, so titles would start with a runtime
    // this window does not match. Cafe's own builds leave it alone.
    Q_PROPERTY(bool restartNeeded READ restartNeeded NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QVariantList tasks READ tasks NOTIFY changed)
    Q_PROPERTY(QString pendingPlay READ pendingPlay NOTIFY changed)
    Q_PROPERTY(bool sessionActive READ sessionActive WRITE setSessionActive NOTIFY changed)
    // The running command (verify, init, reset, backup, restore, tickets, pull, download, build, rebuild, import or
    // play), or empty.
    Q_PROPERTY(QString job READ job NOTIFY changed)
    // The title whose saves the running or last backup or restore is about, or empty for every title's.
    Q_PROPERTY(QString backupId READ backupId NOTIFY changed)
    // The backups that hold saves of the title listBackups() was last called for, newest first: file, date, size
    // and origin (game, all for one of every title, or restore for one that a restore made).
    Q_PROPERTY(QVariantList backupList READ backupList NOTIFY backupsChanged)
    // Whether the list is complete, which reading the archives for the first time takes a moment for.
    Q_PROPERTY(bool backupsListed READ backupsListed NOTIFY backupsChanged)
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
    // Why Cafe's system files, which every title needs, cannot be compiled, or empty.
    Q_PROPERTY(QString playBlocked READ playBlocked NOTIFY changed)
    Q_PROPERTY(QString importBlocked READ importBlocked NOTIFY changed)
    // What Nintendo's server has for the games that were checked, by ID in hex: state (checking, known, none or
    // failed), version, size and error.
    Q_PROPERTY(QVariantMap updates READ updates NOTIFY changed)
    // The game that the running or last import updates or updated from the server, or empty.
    Q_PROPERTY(QString updateId READ updateId NOTIFY changed)
    Q_PROPERTY(QString rebuildingId READ rebuildingId NOTIFY changed)
    // The name of that title, kept like its ID after the build ends.
    Q_PROPERTY(QString rebuildingName READ rebuildingName NOTIFY changed)
    // Whether the running command compiles titles (build, rebuild, import or play), and how far it is.
    Q_PROPERTY(bool compiling READ compiling NOTIFY changed)
    // The running or last play() compiles for a title that runs and waits.
    Q_PROPERTY(bool held READ held NOTIFY changed)
    // Details are optional for background preparation.
    Q_PROPERTY(bool progressHidden READ progressHidden NOTIFY changed)
    // cancel() was called and the command has not ended yet.
    Q_PROPERTY(bool canceling READ canceling NOTIFY changed)
    // The game is compiled, and the running command prepares its shaders.
    Q_PROPERTY(bool preparingShaders READ preparingShaders NOTIFY changed)
    Q_PROPERTY(QString progressTitle READ progressTitle NOTIFY progressChanged)
    Q_PROPERTY(QString progressDetail READ progressDetail NOTIFY progressChanged)
    // "Step 3 of 17" for a build of several titles, "Part 1 of 3: system files" for a game that needs more than
    // its own code compiled, or empty.
    Q_PROPERTY(QString progressStep READ progressStep NOTIFY progressChanged)
    Q_PROPERTY(int progressPercent READ progressPercent NOTIFY progressChanged)
    Q_PROPERTY(bool progressIndeterminate READ progressIndeterminate NOTIFY progressChanged)
    // "Estimating...", "< 1 minute", "3 minutes". It changes every second while a command runs.
    Q_PROPERTY(QString progressEta READ progressEta NOTIFY progressChanged)

public:
    explicit NandStore(QObject *parent = nullptr, bool keepFirmwareCopy = true);
    ~NandStore() override;
    static void setHost(const CafeTitleSource *host);
    // RECOMP_NAND, or the default virtual NAND.
    static QString location();
    // The status line for a line setup.sh prints, or empty for one that is not a step.
    static QString describeStep(const QString &line);
    // Why a command failed, from a line of its output, or empty for one that does not say.
    static QString describeError(const QString &line);
    // A system app from scripts/system-titles.txt. Titles run from the NAND and build from either source.
    struct SystemTitle {
        QString name, id, label; // setup.sh's name, the title ID in hex, and what the console calls it
        bool installed, buildable;
    };
    static std::vector<SystemTitle> systemTitles(const QString &dump = {});
    static QString missingSystemProgram(const QString &id);
    // The SHA-256 of the one firmware body that Cafe was tested with, that of system version 5.5.6. Tests set it.
    static QByteArray testedFirmware;
    // What the console calls a system app, whether anything holds it or not, or empty for another title.
    static QString systemName(uint64_t id);
    static QDir bundles();
    // SHA-256 of the program that a game (id in hex) was last compiled from, or empty.
    static QString programHash(const QString &id);
    // An empty string means no code mods. Older builds did not record the selection.
    static std::optional<QString> compiledMods(const QString &id);

    QString saveDirectory(const QString &id) const;
    QString titleDirectory(const QString &id) const;
    QString path() const { return root; }
    QString dumpsPath() const { return dumps; }
    QString firmwarePath() const { return firmware; }
    QString backupsPath() const;
    QString backupId() const { return backup_id; }
    QVariantList backupList() const { return backup_list; }
    bool backupsListed() const { return backups_listed; }
    bool canVerify() const { return !tool.isEmpty(); }
    bool exists() const { return initialized; }
    bool complete() const { return initialized && nand_problem.isEmpty(); }
    bool hasDump() const { return dumped; }
    QString dumpStatus() const { return dump_status; }
    QString firmwareStatus() const { return firmware_status; }
    bool dumpWrong() const { return dump_wrong; }
    QString keysPath() const { return keys; }
    bool hasKeys() const { return keys_ready; }
    QString keysStatus() const { return keys_status; }
    bool hasSettings() const { return settings_ready; }
    QString settingsStatus() const { return settings_status; }
    int ticketGames() const { return ticket_games; }
    QString region() const { return chosen_region.isEmpty() ? found_region : chosen_region; }
    bool regionKnown() const { return !found_region.isEmpty() && region() == found_region; }
    QString downloadState() const { return download_state; }
    int downloadTotal() const { return download_total; }
    int downloadSaved() const { return int(saved_titles.size()); }
    QString downloadTitle() const { return download_title; }
    QStringList downloadMissing() const { return download_missing; }
    bool downloadFirmware() const { return download_firmware; }
    bool dumpChanged() const { return !storage_dump.isEmpty() && storage_dump != dumps; }
    bool firmwareWrong() const { return firmware_wrong; }
    bool firmwareDownloaded() const {
        return firmware_ready && firmware.startsWith(QDir::cleanPath(kept) + "/download-");
    }
    bool firmwareCopyDiffers() const { return copy_differs; }
    QString nandProblem() const { return nand_problem; }
    int systemTotal() const { return system_total; }
    int systemBuilt() const { return system_built; }
    int systemOutdated() const { return system_outdated; }
    QString systemUnavailable() const { return system_unavailable; }
    bool hasFirmware() const { return firmware_ready; }
    int titles() const { return installed; }
    QString systemDetail() const;
    int games() const { return game_count; }
    QString lastBackup() const;
    QString staleBundle() const { return stale_bundle; }
    QString staleName() const { return stale_name; }
    QString staleId() const { return stale_id; }
    bool restartNeeded() const { return needs_restart; }
    bool busy() const { return process || jobs.active.key || !jobs.waiting.isEmpty(); }
    QVariantList tasks() const;
    QString pendingPlay() const { return jobs.lookup(jobs.launch).id; }
    bool sessionActive() const { return session_active; }
    void setSessionActive(bool active);
    Q_INVOKABLE void prioritize(int key);
    Q_INVOKABLE void cancelTask(int key);
    Q_INVOKABLE void cancelLaunch();
    Q_INVOKABLE void releaseGuest();
    QString job() const { return command.job; }
    QString step() const { return command.status; }
    QString lastJob() const { return ended; }
    QString result() const;
    bool succeeded() const { return success; }
    QString missingTools() const;
    QString pullBlocked() const;
    QString buildBlocked() const;
    QString playBlocked() const;
    QString importBlocked() const;
    QVariantMap updates() const { return newest; }
    QString updateId() const { return updating; }
    QString rebuildingId() const { return building; }
    QString rebuildingName() const { return building_name; }
    bool compiling() const;
    bool held() const { return for_running; }
    bool progressHidden() const { return command.hidden; }
    bool canceling() const { return command.canceled && process; }
    bool preparingShaders() const { return command.preparing && process; }
    QString progressTitle() const;
    QString progressDetail() const;
    QString progressStep() const;
    int progressPercent() const { return progress.percent(); }
    bool progressIndeterminate() const { return progress.indeterminate(); }
    QString progressEta() const;
    // Reads the bundles on disk again and lists their titles. Set by the interface.
    static inline std::function<void()> onTitlesBuilt;
    // Whether the library can start a title (id in hex) as it is. Set by the interface.
    static inline std::function<bool(const QString &)> isReady;
    // Whether a title (id in hex) is a standalone program, which runs without IOSU and root. Set by the interface.
    static inline std::function<bool(const QString &)> isStandalone;
    // A title's name from the library or its meta.xml, or empty. Set by the interface.
    static inline std::function<QString(const QString &)> nameOf;
    // The environment to prepare a game's shaders in (id in hex), or nothing to leave them out. Set by the interface.
    static inline std::function<std::optional<QProcessEnvironment>(const QString &)> shaderEnvironment;
    // Whether a title (id in hex) runs now. Set by the interface.
    static inline std::function<bool(const QString &)> isRunning;
    // The running Cafe program. Tests replace it.
    static inline QString program;
    // Moves a folder. Tests make it fail.
    static inline std::function<bool(const QString &, const QString &)> move =
        [](const QString &from, const QString &to) { return QDir().rename(from, to); };

    // Swaps two folders in one step, where the system can. Tests make it fail.
    static bool swapFolders(const QString &one, const QString &other);
    static inline std::function<bool(const QString &, const QString &)> exchange = swapFolders;

    Q_INVOKABLE void setDumpPath(const QString &location);
    // Whether this folder (a path or file URL) holds a console dump, complete or not.
    Q_INVOKABLE bool isDump(const QString &location) const;
    Q_INVOKABLE void setFirmwarePath(const QString &location);
    Q_INVOKABLE void setKeysPath(const QString &location);
    Q_INVOKABLE void setRegion(const QString &name);
    // Downloads the system software and firmware into a dump of Cafe's own, adds the settings and tickets of the
    // chosen folder, and creates the storage from it. An incomplete storage is kept as a backup.
    Q_INVOKABLE void download();
    Q_INVOKABLE void replaceFirmwareCopy();
    Q_INVOKABLE void recheck();
    // Looks for another Cafe on disk, and returns restartNeeded. Reads the program only when its file changed.
    Q_INVOKABLE bool programReplaced();
    Q_INVOKABLE void verify();
    Q_INVOKABLE void initialize();
    // Creates a new NAND from the dump, then swaps it with the current one, which is kept under a dated name.
    Q_INVOKABLE void reset();
    // Archives the saves of one title (id in hex), or of every title, into the backups folder.
    Q_INVOKABLE void backupSaves(const QString &id = {}, const QString &name = {});
    // Reads the backups of a title (id in hex) for backupList, again after each backup and restore.
    Q_INVOKABLE void listBackups(const QString &id);
    // Replaces a title's saves with those in one of its backups (a file name from backupList). The current ones
    // go to a new backup first.
    Q_INVOKABLE void restoreSaves(const QString &id, const QString &name, const QString &backup);
    Q_INVOKABLE bool hasSaves(const QString &id) const;
    // When a title's saves last changed, or an invalid date without any.
    Q_INVOKABLE QDateTime savesChanged(const QString &id) const;
    // Whether the program files of a game (id in hex) and of its update are those nand.json records from when
    // they were added. Without a record they are not.
    Q_INVOKABLE bool programAsAdded(const QString &id) const;
    // Pulls a fresh dump from the console agent (console: its address, or empty to find it), then
    // brings the NAND up to date with it.
    Q_INVOKABLE void pull(const QString &console);
    // Adds the game tickets of a folder (a path or file URL), or of the console as in pull(), to the NAND. Nothing
    // else in it changes.
    Q_INVOKABLE void addTickets(const QString &location);
    Q_INVOKABLE void pullTickets(const QString &console);
    // Builds missing system files and apps, or all of them when all can run.
    Q_INVOKABLE void build();
    // Starts a title (id in hex) with launchReady, after compiling what it lacks, or also a game whose build
    // is outdated for its mods. held is for a game that a running title starts and waits for: guestReady says how
    // it went, and nothing is launched.
    Q_INVOKABLE void play(const QString &id, const QString &name, bool outdated = false, bool held = false);
    // Installs a decrypted game dump (a folder path or file URL) into the NAND, then builds it.
    Q_INVOKABLE void importTitle(const QString &location);
    // The version of a game (id in hex) with its installed update.
    Q_INVOKABLE int titleVersion(const QString &id) const;
    // Asks Nintendo's server for the newest update of a game. The answer is in updates.
    Q_INVOKABLE void checkUpdate(const QString &id);
    // Downloads and installs that update, then builds the game.
    Q_INVOKABLE void updateTitle(const QString &id, const QString &name);
    Q_INVOKABLE void rebuildTitle(const QString &id, const QString &name = {});
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void showProgress();
    Q_INVOKABLE void hideProgress();

signals:
    void changed();
    // The progress of a compiling command moved, or a second passed.
    void progressChanged();
    void backupsChanged();
    // A command ended. Only an outstanding launch should interrupt the player on failure.
    void finished(const QString &message, bool requested);
    // Only the job the running title requested can answer it.
    void guestReady(bool ok);
    // Everything play() needs is there.
    void titlePrepared(const QString &id, const QString &name);
    void launchReady(const QString &id, const QString &name);

private:
    static QString describePhase(const QString &word);
    JobManager jobs;
    bool session_active = false, dispatching = false;
    void deprioritizeBuild();
    void dispatch();
    void tryLaunchReady();
    void startPlay(const JobManager::Job &job);
    void startImport(const QString &source);
    void startUpdate(const QString &id, const QString &name);
    void startRebuild(const QString &id, const QString &name);
    void startBuild();
    void refresh();
    bool sameProgram();
    bool sourceChanged() const;
    void readDump();
    void readFirmware();
    void readKeys();
    void readSettings();
    void useDump(const QString &chosen);
    void useFirmware(const QString &chosen);
    void createStorage(const QString &done);
    void finishTickets();
    void replaceStorage();
    // Forgets how the last download went.
    void forgetDownload();
    // Takes a progress line of rpxrecomp nus. Returns whether it was one.
    bool feedDownload(const QString &line);
    QByteArray firmwareHash();
    // Cafe's own copy of the firmware, which stays on this computer.
    QString firmwareCopy() const;
    // Makes that copy once the firmware is known to work, or says that there is one of another firmware.
    void keepFirmware();
    bool writeFirmwareCopy();
    void readNand();
    void readBundles();
    void finish(const QString &message, bool ok);
    QString canceledMessage(bool shaders) const;
    // `then` runs after a command that succeeded, in place of ending the job. `failed` says what did not
    // work, and the reason is added to it. `environment` holds NAME=value entries added to the command's
    // environment, which is otherwise `base`, and `step` is what the job shows meanwhile.
    void run(const QString &name, const QString &program, const QStringList &arguments, const QString &done,
             const QString &failed, std::function<void()> then = {}, const QStringList &environment = {},
             const QString &step = {}, const QProcessEnvironment &base = QProcessEnvironment::systemEnvironment());
    void buildInstalled(const QByteArray &report);
    // Builds IOSU and root first if they cannot run, then the title. `then` follows both.
    // `compiled` says that the title itself can stay as it is.
    void buildGame(const QString &job, const QString &id, const QString &name, bool compiled,
                   std::function<void()> then);
    void buildTitleBundle(const QString &job, const QString &id, const QString &name, std::function<void()> then);
    // What to prepare the shaders of a game in, or nothing when they are left out.
    std::optional<QProcessEnvironment> shadersFor(const QString &id) const;
    // Compiles the shaders of the game that was just built. `then` follows also when that fails: the game runs
    // without them.
    void prepareShaders(const QString &job, const QString &id, std::function<void()> then);
    // Runs setup.sh for the parts named in `parts` (iosu, root or a system title's name).
    void buildParts(const QString &job, const QStringList &parts, const QString &failed, std::function<void()> then);
    // The parts every title needs that cannot run yet, and why setup.sh cannot build parts, or empty.
    QStringList missingCore() const;
    // Those that a title lacks. A standalone program needs none.
    QStringList missingFor(const QString &id) const;
    // place: where the page that shows this has the dump and the firmware.
    QString partsBlocked(const QStringList &parts, const QString &place = "on the Storage page") const;
    // Ends building system apps: well only when all of `parts` can run.
    void finishApps(const QStringList &parts);
    // Removes what a command that did not end well left.
    void removeUnfinished();
    // What the files and folders that verifying checks look like, without reading them, and whether the NAND
    // is in use.
    QByteArray storageState() const;
    // Whether the NAND has this app and one of the bundles is that very title, wherever it is.
    bool usable(const SystemTitle &title) const;
    void forgetTarget();
    // Ends creating or resetting the NAND: well only when a complete one is there.
    void finishStorage(const QString &message);
    // Whether the NAND is one, and no other process holds it.
    bool resettable() const;
    // The path of a new backup, without its ending.
    QString backupFile(const QString &label) const;
    const bool keep_firmware;
    const QString kept; // the folder with Cafe's own dumps
    QString root, repo, tool, setup, shell, agent, default_dumps, default_firmware, dumps, chosen_firmware, firmware,
        ended, outcome;
    // The command at work, from its start until finish() takes it. A step that another follows leaves it in place.
    struct Command {
        QString job;        // as job() has it
        QString status;     // as step() has it
        QString unfinished; // a file or folder that is complete only when the running step ends well
        // The first error the running step printed, and its last line that says anything.
        QString first_error, last_line;
        bool canceled = false, hidden = false;
        bool subject = false;   // the title itself is compiling, not what it needs
        bool preparing = false; // and now its shaders
        bool skip_shaders = false, system_apps_only = false;
        int part = 0, parts = 0;
        int new_tickets = 0;
    } command;
    // The title a command builds.
    QDateTime backed_up; // when the last backup was made
    QString building, building_name, updating, updating_name, backup_id, listed_id;
    QVariantMap newest;
    QVariantList backup_list;
    bool backups_listed = false;
    // The dump that was chosen when the storage was there first, once another one is.
    QString storage_dump;
    // firmware is the chosen one, or Cafe's copy while that is gone.
    QString keys, keys_status, settings_status, chosen_region, found_region, download_state, download_title,
        download_to;
    QStringList download_missing;
    QSet<QString> saved_titles; // the IDs of those that are in download_to
    int ticket_games = 0, download_total = 0;
    bool keys_ready = false, settings_ready = false, download_firmware = false, keys_rejected = false,
         keys_fit = false; // what the running download found
    QByteArray firmware_identity, firmware_hash, compared_copy;
    QString dump_status, firmware_status, nand_problem, stale_bundle, stale_id, stale_name, system_unavailable;
    // Which of iosu and root can run, and the IDs of the titles that can.
    QStringList ready_parts;
    QList<quint64> ready_titles;
    bool initialized = false, dumped = false, dump_builds = false, dump_complete = false, dump_wrong = false,
         firmware_ready = false, firmware_wrong = false, copy_differs = false, needs_restart = false, success = false,
         for_running = false;
    QByteArray program_identity, verified_state; // the storage when the last verify started
    QFile started_program;
    std::unique_ptr<QFile> checked_program;
    // The size of the system titles, and what nand.json was when they were counted.
    mutable qint64 system_size = 0;
    mutable QByteArray sized_nand;
    int installed = 0, game_count = 0, system_total = 0, system_built = 0, system_outdated = 0;
    QProcess *process = nullptr, *lister = nullptr, *checker = nullptr;
    qint64 process_id = 0; // of the last command
    BuildProgress progress;
    QElapsedTimer clock;
    QTimer ticker;
};
