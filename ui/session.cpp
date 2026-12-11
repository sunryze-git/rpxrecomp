#include "session.h"
#include <QGuiApplication>

namespace {
QString current;
}

void Session::setTitle(const QString &value) { current = value; }

QString Session::title() const { return current; }

void Session::stop() { QGuiApplication::quit(); }
