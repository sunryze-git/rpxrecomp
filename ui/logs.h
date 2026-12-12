// The host program's standard error, which the runtime, the guest and the tools it runs write to.
#pragma once
#include <QAbstractListModel>
#include <QQmlEngine>
#include <deque>
#include <thread>

class LogCapture {
    int original = -1;
    int writer = -1;
    std::thread reader;

public:
    LogCapture();
    ~LogCapture();
};

class LogModel : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

public:
    enum Role { TimeRole = Qt::UserRole + 1, TextRole, ErrorRole };
    Q_ENUM(Role)
    explicit LogModel(QObject *parent = nullptr);
    ~LogModel() override;
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

private:
    struct Line {
        QString time, text;
        bool error;
    };
    Q_INVOKABLE void take();
    std::deque<Line> lines;
};
