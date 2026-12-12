// The console's own settings as titles read them: items of the UC files on the NAND's SLC, written
// with the runtime's UcDb so that each file keeps the console's format. A backup of a file is kept
// before it changes, and nothing is written while a title holds the NAND.
#pragma once
#include <QObject>
#include <QQmlEngine>
#include <QVariantMap>
#include <memory>

class UcDb;

class ConsoleStore : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool exists READ exists NOTIFY changed)
    // language and country (codes), setupDone, parental and rumble.
    Q_PROPERTY(QVariantMap values READ values NOTIFY changed)
    Q_PROPERTY(QStringList languages READ languageNames CONSTANT)
    Q_PROPERTY(QVariantList languageCodes READ languageCodes CONSTANT)
    Q_PROPERTY(QStringList countries READ countryNames CONSTANT)
    Q_PROPERTY(QVariantList countryCodes READ countryCodes CONSTANT)
    // Why the last change was refused, or empty.
    Q_PROPERTY(QString problem READ problem NOTIFY changed)

public:
    explicit ConsoleStore(QObject *parent = nullptr);
    ~ConsoleStore() override;

    bool exists() const;
    QVariantMap values() const;
    static QStringList languageNames();
    static QVariantList languageCodes();
    static QStringList countryNames();
    static QVariantList countryCodes();
    QString backupsPath() const;
    QString problem() const { return refusal; }

    // Reads the files again, for changes a title made.
    Q_INVOKABLE void refresh();
    // Stores one setting (a key of values); false with the reason in problem when it is refused.
    Q_INVOKABLE bool set(const QString &key, int value);

signals:
    void changed();

private:
    bool refuse(const QString &reason);
    QString root;
    std::unique_ptr<UcDb> db;
    QString refusal;
};
