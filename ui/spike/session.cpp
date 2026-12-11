#include "session.h"
#include "gpu.h"

Session::Session(QObject *parent) : QObject(parent) {}

Session::~Session() { stop(); }

void Session::start(const QString &title) {
    if (active) return;
    spike::start_producer();
    active = true;
    current = title;
    emit runningChanged();
}

void Session::stop() {
    if (!active) return;
    spike::stop_producer();
    active = false;
    current.clear();
    emit runningChanged();
}
