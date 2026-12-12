#include "session.h"
#include "titles.h"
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
    emit startingChanged();
    emit titleChanged();
    if (qEnvironmentVariableIsSet("CAFE_SESSION_TITLE")) host->launch(host->user, launched_id);
    else emit launchRequested(id, name);
}

void Session::returned(const QString &error) {
    waiting = false;
    launched.clear();
    launched_id = 0;
    emit startingChanged();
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
    const bool switched = shown != 0;
    shown = id;
    shown_name = TitleLibrary::name(id);
    emit titleChanged();
    if (switched) discord.play(title());
}

void Session::stop() { host->stop(host->user); }
