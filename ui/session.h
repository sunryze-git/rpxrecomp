// What the UI knows about the host program's title, and the commands it gives it.
#pragma once
#include "cafe_ui.h"
#include "discord.h"
#include "titlecatalog.h"
#include <QList>
#include <QObject>
#include <QQmlEngine>

class Session : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // The shown title's name and ID (hex), or the launched one's until its first frame.
    Q_PROPERTY(QString title READ title NOTIFY titleChanged)
    Q_PROPERTY(QString titleId READ titleId NOTIFY titleChanged)
    Q_PROPERTY(bool hasLibrary READ hasLibrary CONSTANT)
    // The game (its ID in hex) that the running title starts and that is being compiled, or empty.
    Q_PROPERTY(QString compilingId READ compilingId NOTIFY compilingChanged)
    Q_PROPERTY(bool starting READ starting NOTIFY startingChanged)
    // stop() was called and the title has not ended yet.
    Q_PROPERTY(bool stopping READ stopping NOTIFY stoppingChanged)
    Q_PROPERTY(bool discordEnabled READ discordEnabled WRITE setDiscordEnabled)
    // The title that last stopped with an error, with its ID and the reason. Set before returnedToLibrary.
    Q_PROPERTY(QString failedTitle READ failedTitle NOTIFY titleChanged)
    Q_PROPERTY(QString failedTitleId READ failedTitleId NOTIFY titleChanged)
    Q_PROPERTY(QString failureCause READ failureCause NOTIFY titleChanged)
    // Whether it stopped before its first frame, or the console software refused it.
    Q_PROPERTY(bool failedToStart READ failedToStart NOTIFY titleChanged)
    // Whether failedTitle is one that the title which ran asked for, and that is not compiled.
    Q_PROPERTY(bool failedUncompiled READ failedUncompiled NOTIFY titleChanged)
    // Whether to offer that title's start again. Not HOME Menu, which has no entry in the library, nor one
    // that the console software just refused or that is not compiled.
    Q_PROPERTY(bool canRestartFailed READ canRestartFailed NOTIFY titleChanged)
    // The saves of the last run that may not have reached the disk: a heading, the cause, and both in one text.
    // Empty if there are none. Set before returnedToLibrary.
    Q_PROPERTY(QString unsavedHeading READ unsavedHeading NOTIFY titleChanged)
    Q_PROPERTY(QString unsavedCause READ unsavedCause NOTIFY titleChanged)
    Q_PROPERTY(QString unsavedNotice READ unsavedNotice NOTIFY titleChanged)

public:
    static void setHost(const CafeUiHost *host);
    QString title() const;
    QString titleId() const;
    bool hasLibrary() const;
    bool starting() const { return waiting; }
    bool stopping() const { return ending; }
    QString compilingId() const { return compiling_id ? catalog::titleId(compiling_id) : QString(); }
    bool discordEnabled() const { return discord.enabled(); }
    void setDiscordEnabled(bool value) { discord.setEnabled(value); }
    QString failedTitle() const { return failed_title; }
    QString failedTitleId() const { return failed_id; }
    QString failureCause() const;
    bool failedToStart() const { return failed_start; }
    bool failedUncompiled() const;
    bool canRestartFailed() const;
    QString unsavedHeading() const;
    QString unsavedCause() const;
    QString unsavedNotice() const;
    // The failure as text for a bug report, with the settings it ran under (the Preferences values).
    Q_INVOKABLE QString failureReport(const QVariantMap &settings) const;

    // Starts the system on a title (id in hex); its name is shown while it runs.
    Q_INVOKABLE void launch(const QString &id, const QString &name);
    // The title's first frame is up.
    Q_INVOKABLE void started();
    // Asks the host which title the window shows, since the guest can switch titles by itself.
    Q_INVOKABLE void refresh();
    // error is empty when the title ended normally. report is the runtime's crash report file, if any.
    // crashed is the title the report file names, which is exact where the shown title can lag a switch.
    void returned(const QString &error, const QString &report = {}, const QString &crashed = {});
    Q_INVOKABLE void stop();
    // A title that is not compiled was to open (cafe_ui_missing_title). The running one goes on without it.
    // wanted is the app that needs it when it is HOME Menu, or 0.
    void missing(uint64_t id, bool homePressed, uint64_t wanted = 0);
    // A title's save may not have reached the disk (CafeFrontend::save_failed).
    void saveFailed(uint64_t id, int error, bool over);
    // The running title starts one that is not compiled and waits for it (cafe_ui_compile_title).
    void compile(uint64_t id);
    // How compiling it ended. The running title goes on. Nothing when none waits.
    Q_INVOKABLE void compiled(bool ok);

signals:
    void compileRequested(const QString &id, const QString &name);
    void compilingChanged();
    void launchRequested(const QString &id, const QString &name);
    void returnedToLibrary(const QString &error);
    void menuRequested();
    void notice(const QString &message);
    void startingChanged();
    void stoppingChanged();
    void titleChanged();

private:
    struct Unsaved {
        QString name;
        int error;
    };
    static QString unsaved_text(const Unsaved &save);
    void forgetCompile();
    bool waiting = false, ending = false, failed_start = false;
    QString launched, shown_name, failed_title, failed_id, failure, failure_file;
    uint64_t shown = 0, launched_id = 0, compiling_id = 0;
    QList<Unsaved> ending_unsaved, unsaved; // of the run that is ending, and of the last one
    DiscordPresence discord;
};
