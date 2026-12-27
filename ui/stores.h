// Only the desktop frontend registers the platform services with QML.
#pragma once
#include "consolestore.h"
#include "modcatalog.h"
#include "modstore.h"
#include "nandstore.h"
#include "shadercache.h"
#include <QQmlEngine>

class DesktopNandStore : public NandStore {
    Q_OBJECT
    QML_NAMED_ELEMENT(NandStore)
    QML_SINGLETON
public:
    Q_INVOKABLE void showInFiles();
    Q_INVOKABLE void showBackups();
    Q_INVOKABLE void showDumps();
    Q_INVOKABLE void showSaves(const QString &id);
    Q_INVOKABLE void showTitle(const QString &id);
};

class DesktopModStore : public ModStore {
    Q_OBJECT
    QML_NAMED_ELEMENT(ModStore)
    QML_SINGLETON
public:
    Q_INVOKABLE void openModsFolder();
    Q_INVOKABLE void openModFolder(const QString &modId);
};

struct ConsoleRegistration {
    Q_GADGET
    QML_FOREIGN(ConsoleStore)
    QML_NAMED_ELEMENT(ConsoleStore)
    QML_SINGLETON
};

struct CatalogRegistration {
    Q_GADGET
    QML_FOREIGN(ModCatalog)
    QML_NAMED_ELEMENT(ModCatalog)
    QML_SINGLETON
};

struct CacheRegistration {
    Q_GADGET
    QML_FOREIGN(ShaderCache)
    QML_NAMED_ELEMENT(ShaderCache)
    QML_SINGLETON
};
