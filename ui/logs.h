// The host program's standard error, which the runtime, the guest and the tools it runs write to.
#pragma once
#include <QAbstractListModel>
#include <QQmlEngine>
#include <deque>
#include <thread>
#include <vector>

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
    Q_PROPERTY(bool errorsOnly READ errorsOnly WRITE setErrorsOnly NOTIFY filterChanged)
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY countsChanged)
    Q_PROPERTY(int errorCount READ errorCount NOTIFY countsChanged)

public:
    enum Role { TimeRole = Qt::UserRole + 1, TextRole, ErrorRole };
    Q_ENUM(Role)
    explicit LogModel(QObject *parent = nullptr);
    ~LogModel() override;
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    bool errorsOnly() const { return errors_only; }
    void setErrorsOnly(bool value);
    QString filter() const { return query; }
    void setFilter(const QString &value);
    int totalCount() const { return int(lines.size()); }
    int errorCount() const { return error_count; }

    Q_INVOKABLE QString formattedText() const;
    Q_INVOKABLE void copyAll() const;
    Q_INVOKABLE void copyText(const QString &text) const;
    Q_INVOKABLE void clear();

signals:
    void filterChanged();
    void countsChanged();

private:
    struct Line {
        QString time, text;
        bool error;
    };
    bool matches(const Line &line) const;
    void rebuildVisible();
    Q_INVOKABLE void take();
    std::deque<Line> lines;
    std::vector<size_t> visible;
    QString query;
    bool errors_only = false;
    int error_count = 0;
};
