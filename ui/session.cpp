#include "session.h"
#include "crashreport.h"
#include "titles.h"
#include <QDir>
#include <utility>

namespace {
const CafeUiHost *host;

QString hex(uint64_t id) { return QStringLiteral("%1").arg(id, 16, 16, QLatin1Char('0')); }
} // namespace

void Session::setHost(const CafeUiHost *value) { host = value; }

QString Session::title() const {
    if (!shown_name.isEmpty()) return shown_name;
    return shown && (launched.isEmpty() || shown != launched_id) ? hex(shown) : launched;
}

QString Session::titleId() const { return shown ? hex(shown) : QString(); }

bool Session::hasLibrary() const { return host->launch != nullptr; }

void Session::launch(const QString &id, const QString &name) {
    if (waiting || !hasLibrary()) return;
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
    if (!error.isEmpty()) {
        failed_title = title();
        failed_id = shown ? titleId() : hex(launched_id);
        if (const uint64_t id = crashed.toULongLong(nullptr, 16); id && crashed != failed_id) {
            failed_id = hex(id);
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
    emit startingChanged();
    emit stoppingChanged();
    emit titleChanged();
    emit returnedToLibrary(error);
}

void Session::started() {
    refresh();
    discord.play(title());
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
    if (changed) discord.play(title());
}

bool Session::canRestartFailed() const {
    return hasLibrary() && refused_title(failure) != failed_id && TitleLibrary::contains(failed_id.toULongLong(nullptr, 16));
}

QString Session::failureCause() const {
    const QString refused = refused_title(failure);
    if (refused.isEmpty()) return crash_cause(failure);
    const QString name = refused == failed_id ? QString() : TitleLibrary::name(refused.toULongLong(nullptr, 16));
    return QStringLiteral("The console software refused to start %1. Its error code is in the details.")
        .arg(refused == failed_id ? QStringLiteral("this title") : name.isEmpty() ? refused : name);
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
}
