#include "session.h"
#include <utility>

namespace {
const CafeUiHost *host;
}

void Session::setHost(const CafeUiHost *value) { host = value; }

QString Session::title() const { return launched.isEmpty() ? QString::fromUtf8(host->title) : launched; }

bool Session::hasLibrary() const { return host->launch != nullptr; }

void Session::launch(const QString &id, const QString &name) {
    if (waiting || !hasLibrary()) return;
    waiting = true;
    launched = name;
    emit startingChanged();
    host->launch(host->user, id.toULongLong(nullptr, 16));
}

void Session::started() {
    discord.play(launched);
    if (!std::exchange(waiting, false)) return;
    emit startingChanged();
}

void Session::stop() { host->stop(host->user); }
