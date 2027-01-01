#include "session.h"
#include "crashreport.h"
#include "nandstore.h"
#include "titles.h"
#include <QDir>
#include <cerrno>
#include <cstring>
#include <utility>

namespace {
const CafeUiHost *host;

// Every region's HOME Menu.
bool is_home_menu(uint64_t id) { return (id & ~uint64_t(0xF00)) == 0x000500301001000A; }

// Every region's Wii U Menu, or 0 when the storage names none.
bool is_wii_u_menu(uint64_t id) { return !id || ((id >> 32) == 0x00050010 && (id >> 12 & 0xFFFFF) == 0x10040); }

QString name_of(uint64_t id) {
    if (is_wii_u_menu(id)) return QStringLiteral("Wii U Menu");
    QString name = TitleLibrary::name(id);
    if (name.isEmpty()) name = NandStore::systemName(id);
    return name.isEmpty() ? catalog::titleId(id) : name;
}

// The title whose save folder has this ID.
QString name_of_save(uint64_t id, const QString &running) {
    // A longer name would push what happened out of the dialogs.
    constexpr int kLongest = 60;
    const auto shortened = [](const QString &name) {
        return name.size() > kLongest ? name.left(kLongest - 1).trimmed() + u'…' : name;
    };
    if (!id) return shortened(running);
    // An applet's folder has zeros for the end of its ID.
    if (id >> 32 == 0x00050030 && !(id & 0xFF)) id |= 0x0A;
    return shortened(name_of(id));
}

// What is wrong with a title without a program, and how to get it. Empty for one that Cafe cannot run.
QString uncompiled_problem(uint64_t id) {
    if (!TitleLibrary::installed(id)) return QStringLiteral("is not in the console storage.");
    for (const auto &title : NandStore::systemTitles()) {
        if (title.id.toULongLong(nullptr, 16) != id) continue;
        if (!title.installed) return "is missing " + NandStore::missingSystemProgram(title.id) + ".";
        return QStringLiteral("is not compiled. Build it on the Storage page.");
    }
    return {};
}

// Why a title without a program did not open.
QString uncompiled_cause(uint64_t id) {
    const QString problem = uncompiled_problem(id);
    return problem.isEmpty() ? QStringLiteral("Cafe cannot run %1.").arg(name_of(id)) : name_of(id) + " " + problem;
}

// Why an app that HOME Menu opens did not open. wanted is 0 when it is not known.
QString needs_home_menu(uint64_t wanted, uint64_t home_menu) {
    const QString problem = uncompiled_problem(home_menu);
    return (wanted ? name_of(wanted) : QStringLiteral("This")) + " needs " + name_of(home_menu) +
           (problem.isEmpty() ? QStringLiteral(".") : ", which " + problem);
}
} // namespace

void Session::setHost(const CafeUiHost *value) { host = value; }

QString Session::title() const {
    if (!shown_name.isEmpty()) return shown_name;
    return shown && (launched.isEmpty() || shown != launched_id) ? catalog::titleId(shown) : launched;
}

QString Session::titleId() const { return shown ? catalog::titleId(shown) : QString(); }

bool Session::hasLibrary() const { return host->launch != nullptr; }

void Session::launch(const QString &id, const QString &name) {
    if (waiting || ending || launched_id || !hasLibrary()) return;
    waiting = true;
    launched = name;
    launched_id = id.toULongLong(nullptr, 16);
    // The title shown last run is not this run's until the runtime reports it.
    shown = 0;
    shown_name.clear();
    emit startingChanged();
    emit titleChanged();
    emit launchRequested(id, name);
}

void Session::returned(const QString &error, const QString &report, const QString &crashed) {
    const QString uncompiled = uncompiled_title(error);
    const uint64_t wanted = uncompiled.toULongLong(nullptr, 16);
    if (!uncompiled.isEmpty() && is_wii_u_menu(wanted)) {
        // Leaving a game for the Wii U Menu ends in the library instead, so nothing failed.
        returned({});
        emit notice(uncompiled_cause(wanted));
        return;
    }
    unsaved = std::exchange(ending_unsaved, {});
    if (!uncompiled.isEmpty()) {
        failed_id = uncompiled;
        failed_title = name_of(wanted);
        failed_start = true;
        failure = error;
        failure_file.clear();
    } else if (!error.isEmpty()) {
        failed_title = title();
        failed_id = shown ? titleId() : catalog::titleId(launched_id);
        if (const uint64_t id = crashed.toULongLong(nullptr, 16); id && crashed != failed_id) {
            failed_id = catalog::titleId(id);
            failed_title = TitleLibrary::name(id);
            if (failed_title.isEmpty()) failed_title = failed_id;
        }
        failed_start = waiting || refused_title(error) == failed_id;
        failure = error;
        failure_file = report;
    }
    waiting = ending = false;
    launched.clear();
    launched_id = 0;
    discord.browse();
    forgetCompile();
    emit startingChanged();
    emit stoppingChanged();
    emit titleChanged();
    emit returnedToLibrary(error);
}

