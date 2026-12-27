// The compiled shaders and pipelines the runtime keeps between runs.
#pragma once
#include <QObject>

class ShaderCache : public QObject {
    Q_OBJECT
    // RECOMP_LATTE_CACHE_DIR moves the cache, and then it is left alone here.
    Q_PROPERTY(bool custom READ custom CONSTANT)
    Q_PROPERTY(QString size READ size NOTIFY changed)

public:
    explicit ShaderCache(QObject *parent = nullptr);
    bool custom() const { return relocated; }
    QString size() const { return text; }
    qint64 bytes() const { return total; }
    Q_INVOKABLE void refresh();
    Q_INVOKABLE bool clear();

signals:
    void changed();

private:
    QString directory;
    QString text;
    qint64 total = 0;
    bool relocated;
};
