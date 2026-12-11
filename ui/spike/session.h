// What the UI knows about the running title. Stand-in for the runtime: starting a title starts the
// fake guest renderer.
#pragma once
#include <QObject>
#include <QQmlEngine>

class Session : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(QString title READ title NOTIFY runningChanged)
    Q_PROPERTY(QString demo READ demo CONSTANT)
    Q_PROPERTY(int demoPage READ demoPage CONSTANT)
    Q_PROPERTY(int demoCorners READ demoCorners CONSTANT)

public:
    explicit Session(QObject *parent = nullptr);
    ~Session() override;
    bool running() const { return active; }
    QString title() const { return current; }
    QString demo() const { return qEnvironmentVariable("SPIKE_DEMO"); }
    int demoPage() const { return qEnvironmentVariableIntValue("SPIKE_PAGE"); }
    int demoCorners() const {
        return qEnvironmentVariableIsSet("SPIKE_CORNERS") ? qEnvironmentVariableIntValue("SPIKE_CORNERS") : 1;
    }

    Q_INVOKABLE void start(const QString &title);
    Q_INVOKABLE void stop();

signals:
    void runningChanged();

private:
    bool active = false;
    QString current;
};
