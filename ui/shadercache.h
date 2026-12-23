// The compiled shaders and pipelines the runtime keeps between runs.
#pragma once
#include <QObject>
#include <QQmlEngine>

class ShaderCache : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    // RECOMP_LATTE_CACHE_DIR moves the cache, and then it is left alone here.
    Q_PROPERTY(bool custom READ custom CONSTANT)
    Q_PROPERTY(QString size READ size NOTIFY changed)

public:
    explicit ShaderCache(QObject *parent = nullptr);
    bool custom() const { return relocated; }
    QString size() const { return text; }
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void clear();

signals:
    void changed();

private:
    QString directory;
    QString text;
    bool relocated;
};
