#include "session.h"
#include <utility>

namespace {
const CafeUiHost *host;
}

void Session::setHost(const CafeUiHost *value) { host = value; }

QString Session::title() const { return QString::fromUtf8(host->title); }

bool Session::hasLibrary() const { return host->title_count > 0; }

void Session::launch(const QString &id) {
    if (waiting) return;
    waiting = true;
    emit startingChanged();
    host->launch(host->user, id.toULongLong(nullptr, 16));
}

void Session::started() {
    if (!std::exchange(waiting, false)) return;
    emit startingChanged();
}

void Session::stop() { host->stop(host->user); }