void Session::missing(uint64_t id, bool homePressed, uint64_t wanted) {
    if (homePressed) emit menuRequested();
    if (!id) return;
    // The Wii U Menu asks for HOME Menu first when the player opens some apps.
    emit notice(!homePressed && is_home_menu(id) ? needs_home_menu(wanted, id) : uncompiled_cause(id));
}

void Session::saveFailed(uint64_t id, int error, bool over) {
    const Unsaved save{name_of_save(id, title()), error};
    if (over) ending_unsaved << save;
    else emit notice(unsaved_text(save));
}

QString Session::unsaved_text(const Unsaved &save) {
    return save.name + " may not have saved" +
           (save.error == ENOSPC
                ? QStringLiteral(": the disk is full.")
                : QStringLiteral(" because of the error \"%1\".").arg(QString::fromLocal8Bit(strerror(save.error))));
}

QString Session::unsavedHeading() const {
    if (unsaved.isEmpty()) return {};
    return unsaved.size() == 1 ? unsaved[0].name + " may not have saved" : QStringLiteral("Some saves may be lost");
}

QString Session::unsavedCause() const {
    if (unsaved.size() != 1) return unsavedNotice();
    return unsaved[0].error == ENOSPC
               ? QStringLiteral("The disk is full.")
               : QStringLiteral("The error was \"%1\".").arg(QString::fromLocal8Bit(strerror(unsaved[0].error)));
}

QString Session::unsavedNotice() const {
    QStringList lines;
    for (const Unsaved &save : unsaved) lines << unsaved_text(save);
    return lines.join('\n');
}

void Session::compile(uint64_t id) {
    if (id && id == compiling_id) return;
    // Only games are compiled on their own.
    if (compiling_id || (id >> 32) != 0x00050000 || !TitleLibrary::contains(id))
        return host->compiled(host->user, id, CAFE_UI_NOT_OFFERED);
    compiling_id = id;
    emit compilingChanged();
    emit compileRequested(catalog::titleId(id), name_of(id));
}

void Session::compiled(bool ok) {
    if (!compiling_id) return;
    host->compiled(host->user, compiling_id, ok ? CAFE_UI_COMPILED : CAFE_UI_NOT_COMPILED);
    forgetCompile();
}

void Session::forgetCompile() {
    if (std::exchange(compiling_id, 0)) emit compilingChanged();
}

void Session::started() {
    refresh();
    discord.play(title(), shown ? shown : launched_id);
    if (!std::exchange(waiting, false)) return;
    emit startingChanged();
}

void Session::refresh() {
    const uint64_t id = host->title_id(host->user);
    if (!id || id == shown) return;
    // The runtime switched titles, or its first report came after the first frame and names a title other
    // than the launched one.
    const bool changed = shown != 0 || (!waiting && id != launched_id);
    shown = id;
    shown_name = TitleLibrary::name(id);
    emit titleChanged();
    if (changed) discord.play(title(), id);
}

bool Session::failedUncompiled() const { return !uncompiled_title(failure).isEmpty(); }

bool Session::canRestartFailed() const {
    return hasLibrary() && !failedUncompiled() && refused_title(failure) != failed_id &&
           TitleLibrary::contains(failed_id.toULongLong(nullptr, 16));
}

QString Session::failureCause() const {
    if (failedUncompiled()) return uncompiled_cause(failed_id.toULongLong(nullptr, 16));
    const QString refused = refused_title(failure);
    if (refused.isEmpty()) return crash_cause(failure);
    const QString name = refused == failed_id ? QString() : TitleLibrary::name(refused.toULongLong(nullptr, 16));
    // What MCP answers when the title's ticket is missing or a signature on it does not verify.
    const bool ticket = crash_cause(failure).endsWith(": -262152");
    return QStringLiteral("The console software refused to start %1. %2")
        .arg(refused == failed_id ? QStringLiteral("this game")
             : name.isEmpty()     ? refused
                                  : name,
             ticket ? QStringLiteral("Its ticket in the console storage is missing or could not be verified.")
                    : QStringLiteral("Its error code is in the details."));
}

QString Session::failureReport(const QVariantMap &settings) const {
    return crash_report(failed_title, failed_id, failure, failure_file, settings, QDateTime::currentDateTime(),
                        QDir::homePath());
}

void Session::stop() {
    if (std::exchange(ending, true)) return;
    emit stoppingChanged();
    // This can end the title at once.
    host->stop(host->user);
    forgetCompile();
}
