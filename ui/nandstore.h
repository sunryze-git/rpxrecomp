// The virtual NAND on disk, and the rpxrecomp commands that create and check it.
#pragma once
#include "cafe_ui.h"
#include <QObject>
#include <QProcess>
#include <QQmlEngine>

class NandStore : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(bool canVerify READ canVerify CONSTANT)
    Q_PROPERTY(bool exists READ exists NOTIFY changed)
    Q_PROPERTY(int titles READ titles NOTIFY changed)
    Q_PROPERTY(int built READ built CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString result READ result NOTIFY changed)
    // Empty when rpxrecomp and the console dump needed to create a NAND were found.
    Q_PROPERTY(QString missingTools READ missingTools CONSTANT)

public:
    explicit NandStore(QObject *parent = nullptr);
    static void setHost(const CafeUiHost *host);
    // RECOMP_NAND, or the default virtual NAND.
    static QString location();

    QString path() const { return root; }
    bool canVerify() const { return !tool.isEmpty(); }
    bool exists() const { return initialized; }
    int titles() const { return installed; }
    int built() const;
    bool busy() const { return process != nullptr; }
    QString result() const { return outcome; }
    QString missingTools() const { return missing; }

    Q_INVOKABLE void showInFiles();
    Q_INVOKABLE void verify();
    Q_INVOKABLE void initialize();
    // Moves the NAND aside before creating a new one from the dump.
    Q_INVOKABLE void reset();

signals:
    void changed();

private:
    void refresh();
    void run(const QStringList &arguments, const QString &success, const QString &failure);
    QString root, tool, dumps, missing, outcome;
    bool initialized = false;
    int installed = 0;
    QProcess *process = nullptr;
};
