// What the UI knows about the host program's running title.
#pragma once
#include <QObject>
#include <QQmlEngine>

class Session : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString title READ title CONSTANT)

public:
    static void setTitle(const QString &value);
    QString title() const;
    // A guest is one process: stopping it ends the application.
    Q_INVOKABLE void stop();
};
