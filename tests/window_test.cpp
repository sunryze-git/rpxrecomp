// Drives the window's scene with key presses: what starts a title, what stops it from starting, and where
// the focus goes. The host and the guest's picture are stand-ins.
#include "catalog_server.h"
#include "controllers.h"
#include "latinkey.h"
#include "logs.h"
#include "preferences.h"
#include "session.h"
#include "stores.h"
#include "titles.h"
#include "typeface.h"
#include <QAccessible>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QDropEvent>
#include <QFile>
#include <QGuiApplication>
#include <QMimeData>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickView>
#include <QTemporaryDir>
#include <QTest>
#include <QtQuickTest/quicktest.h>
#include <cstdio>
#include <functional>
#include <optional>
#include <sys/file.h>
#include <vector>

#define CHECK(...)                                                                                                    \
    do {                                                                                                              \
        if (!QTest::qWaitFor([&] { return bool(__VA_ARGS__); }, 3000)) {                                              \
            std::fprintf(stderr, "window_test:%d: %s: %s, focus on \"%s\"\n", __LINE__, currentSection, #__VA_ARGS__, \
                         qPrintable(focused()));                                                                      \
            std::exit(1);                                                                                             \
        }                                                                                                             \
    } while (false)

// The guest's picture. Its first and last frames show up on a later turn of the event loop, as in GuestView.
class FakeGuest : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(bool live READ live NOTIFY liveChanged)
    Q_PROPERTY(int screens MEMBER screens)

public:
    enum Screens { Tv = 1, Gamepad = 2 };
    Q_ENUM(Screens)
    bool live() const { return shown; }
    Q_INVOKABLE QVariantMap performance(bool) { return {}; }
    void show(bool value) {
        shown = value;
        QMetaObject::invokeMethod(this, &FakeGuest::liveChanged, Qt::QueuedConnection);
    }

signals:
    void liveChanged();

private:
    bool shown = false;
    int screens = 3;
};

// Takes the place of the web browser.
class FakeBrowser : public QObject {
    Q_OBJECT

public:
    QUrl opened;
    Q_INVOKABLE void open(const QUrl &url) { opened = url; }
};

namespace {
const char *currentSection = "setup";
constexpr const char *kFirst = "0005000010000001", *kSecond = "0005000010000002";
constexpr uint64_t kWanted = 0x0005000010000002; // the game that the running title asks for
QQuickView *view;
int restarts, stops;
// The connected controllers, the layout asked for and what was sent to the host.
std::vector<CafeUiController> pads;
int setupStep = -1, rumbles;
QStringList sent;

uint64_t reported; // the title that the runtime says it runs
CafeUiController controller(uint32_t id, const char *name, const char *model) {
    CafeUiController pad{};
    pad.id = id;
    pad.name = name;
    pad.model = model;
    pad.guid = "guid";
    pad.ready = pad.rumble = true;
    pad.battery = 80;
    const char *buttons[] = {"Cross", "Circle", "Square", "Triangle", "Create", nullptr, "Options"};
    std::copy(std::begin(buttons), std::end(buttons), pad.sources);
    pad.sources[16] = "Right paddle 1";
    pad.sources[26] = "L2";
    std::fill(std::begin(pad.defaults), std::end(pad.defaults), -1);
    for (int i = 0; i < 4; ++i) pad.defaults[i] = i;
    pad.defaults[10] = 26;
    return pad;
}
std::vector<std::pair<uint64_t, CafeUiCompiled>> answers; // what the runtime heard about the games it waits for

// How often each title's icon was read.
class CountedIcons : public TitleIcons {
public:
    static inline QStringList read;
    QImage requestImage(const QString &id, QSize *size, const QSize &requested) override {
        read << id.section('/', 0, 0);
        return TitleIcons::requestImage(id, size, requested);
    }
};

// A small true-colour TGA.
QByteArray icon() {
    QByteArray data(18, 0);
    data[2] = 2, data[12] = 64, data[14] = 64, data[16] = 24;
    return data + QByteArray(64 * 64 * 3, '\x40');
}

QString focused() {
    const QQuickItem *item = view->activeFocusItem();
    return item ? item->property("text").toString() : QString();
}

bool inSidebar() {
    const QQuickItem *item = view->activeFocusItem();
    return item && item->property("symbol").isValid() && item->property("selected").isValid();
}

// The visible item with this text, in the scene or in a dialog over it.
QQuickItem *find(const QString &text, QQuickItem *from = view->contentItem()) {
    if (from->isVisible() && from->property("text").toString() == text) return from;
    for (QQuickItem *child : from->childItems())
        if (QQuickItem *found = find(text, child)) return found;
    return nullptr;
}

QQuickItem *shellOf(QQuickItem *from) {
    if (from->property("tasksPage").isValid()) return from;
    for (QQuickItem *child : from->childItems())
        if (QQuickItem *found = shellOf(child)) return found;
    return nullptr;
}

// The Library's covers.
QQuickItem *scrollerOf(QQuickItem *from) {
    if (from->property("edge").isValid() && from->property("contentY").isValid()) return from;
    for (QQuickItem *child : from->childItems())
        if (QQuickItem *found = scrollerOf(child)) return found;
    return nullptr;
}

// The visible item whose property has this value.
QQuickItem *with(const char *property, const QVariant &value, QQuickItem *from = view->contentItem()) {
    if (from->isVisible() && from->property(property) == value) return from;
    for (QQuickItem *child : from->childItems())
        if (QQuickItem *found = with(property, value, child)) return found;
    return nullptr;
}

// The text items in and under this one, shown or not, that hold `part`, and whether any reads it as markup.
int holding(const QString &part, bool &markup, QQuickItem *from = view->contentItem()) {
    int found = 0;
    if (from->inherits("QQuickText") && from->property("text").toString().contains(part)) {
        ++found;
        if (from->property("textFormat").toInt() != Qt::PlainText) {
            std::fprintf(stderr, "window_test: read as markup: \"%s\"\n",
                         qPrintable(from->property("text").toString()));
            markup = true;
        }
    }
    for (QQuickItem *child : from->childItems()) found += holding(part, markup, child);
    return found;
}

// Whether `part` is shown, and everywhere as it is.
bool plain(const QString &part) {
    bool markup = false;
    return holding(part, markup) && !markup;
}

QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }

// Waits for the layout. Until a Row or Flow has placed an item that it shows again, the mouse does not reach it.
void settle() {
    if (QQuickTest::qWaitForPolish(view)) return;
    std::fprintf(stderr, "window_test: the layout does not settle\n");
    std::exit(1);
}

void click(QPoint point, bool twice = false) {
    settle();
    if (twice) QTest::mouseDClick(view, Qt::LeftButton, {}, point);
    else QTest::mouseClick(view, Qt::LeftButton, {}, point);
    QTest::qWait(30);
}

void click(QQuickItem *item) {
    settle();
    click(centerOf(item));
}

void press(Qt::Key key, bool controller = false) {
    view->engine()->singletonInstance<Preferences *>("Cafe.Ui", "Preferences")->noteInput(controller);
    QTest::keyClick(view, key);
    QTest::qWait(30);
}

void type(const char *text) {
    while (*text) QTest::keyClick(view, *text++);
    QTest::qWait(30);
}

void send(Qt::Key key, bool down, bool repeat) {
    QKeyEvent event(down ? QEvent::KeyPress : QEvent::KeyRelease, key, Qt::NoModifier,
                    key == Qt::Key_Space ? " " : "\r", repeat);
    QCoreApplication::sendEvent(view, &event);
    QTest::qWait(5);
}

// As X11 and Wayland repeat a held key, and as the controller does.
void hold(Qt::Key key, bool releases) {
    send(key, true, false);
    for (int i = 0; i < 7; ++i) {
        if (releases) send(key, false, true);
        send(key, true, true);
    }
    send(key, false, false);
    QTest::qWait(50);
}

void write(const QString &path, const QByteArray &data, bool executable = false) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) std::exit(1);
    if (executable) file.setPermissions(file.permissions() | QFileDevice::ExeOwner);
}

// Puts another file in the place of the Cafe program, as a linker does. Its time says nothing: it is always
// the same.
void link(const QByteArray &data) {
    QFile::remove(NandStore::program);
    write(NandStore::program, data);
    QFile file(NandStore::program);
    if (!file.open(QIODevice::ReadWrite) ||
        !file.setFileTime(QDateTime::fromSecsSinceEpoch(1'700'000'000), QFileDevice::FileModificationTime))
        std::exit(1);
}

// The catalog of mods. Static, so that it outlives the window.
Server &catalogServer() {
    static Server server;
    return server;
}

// A directory for all that the test reads and writes, filled before the application starts.
struct Scratch {
    QTemporaryDir scratch;
    const QString base = scratch.path();
    // Two installed titles, whose names come from their files.
    const QByteArray meta[2] = {(base + "/meta/1").toUtf8(), (base + "/meta/2").toUtf8()};

    Scratch() {
        if (!scratch.isValid()) std::exit(1);
        for (const char *name : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"})
            qputenv(name, (base + "/" + name).toUtf8());
        qputenv("LOCALAPPDATA", (base + "/XDG_CACHE_HOME").toUtf8());
        qputenv("RECOMP_NAND", (base + "/nand").toUtf8());
        qputenv("CAFE_REPO", (base + "/repo").toUtf8());
        qputenv("CAFE_DEBUG", (base + "/missing").toUtf8());
        for (const char *name : {"CAFE_DUMPS", "FW_BODY", "RECOMP_MODS_DIR", "RECOMP_LATTE_CACHE_DIR"}) qunsetenv(name);
        write(base + "/nand/nand.json", "{}");
        write(base + "/nand/mlc/usr/title/00050000/10000001/code/app.xml", "<app/>");
        const auto mod = [&](const char *name, const char *title) {
            write(base + "/nand/mods/" + name + "/mod.toml",
                  QByteArray("[mod]\nname = \"") + name + "\"\ntitle_ids = [\"" + title + "\"]\n");
        };
        mod("Faster", kFirst);
        mod("Extra", kFirst);
        mod("Slower", kSecond);
        write(meta[0] + "/meta.xml", "<menu><longname_en>First</longname_en></menu>");
        write(meta[1] + "/meta.xml", "<menu><longname_en>Second</longname_en></menu>");
        write(meta[0] + "/iconTex.tga", icon());
        // The build of a title. With a file called update, someone also builds another Cafe meanwhile. It waits while
        // there is a file called hold, and fails with one called broken.
        write(base + "/repo/target/release/rpxrecomp",
              ("#!/bin/sh\nsleep 0.2\nwhile [ -e " + base + "/hold ]; do sleep 0.05; done\n[ ! -e " + base +
               "/broken ] || exit 1\n[ ! -e " + base + "/update ] || { rm " + base + "/cafe; printf CAFE > " + base +
               "/cafe; touch -d @1700000000 " + base + "/cafe; }\n")
                  .toUtf8(),
              true);
        NandStore::program = base + "/cafe";
        link("cafe");
    }
};

// The application, with the host callbacks and the types that the scene uses.
struct Application : Scratch {
    QGuiApplication app;
    CafeUiHost host{};
    const CafeUiTitle titles[2] = {{0x0005000010000001, meta[0].constData(), ""},
                                   {0x0005000010000002, meta[1].constData(), ""}};

    Application(int &argc, char **argv) : app(argc, argv) {
        app.setApplicationVersion("1a2b3c4d");
        QQuickStyle::setStyle("Basic");
        useTypeface("../ui/fonts");
        host.launch = [](void *, uint64_t) {};
        host.title_id = [](void *) { return reported; };
        host.setting = [](void *, const char *, double) {};
        host.stop = [](void *) { ++stops; };
        host.text = [](void *, const char *key, const char *value) {
            sent << QString("%1=%2").arg(key, value);
            // By position, A is on the right.
            const bool places = QString(value).contains("faces=1");
            for (auto &pad : pads)
                if (QString(key).endsWith(pad.model))
                    for (int i = 0; i < 4; ++i) pad.defaults[i] = places ? i ^ 1 : i;
        };
        host.controllers = [](void *, const CafeUiController **list, uint32_t *count) {
            *list = pads.data();
            *count = uint32_t(pads.size());
        };
        host.test_rumble = [](void *, uint32_t id) { rumbles += int(id); };
        host.controller_setup = [](void *, CafeUiSetupAction action, uint32_t, CafeUiSetup *out) {
            if (action == CAFE_UI_SETUP_BEGIN) setupStep = 0;
            if (action == CAFE_UI_SETUP_SKIP) ++setupStep;
            if (action == CAFE_UI_SETUP_BACK) setupStep = std::max(0, setupStep - 1);
            if (action == CAFE_UI_SETUP_END) setupStep = -1;
            *out = {uint32_t(setupStep), 2, setupStep ? "lefty" : "a", setupStep == 2 ? "guid,Odd,a:b0," : ""};
            return setupStep >= 0;
        };
        host.restart = [](void *) { ++restarts; };
        host.compiled = [](void *, uint64_t id, CafeUiCompiled outcome) { answers.push_back({id, outcome}); };
        // What every title needs is built.
        host.library.bundles = [](void *, const CafeUiBundle **list, uint32_t *count) {
            static const CafeUiBundle core[] = {{CAFE_UI_BUNDLE_IOSU, 0, "/iosu/iosu.so", ""},
                                                {CAFE_UI_BUNDLE_ROOT, 0, "/root/root.so", ""}};
            *list = core;
            *count = 2;
        };
        host.library.titles = titles;
        host.library.title_count = 2;
        Session::setHost(&host);
        Preferences::setHost(&host);
        Controllers::setHost(&host);
        NandStore::setHost(&host.library);
        TitleLibrary::setHost(&host.library);
        TitleLibrary::setTitles(titles, 2);

        qmlRegisterType<FakeGuest>("Cafe.Ui", 1, 0, "GuestView");
        qmlRegisterType<Session>("Cafe.Ui", 1, 0, "Session");
        qmlRegisterType<TitleLibrary>("Cafe.Ui", 1, 0, "TitleLibrary");
        qmlRegisterSingletonType<Preferences>("Cafe.Ui", 1, 0, "Preferences",
                                              [](QQmlEngine *, QJSEngine *) -> QObject * { return new Preferences; });
        qmlRegisterSingletonType<Controllers>("Cafe.Ui", 1, 0, "Controllers",
                                              [](QQmlEngine *, QJSEngine *) -> QObject * { return new Controllers; });
        qmlRegisterSingletonType<DesktopNandStore>(
            "Cafe.Ui", 1, 0, "NandStore", [](QQmlEngine *, QJSEngine *) -> QObject * { return new DesktopNandStore; });
        catalogServer(); // from before the window opens
        qmlRegisterSingletonType<ModCatalog>("Cafe.Ui", 1, 0, "ModCatalog", [](QQmlEngine *, QJSEngine *) -> QObject * {
            Server &server = catalogServer();
            auto *catalog = new ModCatalog;
            catalog->setSource(server.url() + "index.json", server.url());
            return catalog;
        });
        qmlRegisterSingletonType<DesktopModStore>(
            "Cafe.Ui", 1, 0, "ModStore", [](QQmlEngine *, QJSEngine *) -> QObject * { return new DesktopModStore; });
        qmlRegisterSingletonType<ConsoleStore>("Cafe.Ui", 1, 0, "ConsoleStore",
                                               [](QQmlEngine *, QJSEngine *) -> QObject * { return new ConsoleStore; });
        qmlRegisterSingletonType<ShaderCache>("Cafe.Ui", 1, 0, "ShaderCache",
                                              [](QQmlEngine *, QJSEngine *) -> QObject * { return new ShaderCache; });
        qmlRegisterSingletonType<LogModel>("Cafe.Ui", 1, 0, "LogModel",
                                           [](QQmlEngine *, QJSEngine *) -> QObject * { return new LogModel; });
    }
};

// The window on that application, and the steps that sections share. The members after `quits` are what more than
// one section uses, or what has to live as long as the window does.
struct WindowTest : Application {
    const QString ui; // the directory of the scene's module
    QQuickView window;
    Session *session = nullptr;
    FakeGuest *guest = nullptr;
    Preferences *preferences = nullptr;
    NandStore *nand = nullptr;
    QQuickItem *shell = nullptr;
    QStringList started;
    int quits = 0;

    Controllers *controllers = nullptr;
    LogModel *logs = nullptr;
    ModStore *mods = nullptr;
    ModCatalog *catalog = nullptr;
    QByteArray builder; // the script that stands in for rpxrecomp
    bool compiled = false;
    int runs = 0, stopped = 0; // starts and stops before the first request to compile
    const QString lacks = "Incomplete. Missing: system libraries, console settings, game tickets.",
                  confirm = "Back up and reset";
    const char *const needed[3] = {"title/00050010/1000400a/code/coreinit.rpl", "config/system.xml",
                                   "rights/ticket/apps/1.tik"};
    FakeBrowser browser;
    std::optional<ModStore> anotherCafe;
    QByteArray marked; // the metadata of a title whose name looks like markup
    CafeUiTitle renamed[2]{};
    const QString markedName = "<b>Name</b>";

    WindowTest(int &argc, char **argv) : Application(argc, argv), ui(argv[1]) { view = &window; }
    bool start();

    void toPlay(bool controller = false);
    void play(bool controller = false);
    void end(const QString &error);
    void rebuild(bool hide);
    void open(int page);
    void section(int index);
    void slide(const char *label, Qt::Key key);
    double percent(const char *name);
    void settings(const char *id, int part = 1, int wait = 50);
    void search(const char *text);
    void runAs(const QString &name);
    void drop(const QString &folder = "/new");
    QString detail(const QString &row);
    void saves(const char *id);
    void hold_build(bool on);
    void request();
    void answered(CafeUiCompiled outcome);
    void back_in_guest();
    QString status();
    void comeBack();
    void publish(const QString &version);
    QQuickItem *named(const QString &name);
    bool has(const QString &mod, const QString &version);

    void libraryIcons();
    void keyBinding();
    void controllerSettings();
    void controllerButtons();
    void controllerModels();
    void slidersAndHeldKeys();
    void cacheAndModRemoval();
    void unreadableModsFolder();
    void logView();
    void librarySearch();
    void libraryNames();
    void startAndCancel();
    void menuOverGame();
    void anotherTitle();
    void stopAndQuit();
    void longNames();
    void modsWhileRunning();
    void saveBackups();
    void restoreBackup();
    void gameUpdate();
    void gameOptions();
    void rowNavigation();
    void stripAndBackLink();
    void missingHomeMenu();
    void compileRequest();
    void compileShaders();
    void queuedRequest();
    void changedFiles();
    void crashAndRefusal();
    void failedStarts();
    void saveFailures();
    void playDuringBuild();
    void gamePadMenu();
    void cafeReplaced();
    void storageSetup();
    void storageVerify();
    void consoleFiles();
    void storageReset();
    void rowsAndOverlay();
    void emptyLibrary();
    void firstSetup();
    void droppedFiles();
    void quitDuringTasks();
    void modRebuild();
    void catalogBrowse();
    void catalogInstall();
    void catalogErrors();
    void catalogStorageTask();
    void namesAsTheyAre();
    void nativeCodeMod();
    void cemuPackOptions();
    void namesWhileBusy();
    void outdatedGames();
    void closing();
};

bool WindowTest::start() {
    if (const QString qt = qEnvironmentVariable("CAFE_QML_DIR"); !qt.isEmpty()) window.engine()->addImportPath(qt);
    window.engine()->addImportPath(ui);
    window.setResizeMode(QQuickView::SizeRootObjectToView);
    window.resize(1280, 720);
    window.engine()->addImageProvider("title", new CountedIcons);
    window.setSource(QUrl::fromLocalFile(QString(ui) + "/Cafe/Ui/Main.qml"));
    if (window.status() != QQuickView::Ready) {
        for (const QQmlError &error : window.errors()) std::fprintf(stderr, "%s\n", qPrintable(error.toString()));
        return false;
    }
    window.show();
    window.requestActivate();
    if (!QTest::qWaitForWindowActive(&window)) return false;
    session = window.rootObject()->findChild<Session *>();
    guest = window.rootObject()->findChild<FakeGuest *>();
    preferences = window.engine()->singletonInstance<Preferences *>("Cafe.Ui", "Preferences");
    nand = window.engine()->singletonInstance<NandStore *>("Cafe.Ui", "NandStore");
    shell = shellOf(window.contentItem());
    QObject::connect(session, &Session::launchRequested, [&](const QString &id) { started << id; });
    QObject::connect(window.engine(), &QQmlEngine::quit, [&] { ++quits; });
    return true;
}

void WindowTest::libraryIcons() {
    // The grid and the strip under it share one reading of an icon, until its file is replaced.
    const auto reads = [] { return CountedIcons::read.count(kFirst); };
    CHECK(reads() >= 1);
    QTest::qWait(50);
    CHECK(reads() == 1);
    // Until the change time differs, however coarse the file system's clock is.
    const QString path = meta[0] + "/iconTex.tga";
    const QDateTime written = QFileInfo(path).metadataChangeTime();
    do write(path, icon());
    while (QFileInfo(path).metadataChangeTime() == written);
    TitleLibrary::setTitles(titles, 2);
    CHECK(reads() >= 2);
    QTest::qWait(50);
    CHECK(reads() == 2);
}

void WindowTest::toPlay(bool controller) {
    for (int i = 0; i < 12 && focused() != "Play"; ++i)
        press(focused() == "Game settings" ? Qt::Key_Right : Qt::Key_Down, controller);
}

void WindowTest::play(bool controller) {
    if (inSidebar()) press(Qt::Key_Right, controller);
    toPlay(controller);
    CHECK(focused() == "Play");
    press(Qt::Key_Return, controller);
}

// The title ends: the library hears of it before the last frame goes.
void WindowTest::end(const QString &error) {
    session->returned(error);
    guest->show(false);
    QTest::qWait(50);
}

void WindowTest::rebuild(bool hide) {
    const int before = started.size();
    nand->rebuildTitle(kFirst, "First");
    nand->showProgress();
    QTest::qWait(50);
    CHECK(nand->busy() && focused() == "Hide");
    if (hide) press(Qt::Key_Return);
    CHECK(QTest::qWaitFor([&] { return !nand->busy(); }, 30000));
    QTest::qWait(50);
    CHECK(started.size() == before);
}

void WindowTest::open(int page) {
    shell->setProperty("page", page);
    QTest::qWait(50);
}

void WindowTest::section(int index) {
    open(3);
    with("label", "Settings section")->parentItem()->setProperty("section", index);
    QTest::qWait(50);
}

void WindowTest::keyBinding() {
    // A key is bound with the mouse and with the keyboard, and Escape or B leaves it as it was.
    const auto bound = [&](const char *button) { return preferences->integer(QString("bind.") + button); };
    const auto binder = [&](const char *button) {
        QQuickItem *item = with("target", button);
        CHECK(item);
        item->forceActiveFocus(Qt::TabFocusReason);
        QTest::qWait(30);
        return item;
    };
    section(3);
    click(binder("a"));
    CHECK(preferences->capturing() && with("target", "a")->property("text") == "Press a key");
    press(Qt::Key_K);
    CHECK(!preferences->capturing() && bound("a") == Qt::Key_K && focused() == "K");
    press(Qt::Key_Return);
    CHECK(preferences->capturing());
    press(Qt::Key_F11);
    CHECK(preferences->capturing() && with("target", "a")->property("text") == "Reserved key");
    press(Qt::Key_Escape);
    CHECK(!preferences->capturing() && bound("a") == Qt::Key_K && focused() == "K");
    press(Qt::Key_Return, true);
    press(Qt::Key_Back, true);
    CHECK(!preferences->capturing() && bound("a") == Qt::Key_K && focused() == "K");
    // Selecting another button while one listens listens for that one.
    binder("b");
    click(with("target", "a"));
    click(with("target", "b"));
    CHECK(preferences->capturing() && with("target", "a")->property("text") == "K");
    press(Qt::Key_J);
    CHECK(!preferences->capturing() && bound("a") == Qt::Key_K && bound("b") == Qt::Key_J);
    // Leaving the page or the section stops listening, also for the next time.
    for (const int way : {0, 1}) {
        click(binder("a"));
        CHECK(preferences->capturing());
        if (way) open(0);
        else section(0);
        CHECK(!preferences->capturing());
        section(3);
        binder("a");
        press(Qt::Key_Return);
        press(Qt::Key_K);
        CHECK(!preferences->capturing() && bound("a") == Qt::Key_K);
    }
    // A letter of another alphabet is the key it is on.
    binder("a");
    press(Qt::Key_Return);
    QKeyEvent cyrillic(QEvent::KeyPress, 0x42f, Qt::NoModifier, 44 + kScanOffset, 0, 0, QString(QChar(0x44f)));
    QCoreApplication::sendEvent(view, &cyrillic);
    CHECK(!preferences->capturing() && bound("a") == Qt::Key_Z && focused() == "Z");
    preferences->reset("keyboard");
}

// Left and Right move a slider in steps small enough to reach what it offers.
void WindowTest::slide(const char *label, Qt::Key key) {
    with("label", label)->childItems()[0]->forceActiveFocus(Qt::TabFocusReason);
    press(key);
}

double WindowTest::percent(const char *name) {
    return qRound(preferences->values().value(name).toDouble() * 1000) / 10.0;
}

void WindowTest::controllerSettings() {
    // Without a controller the page says so. One shows up as it connects, with what older versions saved.
    controllers = window.engine()->singletonInstance<Controllers *>("Cafe.Ui", "Controllers");
    CHECK(find("No controller is connected. Connect one with USB or Bluetooth.") && !with("slot", "a"));
    preferences->set("deadzone", 0.2);
    pads = {controller(7, "Pad", "1-1")};
    CHECK(controllers->index() == 0 && find("Battery 80%") && with("slot", "a"));
    CHECK(controllers->settings()["deadzone"].toDouble() == 0.2 && with("slot", "a")->property("text") == "Cross");
    slide("Stick dead zone", Qt::Key_Right);
    CHECK(sent.contains("pad.profile.1-1=deadzone=0.21"));
    slide("Trigger threshold", Qt::Key_Left);
    CHECK(sent.last() == "pad.profile.1-1=deadzone=0.21;trigger=0.45");
    CHECK(percent("deadzone") == 20 && percent("trigger") == 50);
    controllers->reset();
    CHECK(controllers->settings()["deadzone"].toDouble() == 0.1 &&
          controllers->settings()["trigger"].toDouble() == 0.5);

    // What the controller does shows at once.
    pads[0].left_x = 0.5f;
    pads[0].pressed = 1 | 1 << 10;
    CHECK(controllers->live()["leftX"].toFloat() == 0.5f && find("A, ZL"));
    pads[0].pressed = 0;
    CHECK(find("Nothing pressed"));
}

void WindowTest::controllerButtons() {
    // A slot takes the next button pressed, not the one that chose it. The buttons do not reach the menu until
    // all are let go.
    const auto text = [&](const char *slot) { return with("slot", slot)->property("text").toString(); };
    const auto listen = [&](const char *slot) {
        with("slot", slot)->forceActiveFocus(Qt::TabFocusReason);
        pads[0].held = 1;
        press(Qt::Key_Return, true);
        CHECK(controllers->listening() == slot && preferences->capturing() && Controllers::capturing());
        QTest::qWait(60);
        CHECK(controllers->listening() == slot);
        pads[0].held = 0;
        QTest::qWait(60);
    };
    listen("a2");
    pads[0].held = 1 << 5; // Guide
    QTest::qWait(60);
    CHECK(controllers->listening() == "a2");
    pads[0].held = 1 << 16;
    CHECK(controllers->listening().isEmpty() && text("a2") == "Right paddle 1" && text("a") == "Cross");
    CHECK(!preferences->capturing() && Controllers::capturing() && focused() == "Right paddle 1");
    pads[0].held = 0;
    CHECK(!Controllers::capturing());
    // One in use swaps.
    listen("b");
    pads[0].held = 1;
    CHECK(text("b") == "Cross" && text("a") == "Circle");
    pads[0].held = 0;
    CHECK(!Controllers::capturing());
    // Its own button clears a slot.
    listen("a2");
    pads[0].held = 1 << 16;
    CHECK(text("a2") == "Not set");
    pads[0].held = 0;
    CHECK(!Controllers::capturing());
    // Escape, waiting and leaving keep it.
    listen("zl");
    press(Qt::Key_Escape);
    CHECK(controllers->listening().isEmpty() && text("zl") == "L2" && !Controllers::capturing());
    listen("zl");
    CHECK(QTest::qWaitFor([&] { return controllers->listening().isEmpty(); }, 6000) && text("zl") == "L2");
    listen("zl");
    section(0);
    CHECK(controllers->listening().isEmpty() && !Controllers::capturing() && !preferences->capturing() &&
          !controllers->watching());
    section(3);
    // The other face button layout takes its buttons from other slots too, along the whole chain of swaps.
    const auto bind = [&](const char *slot, int source) {
        listen(slot);
        pads[0].held = 1u << source;
        CHECK(controllers->listening().isEmpty());
        pads[0].held = 0;
        CHECK(!Controllers::capturing());
    };
    controllers->reset();
    bind("zl", 0);
    bind("minus", 26);
    bind("x2", 16);
    CHECK(text("zl") == "Cross");
    controllers->set("faces", 1);
    CHECK(text("a") == "Circle" && text("b") == "Cross" && text("x") == "Triangle" && text("zl") == "L2" &&
          text("minus") == "Not set");
    CHECK(text("x2") == "Right paddle 1");
    controllers->testRumble();
    CHECK(rumbles == 7);
    // The next start sends it all again.
    controllers->set("rumble", 0.5);
    sent.clear();
    {
        Controllers next;
        CHECK(sent.size() == 1 && sent[0].startsWith("pad.profile.1-1=") && sent[0].contains("rumble=0.5") &&
              sent[0].contains("faces=1"));
    }
}

void WindowTest::controllerModels() {
    // Another model has its own settings. One without a layout is no choice until it is picked, and gets its layout.
    pads.push_back(controller(8, "Pad", "1-2"));
    pads.push_back({});
    pads[2].id = 9;
    pads[2].name = "Odd";
    pads[2].model = pads[2].guid = "2-2";
    // Alone, such a device is no controller.
    const auto all = pads;
    pads = {all[2]};
    CHECK(find("Unknown device") && find("No controller is connected. Connect one with USB or Bluetooth."));
    pads = {all[0]};
    CHECK(find("Connected controller") && !find("No controller is connected. Connect one with USB or Bluetooth."));
    pads = all;
    CHECK(controllers->list().size() == 3 && controllers->list()[1].toMap()["name"] == "Pad (2)" &&
          controllers->index() == 0);
    controllers->setIndex(1);
    CHECK(controllers->settings()["rumble"].toDouble() == 1 && !controllers->settings()["faces"].toInt());
    controllers->setIndex(2);
    CHECK(find("Not set up") && !with("slot", "a"));
    find("Set up")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(find("Press the bottom face button") && focused() == "Skip" && !Controllers::capturing());
    press(Qt::Key_Return);
    CHECK(find("Push the left stick down"));
    press(Qt::Key_Escape);
    CHECK(controllers->setup().isEmpty() && setupStep == -1);
    CHECK(QTest::qWaitFor([&] { return focused() == "Set up"; }, 1000));
    press(Qt::Key_Return);
    CHECK(focused() == "Skip");
    press(Qt::Key_Return);
    press(Qt::Key_Return);
    CHECK(controllers->setup().isEmpty() && sent.last() == "pad.mapping=guid,Odd,a:b0,");
    CHECK(controllers->current()["own"].toBool());
    // The one shown leaves.
    pads.clear();
    CHECK(controllers->index() == -1 && find("No controller is connected. Connect one with USB or Bluetooth."));
    preferences->reset("controls");
}

void WindowTest::slidersAndHeldKeys() {
    section(0);
    slide("Sharpening", Qt::Key_Right);
    CHECK(percent("sharpening") == 5);
    preferences->reset("display");

    // Holding Left stops at the first choice or tab. Another press goes to the sidebar.
    for (const bool releases : {false, true}) {
        section(3);
        QQuickItem *motion = with("label", "Motion input"), *names = with("label", "Settings section");
        preferences->set("motion", 2);
        motion->forceActiveFocus(Qt::TabFocusReason);
        hold(Qt::Key_Left, releases);
        CHECK(preferences->integer("motion") == 0 && motion->hasActiveFocus());
        press(Qt::Key_Left);
        CHECK(inSidebar());
        names->forceActiveFocus(Qt::TabFocusReason);
        hold(Qt::Key_Left, releases);
        CHECK(names->property("currentIndex") == 0 && names->hasActiveFocus());
        press(Qt::Key_Left);
        CHECK(inSidebar());
    }
}

// Opens a game's settings on its Options, Mods, Save data or Update and files.
void WindowTest::settings(const char *id, int part, int wait) {
    QMetaObject::invokeMethod(shell, "openGame", QVariant(QString(id)));
    for (QQuickItem *item = with("label", "Game settings section"); item; item = item->parentItem())
        if (item->property("section").isValid()) {
            item->setProperty("section", part);
            break;
        }
    if (wait) QTest::qWait(wait);
}

void WindowTest::cacheAndModRemoval() {
    // Clearing the shader cache and removing a mod ask first, with the focus on Cancel.
    const auto confirms = [&](const QString &ask, const QString &yes) {
        find(ask)->forceActiveFocus(Qt::TabFocusReason);
        for (const bool controller : {false, true}) {
            press(Qt::Key_Return, controller);
            CHECK(find(yes) && focused() == "Cancel");
            press(Qt::Key_Return, controller);
            CHECK(!find(yes) && focused() == ask);
        }
        for (const double part : {0.03, 0.5, 0.97}) {
            settle();
            const QPoint point =
                find(ask)->mapToScene(QPointF(find(ask)->width() * part, find(ask)->height() / 2)).toPoint();
            click(point);
            CHECK(find(yes) && focused() == "Cancel");
            click(point, true);
            CHECK(!find(yes) && focused() == ask);
        }
        press(Qt::Key_Return);
        press(Qt::Key_Left);
        CHECK(focused() == yes);
        press(Qt::Key_Right);
        CHECK(focused() == "Cancel");
    };
    section(6);
    confirms("Clear…", "Clear cache");
    const QString cachePath = base + "/XDG_CACHE_HOME/rpxrecomp/latte/vulkan";
    write(cachePath, "not a directory");
    press(Qt::Key_Left);
    press(Qt::Key_Return);
    CHECK(find("Could not clear the shader cache.") && focused() == "Clear…" && QFileInfo(cachePath).isFile());
    QFile::remove(cachePath);
    write(cachePath + "/shader", "compiled data");
    press(Qt::Key_Return);
    press(Qt::Key_Left);
    press(Qt::Key_Return);
    CHECK(!find("Could not clear the shader cache.") && find("Empty") && !QFileInfo::exists(cachePath));
    settings(kFirst);
    const auto modFolders = [&] { return QDir(base + "/nand/mods").entryList(QDir::Dirs | QDir::NoDotAndDotDot); };
    confirms("Remove…", "Remove");
    press(Qt::Key_Escape);
    CHECK(!find("Remove") && focused() == "Remove…" && modFolders() == QStringList({"Extra", "Faster", "Slower"}));
    press(Qt::Key_Return);
    press(Qt::Key_Left);
    press(Qt::Key_Return);
    CHECK(modFolders() == QStringList({"Faster", "Slower"}) && !find("Extra") && find("Faster"));
}

void WindowTest::unreadableModsFolder() {
    // A mods folder that cannot be read is named in place of the mods, until it can be read again.
    const QString folder = base + "/nand/mods";
    open(0);
    CHECK(QFile::rename(folder, folder + "-away"));
    write(folder, "a file");
    settings(kFirst);
    CHECK(find("The mods folder " + folder + " cannot be read because of the error \"Not a directory\"."));
    CHECK(!find("No mods") && !find("Faster") && find("Find mods"));
    // Adding a mod fails for the same cause, which is not shown twice.
    auto *store = window.engine()->singletonInstance<ModStore *>("Cafe.Ui", "ModStore");
    CHECK(!store->importMod(folder + "-away/Faster") && store->status() == store->folderProblem());
    QTest::qWait(50);
    CHECK(!find(store->status()) && find(store->folderProblem() + "."));
    press(Qt::Key_Escape);
    CHECK(!find("Find mods"));
    CHECK(QFile::remove(folder) && QFile::rename(folder + "-away", folder));
    settings(kFirst);
    CHECK(find("Faster") && find("1 of 1 enabled"));
}

void WindowTest::logView() {
    // The log and its buttons are reached and scrolled with the arrow keys alone.
    logs = window.engine()->singletonInstance<LogModel *>("Cafe.Ui", "LogModel");
    const auto print = [](int lines) {
        LogCapture capture;
        for (int i = 0; i < lines; ++i) std::fprintf(stderr, "line %d\n", i);
    };
    open(4);
    print(100);
    QQuickItem *log = with("following", true);
    CHECK(log && logs->totalCount() >= 100 && log->property("atYEnd").toBool());
    const auto top = [&] { return log->property("contentY").toDouble(); };
    press(Qt::Key_Right, true);
    QQuickItem *filter = window.activeFocusItem();
    CHECK(filter->property("placeholderText") == "Filter logs…");
    press(Qt::Key_Right, true);
    CHECK(focused().startsWith("Errors"));
    press(Qt::Key_Right, true);
    CHECK(focused() == "Copy");
    press(Qt::Key_Right, true);
    CHECK(focused() == "Clear");
    press(Qt::Key_Down, true);
    CHECK(log->hasActiveFocus());
    double before = top();
    press(Qt::Key_Up, true);
    CHECK(log->hasActiveFocus() && top() < before && !log->property("following").toBool());
    press(Qt::Key_Down, true);
    CHECK(log->hasActiveFocus() && log->property("following").toBool());
    filter->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Down, true);
    CHECK(log->hasActiveFocus());
    // Holding Up stops at the top.
    for (int i = 0; i < 40; ++i) send(Qt::Key_Up, true, i > 0);
    CHECK(log->hasActiveFocus() && log->property("atYBeginning").toBool());
    press(Qt::Key_Up);
    CHECK(filter->hasActiveFocus());
    for (int i = 0; i < 40; ++i) QMetaObject::invokeMethod(log, "scrollLines", QVariant(3));
    CHECK(log->property("following").toBool());
    // Right moves the cursor while there is text after it.
    filter->forceActiveFocus(Qt::TabFocusReason);
    logs->setFilter("line 1");
    filter->setProperty("cursorPosition", 5);
    press(Qt::Key_Right);
    CHECK(filter->hasActiveFocus() && filter->property("cursorPosition") == 6);
    press(Qt::Key_Right);
    CHECK(focused().startsWith("Errors"));
    press(Qt::Key_Left);
    CHECK(filter->hasActiveFocus());
    logs->setFilter("");
    QTest::qWait(50);
    // Dragging the scroll bar up stops following the newest line, and Clear follows it again.
    QQuickItem *bar = with("minimumSize", 0.08, log);
    CHECK(bar && log->property("atYEnd").toBool());
    const auto along = [&](double part) {
        return bar->mapToScene(QPointF(bar->width() / 2, bar->height() * part)).toPoint();
    };
    QTest::mousePress(view, Qt::LeftButton, {}, along(0.95));
    for (const double part : {0.8, 0.6, 0.5}) QTest::mouseMove(view, along(part), 20);
    before = top();
    print(1);
    QTest::qWait(50);
    CHECK(!log->property("atYEnd").toBool() && qAbs(top() - before) < 1);
    QTest::mouseRelease(view, Qt::LeftButton, {}, along(0.5));
    before = top();
    print(1);
    QTest::qWait(50);
    CHECK(!log->property("atYEnd").toBool() && qAbs(top() - before) < 1);
    click(find("Clear"));
    CHECK(logs->totalCount() == 0);
    print(100);
    QTest::qWait(50);
    CHECK(log->property("atYEnd").toBool());
}

void WindowTest::librarySearch() {
    // Enter in the search goes to the found game's Play. Closing the search keeps that game selected and in view.
    std::vector<QByteArray> folders;
    std::vector<CafeUiTitle> many(titles, titles + 2);
    for (int i = 10; i < 90; ++i) {
        folders.push_back((base + "/meta/" + QString::number(i)).toUtf8());
        write(folders.back() + "/meta.xml",
              "<menu><longname_en>Game " + QByteArray::number(i) + "</longname_en></menu>");
    }
    for (size_t i = 0; i < folders.size(); ++i) many.push_back({0x0005000010000010 + i, folders[i].constData(), ""});
    TitleLibrary::setTitles(many.data(), uint32_t(many.size()));
    open(0);
    // Y on a controller opens the settings of any selected game, and says so.
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kFirst)));
    scrollerOf(window.contentItem())->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Right, true);
    const QVariant next = shell->property("selectedId");
    CHECK(next != kFirst && with("text", "Y"));
    press(Qt::Key_Menu, true);
    CHECK(shell->property("page") == 1 && shell->property("selectedId") == next);
    press(Qt::Key_Back, true);
    CHECK(shell->property("page") == 0 && shell->property("selectedId") == next && focused() == "Game settings");
    press(Qt::Key_Up);
    CHECK(!with("text", "Y"));
    const auto inView = [&] {
        QQuickItem *covers = scrollerOf(window.contentItem()), *cell = with("titleId", kSecond, covers);
        const QRectF rect = cell->mapRectToItem(covers, QRectF(0, 0, cell->width(), cell->height()));
        return rect.top() >= 0 && rect.bottom() <= covers->height();
    };
    search("sec");
    CHECK(shell->property("selectedId") == kSecond);
    press(Qt::Key_Return);
    CHECK(focused() == "Play" && started.isEmpty());
    with("placeholderText", "Search")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Escape);
    CHECK(!with("placeholderText", "Search") && with("symbol", "search")->hasActiveFocus());
    CHECK(shell->property("selectedId") == kSecond && inView());
    // Also when the search ended on nothing.
    search("secx");
    CHECK(find("No games found"));
    press(Qt::Key_Return);
    CHECK(with("placeholderText", "Search")->hasActiveFocus());
    click(with("symbol", "search"));
    CHECK(!with("placeholderText", "Search") && shell->property("selectedId") == kSecond && inView());
    TitleLibrary::setTitles(titles, 2);
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kFirst)));
    QTest::qWait(50);
}

void WindowTest::search(const char *text) {
    click(with("symbol", "search"));
    type(text);
}

void WindowTest::libraryNames() {
    // The names sit under the covers in the grid and beside them in the list, also after a switch.
    const auto named = [&](bool list) {
        preferences->set("libraryList", list);
        QTest::qWait(50);
        QQuickItem *cell = with("titleId", kFirst, scrollerOf(window.contentItem())),
                   *name = with("text", "First", cell);
        const QQuickItem *cover = with("name", "First", cell->childItems()[1]);
        CHECK(name && cover && name->height() == name->implicitHeight());
        if (list) CHECK(qAbs(name->y() + name->height() / 2 - cover->y() - cover->height() / 2) < 1);
        else CHECK(name->y() > cover->y() + cover->height() && name->y() + name->height() <= cell->height());
    };
    for (const bool list : {false, true, false, true, false}) named(list);
}

void WindowTest::startAndCancel() {
    // A setting that waits for a restart does not stop a start, and its Restart goes while a title starts.
    CHECK(!find("Restart"));
    preferences->set("vsync", !preferences->values().value("vsync").toBool());
    QTest::qWait(30);
    CHECK(preferences->restartNeeded() && find("Restart"));
    play(true);
    CHECK(started == QStringList{kFirst} && session->starting() && !find("Restart"));
    // A title that has not drawn yet can be canceled, without a question. Pressing Play again does not.
    press(Qt::Key_Return);
    CHECK(session->starting() && !session->stopping() && find("Starting…") && focused() != "Cancel");
    press(Qt::Key_Down);
    CHECK(focused() == "Cancel");
    press(Qt::Key_Return);
    CHECK(stops == 1 && session->stopping() && find("Stopping…") && !find("Cancel")->isEnabled());
    end({});
    CHECK(!session->starting() && !session->stopping() && !find("Cancel") && find("Play")->isEnabled());
    // So can it on the game's own page, and the window's close button does the same.
    QMetaObject::invokeMethod(shell, "openGame", QVariant(QString(kFirst)));
    for (const bool close : {false, true}) {
        find("Play")->forceActiveFocus(Qt::TabFocusReason);
        press(Qt::Key_Return, true);
        CHECK(session->starting() && find("Starting First…") && find("Cancel")->isEnabled() && focused() != "Cancel");
        if (close) window.close();
        else click(find("Cancel"));
        CHECK(session->stopping() && window.isVisible() && !quits);
        end({});
        CHECK(!find("Cancel"));
    }
    QMetaObject::invokeMethod(shell, "closeGame");
    stops = 0;
    started.clear();
    play(true);
    CHECK(started == QStringList{kFirst} && session->starting());
    // The menu hint names the input that started the title, not one used while it loads.
    preferences->noteInput(false);
    guest->show(true);
    QTest::qWait(50);
    CHECK(!session->starting() && find("Press Guide or L3 + R3 for the menu"));
}

void WindowTest::menuOverGame() {
    // The menu opens on Resume. Stopping the title and quitting Cafe are apart and say what they end.
    press(Qt::Key_Escape);
    CHECK(focused() == "Resume");
    press(Qt::Key_Left);
    CHECK(focused() == "Stop game" && find("Quit Cafe"));
    press(Qt::Key_Right);
    CHECK(focused() == "Resume");
    // Escape in a search clears it. Another closes the menu.
    search("sec");
    press(Qt::Key_Escape);
    CHECK(find("Resume") && !with("placeholderText", "Search") && with("symbol", "search")->hasActiveFocus());
    open(4);
    with("placeholderText", "Filter logs…")->forceActiveFocus(Qt::TabFocusReason);
    type("line");
    press(Qt::Key_Escape);
    CHECK(find("Resume") && logs->filter().isEmpty());
    press(Qt::Key_Escape);
    CHECK(!find("Resume"));
    open(0);
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kFirst)));
    press(Qt::Key_Escape);
    CHECK(focused() == "Resume");
    // The game stays under the name of every page, and nothing overlaps in a small window.
    window.resize(760, 480);
    CHECK(window.rootObject()->width() == 760);
    const auto left = [](const QString &text) { return find(text)->mapToScene({}).x(); };
    const auto right = [&](const QString &text) { return left(text) + find(text)->width(); };
    for (const int page : {2, 3, 4, 0}) {
        open(page);
        CHECK(find("Resume") && find("Stop game"));
        CHECK(page != 3 || find("Cafe 1a2b3c4d"));
        CHECK(right("Stop game") <= left("Resume") && right("Resume") <= 760);
        QMetaObject::invokeMethod(shell, "focusTab");
        press(Qt::Key_Right);
        CHECK(!inSidebar() && focused() != "Stop game" && focused() != "Resume");
    }

    // Moving over the covers names the selected title to a screen reader.
    open(0);
    CHECK(QAccessible::queryAccessibleInterface(scrollerOf(window.contentItem()))->text(QAccessible::Description) ==
          "First");
}

void WindowTest::anotherTitle() {
    // Another title can be selected while one runs. Its Play asks first, and Cancel changes nothing.
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kSecond)));
    QTest::qWait(50);
    CHECK(find("Play") && find("Resume") && shell->property("runningId") == kFirst);
    toPlay();
    CHECK(focused() == "Play");
    press(Qt::Key_Return);
    CHECK(find("Play Second?") && focused() == "Cancel" && stops == 0);
    press(Qt::Key_Return);
    CHECK(!find("Play Second?") && focused() == "Play" && stops == 0 && shell->property("selectedId") == kSecond);
    // The dock is for another title than the running one, and its coming and going does not scroll the covers.
    QQuickItem *covers = scrollerOf(window.contentItem());
    const double at = covers->property("contentY").toDouble(),
                 end_at = covers->property("contentHeight").toDouble() - covers->height();
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kFirst)));
    QTest::qWait(50);
    CHECK(!find("Play") && find("Game settings") && find("Resume"));
    CHECK(covers->property("contentY").toDouble() == at &&
          covers->property("contentHeight").toDouble() - covers->height() == end_at);
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kSecond)));
    QTest::qWait(50);
    CHECK(find("Play") && covers->property("contentY").toDouble() == at);
}

void WindowTest::stopAndQuit() {
    // Stop ends the running title and leaves the selection alone.
    QMetaObject::invokeMethod(shell, "focusResume");
    CHECK(focused() == "Resume" && shell->property("selectedId") == kFirst);
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kSecond)));
    press(Qt::Key_Left);
    CHECK(focused() == "Stop game");
    // It asks first, and staying is the default.
    const QString lost = "Progress that is not saved is lost.";
    press(Qt::Key_Return);
    CHECK(find("Stop First?") && find(lost) && focused() == "Keep playing");
    press(Qt::Key_Return);
    CHECK(!find("Stop First?") && stops == 0 && focused() == "Stop game" && shell->property("selectedId") == kSecond);
    // So does quitting, from the menu or over the game. The keys go back to the game.
    QMetaObject::invokeMethod(window.rootObject(), "quit");
    CHECK(find("Quit Cafe?") && find("This stops First.") && find(lost) && focused() == "Keep playing");
    press(Qt::Key_Escape);
    CHECK(!find("Quit Cafe?") && !quits && focused() == "Stop game");
    press(Qt::Key_Escape);
    CHECK(guest->hasActiveFocus());
    QMetaObject::invokeMethod(window.rootObject(), "quit");
    CHECK(find("Quit Cafe?") && focused() == "Keep playing");
    press(Qt::Key_Return);
    CHECK(guest->hasActiveFocus() && !quits);
    QMetaObject::invokeMethod(window.rootObject(), "quit");
    press(Qt::Key_Right);
    CHECK(focused() == "Quit");
    press(Qt::Key_Return);
    CHECK(quits == 1 && stops == 0);
    press(Qt::Key_Escape);
    CHECK(guest->hasActiveFocus());
    // The window's close button stops the game and keeps the window. Until the game is gone, the menu says so
    // and nothing else can be done with it.
    window.close();
    CHECK(window.isVisible() && find("Stop First?") && focused() == "Keep playing" && stops == 0);
    window.close();
    CHECK(window.isVisible() && !find("Stop First?") && stops == 1 && quits == 1 && find("Stopping…"));
    CHECK(!find("Stop game")->isEnabled() && !find("Resume")->isEnabled());
    press(Qt::Key_Escape);
    window.close();
    CHECK(find("Stopping…") && stops == 1 && quits == 1 && !find("Stop First?"));
    CHECK(started.size() == 1);
    // A question goes when the game ends by itself, and the dialog about that has the focus.
    end({});
    session->launch(kFirst, "First");
    started.removeLast();
    guest->show(true);
    QTest::qWait(50);
    window.close();
    CHECK(find("Stop First?"));
    end("The runtime crashed.");
    CHECK(!find("Stop First?") && focused() == "Restart game");
    press(Qt::Key_Escape);
}

void WindowTest::runAs(const QString &name) {
    end({});
    QMetaObject::invokeMethod(window.rootObject(), "launch", QVariant(QString(kFirst)), QVariant(name));
    started.removeLast();
    guest->show(true);
    QTest::qWait(50);
    press(Qt::Key_Escape);
    CHECK(focused() == "Resume" && session->title() == name);
}

void WindowTest::longNames() {
    // However long the two names are, the question keeps its warning and both buttons in a small window, and
    // the names scroll. A dump can hold such names, with spaces or without.
    const auto rename = [&](const QString &name) {
        write(meta[1] + "/meta.xml", "<menu><longname_en>" + name.toUtf8() + "</longname_en></menu>");
        TitleLibrary::setTitles(titles, 2);
        QTest::qWait(30);
    };
    const QString words = QString("Wide Words ").repeated(50), solid(500, 'W');
    const struct {
        QString running, chosen;
    } names[] = {{"First", solid},
                 {"First", words.left(499) + "W"},
                 {solid.left(255), solid.left(255)},
                 {words.left(254) + "W", words.left(254) + "W"},
                 {solid, solid}};
    for (const auto &[running, chosen] : names) {
        runAs(running);
        rename(chosen);
        const auto ask = [&] {
            QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kSecond)));
            QTest::qWait(50);
            toPlay();
            CHECK(focused() == "Play");
            press(Qt::Key_Return);
            CHECK(focused() == "Cancel");
            QTest::qWait(50);
        };
        const auto rect = [](QQuickItem *item) {
            return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
        };
        const QString question = "Play " + chosen + "?", stopping = "This stops " + running + ".",
                      warning = "Progress that is not saved is lost.";
        const int stopsBefore = stops;
        ask();
        CHECK(find(question) && find(stopping) && find(warning));
        QQuickItem *scroller = find(question);
        while (scroller && !scroller->property("contentY").isValid()) scroller = scroller->parentItem();
        CHECK(scroller);
        // All of the names, unshortened, is in what scrolls.
        for (const QString &text : {question, stopping})
            CHECK(!find(text)->property("truncated").toBool() &&
                  find(text)->property("contentWidth").toDouble() <= find(text)->width());
        const QRectF view_box = rect(scroller),
                     dialog = rect(scroller->parentItem()->parentItem()).adjusted(-24, -24, 24, 24);
        CHECK(QRectF(0, 0, 760, 480).contains(dialog) && view_box.height() > 60);
        CHECK(rect(find(warning)).top() >= view_box.bottom());
        for (const char *button : {"Cancel", "Switch game"})
            CHECK(rect(find(button)).top() >= rect(find(warning)).bottom() && dialog.contains(rect(find(button))));
        // The keys reach the end of the names without leaving the button.
        for (int i = 0; i < 20; ++i) press(Qt::Key_Down, i % 2);
        CHECK(focused() == "Cancel" && rect(find(stopping)).bottom() <= view_box.bottom() + 0.5);
        for (int i = 0; i < 20; ++i) press(Qt::Key_Up);
        CHECK(focused() == "Cancel" && rect(find(question)).top() >= view_box.top() - 0.5);
        // Cancel, by its key and by the button.
        press(Qt::Key_Escape);
        CHECK(!find(question) && focused() == "Play" && stops == stopsBefore);
        ask();
        press(Qt::Key_Return);
        CHECK(!find(question) && focused() == "Play" && stops == stopsBefore);
        // Confirm.
        ask();
        press(Qt::Key_Right);
        CHECK(focused() == "Switch game");
        press(Qt::Key_Return);
        CHECK(!find(question) && stops == stopsBefore + 1 &&
              window.rootObject()->property("pendingLaunchId") == kSecond);
        CHECK(find("Switching to " + chosen + "…") && !find("Resume")->isEnabled() && !find("Play")->isEnabled());
        window.rootObject()->setProperty("pendingLaunchId", "");
    }
    rename("Second");
    runAs("First");
}

void WindowTest::drop(const QString &folder) {
    QMimeData data;
    data.setUrls({QUrl::fromLocalFile(base + folder)});
    QDragEnterEvent enter(QPoint(400, 300), Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&window, &enter);
    QDropEvent event(QPointF(400, 300), Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&window, &event);
    QTest::qWait(50);
}

void WindowTest::modsWhileRunning() {
    // While it runs, mods wait and say why, for a drop too.
    write(base + "/new/mod.toml", QByteArray("[mod]\nname = \"Dropped\"\ntitle_ids = [\"") + kSecond + "\"]\n");
    settings(kFirst);
    CHECK(find("Faster") && !find("Slower") && find("Stop First to add or change mods.") &&
          !find("Add mod")->isEnabled());
    settings(kSecond);
    CHECK(find("Slower") && !find("Faster") && !find("Add mod")->isEnabled() && find("Resume") && find("Play"));
    drop();
    CHECK(find("Stop First to add games or mods") && !find("Dropped"));

    // The title ends while its Resume has the focus, which goes to the page's own title.
    QMetaObject::invokeMethod(shell, "focusResume");
    CHECK(focused() == "Resume");
    end({});
    CHECK(!find("Resume") && focused() == "Play" && find("Add mod")->isEnabled() &&
          !find("Stop First to add or change mods."));
    drop();
    CHECK(find("Dropped") && find("Slower") && !find("Faster"));
    // How that went is only for this visit to the page.
    CHECK(find("Imported Dropped"));
    open(0);
    settings(kFirst);
    CHECK(find("Faster") && !find("Imported Dropped"));
}

QString WindowTest::detail(const QString &row) {
    return find(row)->parentItem()->childItems()[1]->property("text").toString();
}

void WindowTest::saves(const char *id) { settings(id, 2); }

void WindowTest::saveBackups() {
    // A backup of one title's saves says how it went for that title only, also while it runs.
    const QString none = "This game has no saves yet", copies = "Copy this game's saves into a dated archive";
    write(base + "/nand/mlc/usr/save/00050000/10000001/user/save.dat", "x");
    saves(kFirst);
    CHECK(detail("Back up saves") == copies);
    nand->backupSaves(kFirst, "First");
    CHECK(nand->busy() && detail("Back up saves") == "Working…");
    saves(kSecond);
    CHECK(detail("Back up saves") == none);
    CHECK(QTest::qWaitFor([&] { return !nand->busy(); }, 5000) && nand->succeeded() && nand->backupId() == kFirst);
    CHECK(detail("Back up saves") == none);
    // Away from its row, a message names the game.
    CHECK(find("Backed up the saves of First"));
    write(base + "/nand/mlc/usr/save/00050000/10000002/user/save.dat", "x");
    // It goes at once where the row says it, so leaving again right away does not bring it back.
    const QQuickItem *message = find("Backed up the saves of First")->parentItem();
    settings(kFirst, 2, 0);
    const double shown = message->opacity(); // CHECK would wait until it has faded
    CHECK(shown == 0);
    QTest::qWait(50);
    CHECK(detail("Back up saves") == nand->result() && nand->result().startsWith("Backed up today, "));
    saves(kSecond);
    CHECK(detail("Back up saves") == copies);
    // It stays while the next backup runs, and goes when the row here has an outcome.
    nand->backupSaves(kFirst, "First");
    CHECK(QTest::qWaitFor([&] { return !nand->busy() && find("Backed up the saves of First"); }, 5000));
    nand->backupSaves(kSecond, "Second");
    CHECK(nand->busy() && find("Backed up the saves of First"));
    CHECK(QTest::qWaitFor([&] { return !nand->busy(); }, 5000) && detail("Back up saves") == nand->result());
    CHECK(!find("Backed up the saves of First") && !find("Backed up the saves of Second"));
    // Nor is it the outcome of backing up every title's saves.
    open(2);
    CHECK(detail("Saves") == "Not backed up yet");
    nand->backupSaves();
    CHECK(QTest::qWaitFor([&] { return !nand->busy(); }, 5000) && detail("Saves") == nand->result());
    // The row says it, so no message does.
    CHECK(!find("Backed up every game's saves"));
    saves(kFirst);
    CHECK(detail("Back up saves") == copies);
}

void WindowTest::restoreBackup() {
    // With a controller alone: the question starts on Cancel, and the focus stays on the page after either answer.
    CHECK(QTest::qWaitFor(
        [&] { return find("No backups yet. Backups of this game appear here, and you can go back to any of them."); },
        5000));
    builder = [&] {
        QFile file(base + "/repo/target/release/rpxrecomp");
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }();
    write(
        base + "/repo/target/release/rpxrecomp",
        "#!/bin/sh\nif [ $2 = backups ]; then echo 'game\tFirst 2020-02-03 04-05-06.tar.gz'; else sleep 0.2; echo \"$3\" >> '" +
            base.toUtf8() + "/restored'; fi\n",
        true);
    nand->listBackups(kFirst);
    CHECK(QTest::qWaitFor([&] { return find("February 3, 2020, 04:05"); }, 5000));
    for (int i = 0; i < 12 && focused() != "Restore…"; ++i) press(Qt::Key_Down, true);
    CHECK(focused() == "Restore…");
    press(Qt::Key_Return, true);
    CHECK(QTest::qWaitFor([&] { return focused() == "Cancel"; }, 2000));
    CHECK(plain("This replaces all saves of First, for every user."));
    press(Qt::Key_Return, true);
    CHECK(QTest::qWaitFor([&] { return focused() == "Restore…"; }, 2000) && !nand->busy());
    press(Qt::Key_Return, true);
    CHECK(QTest::qWaitFor([&] { return focused() == "Cancel"; }, 2000));
    press(Qt::Key_Right, true);
    CHECK(focused() == "Back up and restore");
    press(Qt::Key_Return, true);
    CHECK(nand->busy() && nand->job() == "restore" && find("Restoring…"));
    CHECK(QTest::qWaitFor([&] { return !nand->busy(); }, 5000) && nand->succeeded() && find(nand->result()));
    CHECK(QTest::qWaitFor(
        [&] {
            return view->activeFocusItem() && view->activeFocusItem()->property("label") == "Game settings section";
        },
        2000));
    CHECK(QFile::exists(base + "/restored"));
    // The outcome is this title's only.
    saves(kSecond);
    CHECK(!find(nand->result()));
}

void WindowTest::gameUpdate() {
    // A game's update: a check, the keys, the download and its outcome, with one button that keeps the focus.
    const QString answer = base + "/newest";
    write(answer, "none");
    write(base + "/repo/target/release/rpxrecomp",
          ("#!/bin/sh\n[ $2 = newest ] && exec cat '" + answer +
           "'\n[ $2 = update ] || exit 1\n"
           "echo 'rpx-progress: download 100 400' >&2\nwhile [ -e '" +
           base + "/hold' ]; do sleep 0.05; done\necho 'no space left' >&2\nexit 1\n")
              .toUtf8(),
          true);
    write(base + "/nand/mlc/usr/title/0005000e/10000001/code/app.xml",
          "<app><title_version>0030</title_version></app>");
    settings(kFirst, 3);
    const auto checked = [&](const char *button, const QString &text) {
        find("Check for update")->forceActiveFocus(Qt::TabFocusReason);
        press(Qt::Key_Return, true);
        CHECK(QTest::qWaitFor([&] { return detail("Update") == text; }, 5000) && focused() == button);
    };
    CHECK(detail("Update") == "Version 48 installed");
    checked("Check for update", "Version 48 installed. Nintendo's server has no update for this game.");
    write(answer, "48 400000000");
    checked("Check for update", "Version 48 installed, which is the newest.");
    write(answer, "64 400000000");
    checked(
        "Choose otp.bin…",
        "Version 48 installed, 64 available. The download needs the file otp.bin from your Wii U. Cafe only reads it.");
    const QString keys = nand->keysPath();
    write(base + "/keys.bin", QByteArray(1024, 'k'));
    nand->setKeysPath(base + "/keys.bin");
    const QString newer = "Version 48 installed, 64 available. Downloads " +
                          QLocale().formattedDataSize(400000000, 0, QLocale::DataSizeSIFormat) +
                          ", then compiles the game again.";
    CHECK(detail("Update") == newer && focused() == "Update");
    open(2);
    CHECK(detail("Games").endsWith(". First has an update."));
    settings(kSecond, 3);
    CHECK(detail("Update") == "Version 0 installed" && find("Check for update"));
    settings(kFirst, 3);
    write(base + "/hold", "");
    with("primary", "true", find("Update")->parentItem()->parentItem())->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return, true);
    CHECK(QTest::qWaitFor([&] { return detail("Update") == "Downloading the update, 100 of 400 MB, 25%"; }, 5000) &&
          focused() == "Show progress");
    press(Qt::Key_Return, true);
    CHECK(QTest::qWaitFor([&] { return focused() == "Hide"; }, 2000) && find("Updating First"));
    press(Qt::Key_Escape);
    CHECK(QTest::qWaitFor([&] { return focused() == "Play"; }, 2000));
    find("Show progress")->forceActiveFocus(Qt::TabFocusReason);
    QFile::remove(base + "/hold");
    CHECK(QTest::qWaitFor([&] { return !nand->busy(); }, 5000) &&
          detail("Update") == "Could not update First: no space left\n" + newer);
    CHECK(focused() == "Update" && !find(nand->result()));
    nand->setKeysPath(keys);
    CHECK(QDir(base + "/nand/mlc/usr/title/0005000e").removeRecursively());
    write(base + "/repo/target/release/rpxrecomp", builder, true);
}

void WindowTest::gameOptions() {
    // One game's options, with a controller alone. The page opens on them.
    open(0);
    QMetaObject::invokeMethod(shell, "openGame", QVariant(QString(kFirst)));
    QTest::qWait(50);
    const auto held = [&] {
        return view->activeFocusItem() ? view->activeFocusItem()->property("label").toString() : QString();
    };
    CHECK(held() == "Game settings section" &&
          find("Shared follows Settings. Any other choice is only for this game."));
    CHECK(detail("Renderer mode") == "Performance, from Settings. Try Accurate if its graphics look wrong.");
    window.resize(760, 480);
    QStringList met;
    for (int i = 0; i < 6; ++i) {
        press(Qt::Key_Down, true);
        met << held();
    }
    CHECK(met == QStringList({"Renderer mode", "Internal resolution", "Exact multiply-add", "Fast shader math",
                              "GamePad screen", "Motion input"}));
    // Nothing of its own, so there is nothing to give back.
    CHECK(preferences->games().isEmpty() && !find("Share all")->isEnabled());
    press(Qt::Key_Right, true);
    CHECK(preferences->games()[kFirst].toMap() == QVariantMap({{"motion", 0}}) &&
          detail("Motion input") == "Only for this game. Settings has Auto.");
    for (int i = 0; i < 5; ++i) press(Qt::Key_Up, true);
    CHECK(held() == "Renderer mode");
    press(Qt::Key_Right, true);
    CHECK(preferences->integer("rendererMode") == 1 &&
          detail("Renderer mode").startsWith("Only for this game. Settings has Performance."));
    CHECK(find("2 options are only for this game"));
    // Another game keeps the shared values.
    settings(kSecond, 0);
    CHECK(detail("Renderer mode").startsWith("Performance, from Settings.") &&
          find("Every option of this game is shared"));
    // Settings says why a change there does nothing to the running game.
    settings(kFirst, 0);
    runAs("First");
    CHECK(preferences->runningTitle() == kFirst && preferences->effective("rendererMode") == 0);
    section(1);
    CHECK(detail("Renderer mode").endsWith(" First has its own choice: Accurate."));
    CHECK(!detail("Internal resolution").contains("own choice"));
    // It starts another. What applies at once is that one's, and what was read at the start stays.
    preferences->setFor(kFirst, "safeMode", true);
    CHECK(!preferences->games()[kFirst].toMap().contains("safeMode"));
    section(6);
    CHECK(!detail("Compatibility mode").contains("own choice"));
    section(1);
    preferences->setFor(kFirst, "exactMultiplyAdd", true);
    preferences->setFor(kSecond, "exactMultiplyAdd", false);
    reported = 0x0005000010000002;
    session->refresh();
    QTest::qWait(30);
    CHECK(preferences->runningTitle() == kSecond && preferences->startedTitle() == kFirst &&
          !detail("Renderer mode").contains("own choice"));
    CHECK(detail("Exact multiply-add").endsWith(" First has its own choice: On."));
    // Also when the first one is no longer in the library.
    TitleLibrary::setTitles(titles + 1, 1);
    QTest::qWait(30);
    CHECK(detail("Exact multiply-add").endsWith(" First has its own choice: On."));
    TitleLibrary::setTitles(titles, 2);
    QTest::qWait(30);
    section(1);
    reported = 0;
    preferences->shareFor(kFirst, "exactMultiplyAdd");
    preferences->shareFor(kSecond);
    end({});
    CHECK(preferences->runningTitle().isEmpty() && preferences->effective("rendererMode") == 1);
    CHECK(!detail("Renderer mode").contains("own choice"));
    settings(kFirst, 0);
    press(Qt::Key_Down, true);
    press(Qt::Key_Left, true);
    CHECK(!preferences->games()[kFirst].toMap().contains("rendererMode") && find("1 option is only for this game"));
    for (int i = 0; i < 12 && focused() != "Share all"; ++i) press(Qt::Key_Down, true);
    CHECK(focused() == "Share all");
    press(Qt::Key_Return, true);
    CHECK(preferences->games().isEmpty() && held() == "Game settings section");
}

void WindowTest::rowNavigation() {
    // Up and Down go from row to row, and Left and Right within one. The place in the row stays where the next has it.
    open(2);
    const auto named = [&] {
        QQuickItem *item = view->activeFocusItem();
        QAccessibleInterface *interface = item ? QAccessible::queryAccessibleInterface(item) : nullptr;
        return interface ? interface->text(QAccessible::Name) : QString();
    };
    find("Back up")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Down, true);
    CHECK(named() == "Show in files, console storage");
    press(Qt::Key_Up, true);
    CHECK(focused() == "Show backups");
    press(Qt::Key_Right, true);
    CHECK(focused() == "Back up");
    press(Qt::Key_Right, true);
    CHECK(focused() == "Back up");
    press(Qt::Key_Left, true);
    CHECK(focused() == "Show backups");
    press(Qt::Key_Up, true);
    CHECK(focused() == "Open Library");
    press(Qt::Key_Left, true);
    CHECK(inSidebar());
    // A row that is scrolled under the tabs is not beside them.
    section(0);
    QQuickItem *tabs = with("label", "Settings section"), *first = with("label", "Fullscreen"), *page = first;
    while (!page->property("contentY").isValid()) page = page->parentItem();
    tabs->forceActiveFocus(Qt::TabFocusReason);
    page->setProperty("contentY", page->property("contentY").toReal() + centerOf(first).y() - centerOf(tabs).y());
    QTest::qWait(30);
    CHECK(centerOf(first).y() == centerOf(tabs).y());
    press(Qt::Key_Down, true);
    CHECK(first->hasActiveFocus());
}

void WindowTest::stripAndBackLink() {
    // Add game says why it cannot.
    open(0);
    runAs("First");
    click(find("Add game"));
    CHECK(find("Stop First to add games or mods"));
    end({});
    // While a game starts, the strip is about that one, whichever is selected.
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kSecond)));
    QMetaObject::invokeMethod(window.rootObject(), "launch", QVariant(QString(kFirst)), QVariant(QString("First")));
    started.removeLast();
    QTest::qWait(50);
    CHECK(shell->property("selectedId") == kSecond && find("Starting First…"));
    CHECK(find("Starting First…")->parentItem()->childItems()[0]->property("text") == "First");
    press(Qt::Key_Menu, true);
    CHECK(shell->property("page") == 1 && shell->property("selectedId") == kFirst);
    end({});
    window.resize(1280, 720);
    settings(kSecond);
    // The outline around the back link, 2 pixels wide and 2 away, does not cover what follows.
    const QQuickItem *backLink = with("symbol", "back");
    CHECK(find("/")->x() >= backLink->x() + backLink->width() + 4);
    // Back goes to the same title in the Library.
    press(Qt::Key_Back, true);
    CHECK(focused() == "Game settings" && shell->property("page") == 0 && shell->property("selectedId") == kSecond);
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kFirst)));
    QTest::qWait(50);
    play(true);
    CHECK(started == QStringList({kFirst, kFirst}));
    started.removeLast();
    preferences->noteInput(false);
    guest->show(true);
    QTest::qWait(50);
    press(Qt::Key_Escape);
    CHECK(focused() == "Resume");
    window.resize(1280, 720);
    CHECK(focused() == "Resume");
    press(Qt::Key_Escape);
    CHECK(!find("Resume") && !find("Press Guide or L3 + R3 for the menu"));
}

void WindowTest::missingHomeMenu() {
    // HOME without a HOME Menu opens Cafe's menu and says why, or only opens it when no title is named.
    session->missing(0x000500301001010A, true);
    CHECK(focused() == "Resume" && find("000500301001010a is not in the console storage."));
    press(Qt::Key_Escape);
    session->missing(0, true);
    CHECK(focused() == "Resume");
    press(Qt::Key_Escape);
    // What the title itself opens leaves it in front, HOME Menu of any region included.
    session->missing(0x000500301001710A, false);
    QTest::qWait(50);
    CHECK(!find("Resume") && find("000500301001710a is not in the console storage."));
    for (const uint64_t id : {0x000500301001010Aull, 0x000500301001020Aull}) {
        session->missing(id, false);
        QTest::qWait(50);
        CHECK(!find("Resume") &&
              find(qPrintable(
                  QString("This needs %1, which is not in the console storage.").arg(id, 16, 16, QChar('0')))));
    }
    session->missing(0x000500301001010A, false, 0x000500301001210A);
    QTest::qWait(50);
    CHECK(!find("Resume") && find("000500301001210a needs 000500301001010a, which is not in the console storage."));
}

void WindowTest::hold_build(bool on) {
    if (on) write(base + "/hold", "");
    else QFile::remove(base + "/hold");
}

void WindowTest::request() {
    compiled = false;
    answers.clear();
    session->compile(kWanted);
    CHECK(nand->busy() && find("Getting Second ready") && focused() == "Hide" && answers.empty());
}

void WindowTest::answered(CafeUiCompiled outcome) {
    CHECK(!nand->busy() && !answers.empty());
    QTest::qWait(50);
    CHECK(answers.size() == 1 && answers[0] == std::pair(kWanted, outcome) && started.size() == runs);
}

void WindowTest::back_in_guest() {
    CHECK(!find("Getting Second ready") && !find("Resume") && window.activeFocusItem() == guest);
}

QString WindowTest::status() { return detail("System software"); }

void WindowTest::compileRequest() {
    // The running title starts a game that is not compiled. It is compiled at once, over the held picture, and
    // the running title hears how that went. No new run starts.
    write(base + "/nand/mlc/usr/title/00050000/10000002/code/app.xml", "<app/>");
    // Its files are those recorded when it was added.
    write(base + "/nand/nand.json", "{\"seed\":{\"files\":{\"mlc/usr/title/00050000/10000002/code/app.xml\":\"" +
                                        QCryptographicHash::hash("<app/>", QCryptographicHash::Sha256).toHex() +
                                        "\"}}}");
    compiled = false;
    NandStore::isReady = [&](const QString &) { return compiled; };
    NandStore::onTitlesBuilt = [&] { compiled = !QFile::exists(base + "/hold") && !QFile::exists(base + "/broken"); };
    runs = started.size(), stopped = stops;
    hold_build(true);
    request();
    CHECK(!find("Resume") && !find("Play"));
    hold_build(false);
    answered(CAFE_UI_COMPILED);
    back_in_guest();
    // Cancel in the popup.
    hold_build(true);
    request();
    press(Qt::Key_Left);
    CHECK(focused() == "Cancel");
    press(Qt::Key_Return);
    answered(CAFE_UI_NOT_COMPILED);
    back_in_guest();
    CHECK(find("Second was not compiled, so it did not start."));
    // Hidden, it goes on, and Cafe's menu opens and closes over it.
    request();
    press(Qt::Key_Return);
    back_in_guest();
    CHECK(nand->busy() && find("Second starts when it is compiled."));
    press(Qt::Key_Escape);
    CHECK(focused() == "Resume" && nand->busy());
    press(Qt::Key_Escape);
    CHECK(!find("Resume") && nand->busy() && answers.empty());
    hold_build(false);
    answered(CAFE_UI_COMPILED);
    back_in_guest();
    // A build that fails tells so, also when it was hidden, and leads to the logs.
    for (const bool hide : {false, true}) {
        write(base + "/broken", "");
        hold_build(true);
        request();
        if (hide) press(Qt::Key_Return);
        hold_build(false);
        answered(CAFE_UI_NOT_COMPILED);
        CHECK(find("Could not get Second ready") && focused() == "Close" && find("Open Logs"));
        if (hide) {
            press(Qt::Key_Return);
        } else {
            click(find("Open Logs"));
            CHECK(find("Resume") && shell->property("page") == 4);
            shell->setProperty("page", 0);
            press(Qt::Key_Escape);
        }
        CHECK(!find("Could not get Second ready"));
        back_in_guest();
        QFile::remove(base + "/broken");
    }
    // Stopping the title from Cafe's menu ends the build, and nobody waits for it any more.
    hold_build(true);
    request();
    press(Qt::Key_Return);
    press(Qt::Key_Escape);
    CHECK(focused() == "Resume");
    press(Qt::Key_Left);
    CHECK(focused() == "Stop game");
    press(Qt::Key_Return);
    CHECK(focused() == "Keep playing" && nand->busy());
    press(Qt::Key_Right);
    press(Qt::Key_Return);
    CHECK(stops == stopped + 1 && session->compilingId().isEmpty() && !nand->busy() && !nand->succeeded());
    end({});
    CHECK(answers.empty() && !find("Could not get Second ready"));
    // So does the end of the title while the popup is up, which leaves the library.
    session->launch(kFirst, "First");
    started.removeLast();
    guest->show(true);
    QTest::qWait(50);
    request();
    end("The runtime crashed.");
    CHECK(!nand->busy() && answers.empty() && !find("Getting Second ready") && focused() == "Restart game");
    press(Qt::Key_Escape);
    // Quitting asks first, as for every build.
    session->launch(kFirst, "First");
    started.removeLast();
    guest->show(true);
    QTest::qWait(50);
    request();
    QMetaObject::invokeMethod(window.rootObject(), "quit");
    CHECK(find("Quit Cafe?") && focused() == "Keep playing");
    press(Qt::Key_Return);
    CHECK(nand->busy() && answers.empty() && focused() == "Hide");
    hold_build(false);
    answered(CAFE_UI_COMPILED);
    back_in_guest();
}

void WindowTest::compileShaders() {
    // Its shaders follow its code, unless the user turned that off. Canceling keeps the game.
    const auto shaders_run = [&] { return QFile::exists(base + "/prepared"); };
    QFile::remove(NandStore::program); // the running one stays open
    write(NandStore::program,
          ("#!/bin/sh\ntouch " + base + "/prepared\ntrap 'exit 130' TERM\necho 'compile 1/4'\nwhile [ -e " + base +
           "/shaders ]; do sleep 0.02; done\n")
              .toUtf8(),
          true);
    nand->programReplaced();
    NandStore::shaderEnvironment = Preferences::shaderEnvironment;
    preferences->set("prepareShaders", false);
    hold_build(true);
    request();
    hold_build(false);
    answered(CAFE_UI_COMPILED);
    CHECK(!shaders_run());
    preferences->set("prepareShaders", true);
    hold_build(true);
    request();
    hold_build(false);
    answered(CAFE_UI_COMPILED);
    CHECK(shaders_run());
    write(base + "/shaders", "");
    hold_build(true);
    request();
    hold_build(false);
    CHECK(QTest::qWaitFor([&] { return nand->progressPercent() == 32; }, 5000));
    CHECK(find("Part 2 of 2: shaders") && find("Preparing shaders, 1 of 4") && find("32%"));
    CHECK(find("If you cancel, the game stays compiled."));
    press(Qt::Key_Left);
    CHECK(focused() == "Cancel");
    press(Qt::Key_Return);
    answered(CAFE_UI_NOT_COMPILED);
    back_in_guest();
    CHECK(find("Canceled. Second is compiled, but it did not start."));
    QFile::remove(base + "/shaders");
    NandStore::shaderEnvironment = {};
    link("cafe");
    nand->programReplaced();
}

void WindowTest::queuedRequest() {
    // The running title waits behind another build. Canceling that build does not answer its request.
    hold_build(true);
    nand->rebuildTitle(kFirst, "First");
    CHECK(nand->tasks().size() == 1 && !find("Hide"));
    QMetaObject::invokeMethod(window.rootObject(), "quit");
    CHECK(find("Quit Cafe?") &&
          find("First is still compiling. If you quit, it starts over next time. Finished builds are kept."));
    press(Qt::Key_Return);
    const int firstTask = nand->tasks().first().toMap().value("key").toInt();
    answers.clear();
    compiled = false;
    session->compile(kWanted);
    CHECK(nand->tasks().size() == 2 && answers.empty() && nand->job() == "rebuild" && !find("Getting Second ready"));
    CHECK(find("Second is queued and will start when it is ready."));
    const int queuedTask = nand->tasks().last().toMap().value("key").toInt();
    nand->cancelTask(queuedTask);
    CHECK(nand->tasks().size() == 1 && nand->job() == "rebuild" && answers.size() == 1 &&
          answers.front() == std::pair(kWanted, CAFE_UI_NOT_COMPILED));
    answers.clear();
    session->compile(kWanted);
    CHECK(nand->tasks().size() == 2 && answers.empty());
    nand->cancelTask(firstTask);
    CHECK(nand->tasks().size() == 1 && answers.empty() && find("Getting Second ready") && focused() == "Hide");
    hold_build(false);
    answered(CAFE_UI_COMPILED);
    back_in_guest();
}

void WindowTest::changedFiles() {
    // A game whose files are not the recorded ones is only compiled when the user says so. Staying as it is,
    // by any way out of the question, answers the waiting title.
    const QString recorded = base + "/nand/mlc/usr/title/00050000/10000002/code/app.xml";
    const QString changed = "The game's files changed since it was added, or Cafe has no record of them.";
    const auto held_question = [&] {
        compiled = false;
        answers.clear();
        session->compile(kWanted);
        CHECK(find("Compile Second?") && find(changed) && focused() == "Don't compile" && !nand->busy() &&
              answers.empty());
    };
    write(recorded, "<app>changed</app>");
    for (const Qt::Key way : {Qt::Key_Return, Qt::Key_Escape, Qt::Key_Back}) {
        held_question();
        press(way, way == Qt::Key_Back);
        answered(CAFE_UI_NOT_COMPILED);
        CHECK(!find("Compile Second?") && window.activeFocusItem() == guest);
        CHECK(find("Second was not compiled, so it did not start."));
    }
    held_question();
    press(Qt::Key_Right);
    CHECK(focused() == "Compile anyway");
    hold_build(true);
    press(Qt::Key_Return);
    CHECK(nand->busy() && find("Getting Second ready") && focused() == "Hide" && answers.empty());
    hold_build(false);
    answered(CAFE_UI_COMPILED);
    back_in_guest();
    // Without a record, too.
    write(recorded, "<app/>");
    write(base + "/nand/nand.json", "{}");
    held_question();
    // Another question in its place answers it.
    QMetaObject::invokeMethod(window.rootObject(), "quit");
    CHECK(find("Quit Cafe?") && !find("Compile Second?") && focused() == "Keep playing");
    answered(CAFE_UI_NOT_COMPILED);
    press(Qt::Key_Return);
    // Nobody waits once the title ends, and the question goes with it.
    held_question();
    end("The runtime crashed.");
    CHECK(!find("Compile Second?") && answers.empty() && !nand->busy() && focused() == "Restart game");
    press(Qt::Key_Escape);
    session->launch(kFirst, "First");
    started.removeLast();
    guest->show(true);
    QTest::qWait(50);
    NandStore::isReady = {};
    NandStore::onTitlesBuilt = {};
}

void WindowTest::crashAndRefusal() {
    // The dialog keeps the focus after the guest's last frame, and its button starts the title again.
    end("The runtime crashed.");
    CHECK(focused() == "Restart game" && !find("Resume"));
    press(Qt::Key_Return);
    CHECK(started == QStringList({kFirst, kFirst}) && session->starting());
    guest->show(true);
    QTest::qWait(50);
    CHECK(find("Press Esc for the menu"));
    // The hint goes with the title.
    end("The runtime crashed.");
    CHECK(!find("Press Esc for the menu"));
    press(Qt::Key_Back, true);
    CHECK(!find("Restart game") && started.size() == 2 && find("Restart"));

    // A title the console software refused is not offered again there. Play still starts it.
    session->returned("fatal [host]: MCP refuses to launch 0005000010000001: -5", {}, kFirst);
    QTest::qWait(50);
    CHECK(focused() == "Close" && !find("Restart game") && find("Play"));
    press(Qt::Key_Return);
    CHECK(!find("Close") && started.size() == 2 && focused() == "Play");
    window.resize(760, 480);
    session->returned("fatal [host]: MCP refuses to launch 0005000010000001: -5", {}, kFirst);
    QTest::qWait(50);
    CHECK(focused() == "Close");
    press(Qt::Key_Return);
    CHECK(!find("Close") && focused() == "Play" && !inSidebar() && shell->property("selectedId") == kFirst);
    window.resize(1280, 720);
}

void WindowTest::failedStarts() {
    // A run that ended for want of a program says which. No log says more.
    session->returned(QStringLiteral("kernel: cannot launch %1: no recompiled program").arg(kSecond));
    QTest::qWait(50);
    CHECK(find("Second could not start") && focused() == "Close" && !find("Try again") && !find("Open Logs") &&
          !find("Copy"));
    press(Qt::Key_Return);
    CHECK(!find("Close") && started.size() == 2);

    // Nor can a game start without its mods when their folder cannot be read. Trying again starts it.
    const QString unreadable = "The mods folder /games/mods cannot be read because its permissions are wrong.";
    session->launch(kFirst, "First");
    session->returned(unreadable);
    QTest::qWait(50);
    CHECK(find("First could not start") && find(unreadable) && focused() == "Try again");
    press(Qt::Key_Return);
    CHECK(!find("Try again") && session->starting() && started.size() == 4 && started.last() == kFirst);
    session->returned(unreadable);
    CHECK(find(unreadable) && focused() == "Try again");
    press(Qt::Key_Escape);
    CHECK(!find("Try again") && focused() == "Play" && !session->starting());
    started.resize(2);

    // A game that ends by itself leaves the keys in the library.
    session->launch(kFirst, "First");
    guest->show(true);
    QTest::qWait(300); // until the library has faded out
    CHECK(guest->hasActiveFocus());
    end({});
    toPlay();
    CHECK(focused() == "Play");
}

void WindowTest::saveFailures() {
    // A save that may not have reached the disk: a short message at once, over the game or in the library, and a
    // dialog when the run is over. Nothing of it after a run without failures.
    const QString pictures = qEnvironmentVariable("CAFE_TEST_PICTURES");
    const auto picture = [&](const QString &name) {
        if (pictures.isEmpty()) return;
        QTest::qWait(400); // until what fades is there
        CHECK(window.grabWindow().save(pictures + "/" + name + ".png"));
    };
    const uint64_t first = QString(kFirst).toULongLong(nullptr, 16);
    const auto run = [&] {
        session->launch(kFirst, "First");
        guest->show(true);
        QTest::qWait(50);
        CHECK(!find("Resume") && !find("Close"));
    };
    for (const int error : {ENOSPC, EIO}) {
        const bool full = error == ENOSPC;
        const QString name = full ? "disk-full" : "other-error", text = QString::fromLocal8Bit(strerror(EIO));
        const QString message = full ? QString("First may not have saved: the disk is full.")
                                     : "First may not have saved because of the error \"" + text + "\".";
        const QString cause = full ? QString("The disk is full.") : "The error was \"" + text + "\".";
        for (const QSize size : {QSize(1280, 720), QSize(760, 480)}) {
            const QString suffix = name + "-" + QString::number(size.width());
            window.resize(size);
            // While the game runs, which keeps the window and the keys.
            run();
            for (int i = 0; i < 5; ++i) session->saveFailed(first, error, false);
            QTest::qWait(50);
            CHECK(find(message) && !find("Close") && !find("Resume") && guest->hasActiveFocus());
            picture("toast-in-game-" + suffix);
            session->saveFailed(first, error, true);
            end({});
            CHECK(find("First may not have saved") && find(cause) && focused() == "Close" && !find("Restart game") &&
                  !find(message));
            picture("dialog-" + suffix);
            QTest::qWait(300);
            CHECK(focused() == "Close");
            size.width() == 1280 ? press(Qt::Key_Return) : press(Qt::Key_Back, true);
            CHECK(!find("Close") && !find(cause) && focused() == "Play");
            picture("back-in-library-" + suffix);
            // As it closes its files: the message comes when the game is gone.
            run();
            guest->show(false);
            session->saveFailed(first, error, false);
            QTest::qWait(50);
            CHECK(find(message) && !find("Close"));
            picture("toast-in-library-" + suffix);
            session->saveFailed(first, error, true);
            session->returned({});
            QTest::qWait(50);
            CHECK(find("First may not have saved") && focused() == "Close");
            press(Qt::Key_Escape);
            CHECK(!find("Close") && focused() == "Play");
            // A game that saved after all was only told of once.
            run();
            session->saveFailed(first, error, false);
            end({});
            CHECK(!find("Close") && !find("First may not have saved"));
            // With an error, one dialog says both.
            run();
            session->saveFailed(first, error, true);
            end("The runtime crashed.");
            CHECK(find("First stopped") && find(message) && focused() == "Restart game" &&
                  !find("First may not have saved"));
            picture("dialog-after-crash-" + suffix);
            press(Qt::Key_Escape);
            CHECK(!find("Restart game") && !find("Close") && focused() == "Play");
        }
    }
    window.resize(1280, 720);
    // A game chosen meanwhile starts when the dialog was closed.
    run();
    started.clear();
    QMetaObject::invokeMethod(window.rootObject(), "endTitle", QVariant(QString(kSecond)), QVariant("Second"));
    session->saveFailed(first, ENOSPC, true);
    end({});
    CHECK(find("First may not have saved") && focused() == "Continue" && started.isEmpty());
    picture("dialog-before-next-game");
    // Pressing it twice does not cancel that game.
    press(Qt::Key_Return);
    press(Qt::Key_Return);
    QTest::qWait(50);
    CHECK(!find("Continue") && started == QStringList(kSecond) && session->starting() && !session->stopping());
    guest->show(true);
    QTest::qWait(50);
    end({});
    CHECK(!find("Close") && !find("Continue"));
    // A run without failures shows nothing.
    run();
    end({});
    CHECK(!find("Close") && !find("Continue") && !find("First may not have saved: the disk is full."));
    toPlay();
    CHECK(focused() == "Play");
    picture("clean-run");
    // Long names, several games and the details leave the buttons in a small window.
    {
        const QByteArray folder = (base + "/meta/long").toUtf8();
        write(folder + "/meta.xml",
              "<menu><longname_en>" + QByteArray("Long name ").repeated(50) + "</longname_en></menu>");
        const CafeUiTitle longer[] = {{0x0005000010000001, folder.constData(), ""},
                                      {0x0005000010000002, folder.constData(), ""}};
        TitleLibrary::setTitles(longer, 2);
        window.resize(760, 480);
        const auto inside = [&](const char *button) {
            const QQuickItem *item = find(button);
            return QRectF(0, 0, 760, 480).contains(item->mapRectToScene(QRectF(0, 0, item->width(), item->height())));
        };
        for (const bool crashed : {false, true}) {
            session->launch(kFirst, "First");
            guest->show(true);
            QTest::qWait(50);
            for (const uint64_t id : {first, first + 1}) session->saveFailed(id, EIO, true);
            end(crashed ? "The runtime crashed." : "");
            if (crashed) {
                CHECK(find("Show details"));
                click(find("Show details"));
                QTest::qWait(50);
            }
            picture(crashed ? "long-names-after-crash" : "long-names");
            CHECK(inside("Close") && (!crashed || inside("Hide details")));
            const QQuickItem *text = find(crashed ? session->unsavedNotice() : session->unsavedCause());
            CHECK(text && !text->property("truncated").toBool());
            press(Qt::Key_Escape);
            CHECK(!find("Close"));
        }
        TitleLibrary::setTitles(titles, 2);
        window.resize(1280, 720);
    }
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kFirst)));
    started = {kFirst, kFirst};
}

void WindowTest::playDuringBuild() {
    // A ready game starts from the library while another game compiles in the background.
    hold_build(true);
    nand->rebuildTitle(kFirst, "First");
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kSecond)));
    CHECK(shell->property("selectedId") == kSecond && find("Play") && find("Play")->isEnabled() && !find("Hide"));
    click(find("Play"));
    CHECK(session->starting() && started.size() == 3 && started.last() == kSecond && nand->job() == "rebuild");
    guest->show(true);
    QTest::qWait(50);
    hold_build(false);
    CHECK(started.size() == 3 && started.last() == kSecond && find("First is ready to play.") && find("Play"));
    click(find("Play"));
    CHECK(find("Play First?") && focused() == "Cancel");
    press(Qt::Key_Escape);
    end({});
    started.removeLast();
    hold_build(true);
    nand->rebuildTitle(kFirst, "First");

    // Canceling a queued launch leaves its build in the queue. Progress is optional for the active build.
    nand->play(kSecond, "Second", true);
    CHECK(find("Tasks (2)") && nand->pendingPlay() == kSecond);
    click(find("Tasks (2)"));
    CHECK(find("Show progress") && find("Cancel launch") && find("Prioritize"));
    click(find("Cancel launch"));
    CHECK(nand->pendingPlay().isEmpty() && !find("Cancel launch") && nand->tasks().size() == 2);
    click(find("Show progress"));
    CHECK(focused() == "Hide");
    press(Qt::Key_Return);
    CHECK(!find("Hide") && find("Prioritize"));
    hold_build(false);
    CHECK(!nand->busy() && nand->succeeded() && started.size() == 2 && !find("Prioritize"));
    QMetaObject::invokeMethod(shell, "showTitle", QVariant(QString(kFirst)));
    CHECK(shell->property("selectedId") == kFirst && find("Play"));

    // A failed Play still reports the failure when progress was never opened.
    write(base + "/broken", "");
    nand->play(kFirst, "First", true);
    CHECK(!nand->busy() && !nand->succeeded() && find("Could not get First ready") && focused() == "Close");
    CHECK(nand->pendingPlay().isEmpty() && started.size() == 2);
    press(Qt::Key_Return);
    QFile::remove(base + "/broken");

    // A build of a game alone needs no restart. The popup offers Play.
    rebuild(false);
    CHECK(nand->succeeded() && !nand->restartNeeded() && focused() == "Play");
    press(Qt::Key_Return);
    CHECK(started.size() == 3);
    guest->show(true);
    QTest::qWait(50);
}

void WindowTest::gamePadMenu() {
    // The menu takes the keys from the GamePad's own window, and gives the focus back when it closes.
    QQuickView pad(window.engine(), nullptr);
    pad.setSource(QUrl::fromLocalFile(ui + "/Cafe/Ui/GamePad.qml"));
    CHECK(pad.status() == QQuickView::Ready);
    auto *picture = pad.rootObject()->findChild<FakeGuest *>();
    pad.show();
    for (int i = 0; i < 2; ++i) {
        pad.requestActivate();
        CHECK(pad.isActive() && picture->hasActiveFocus());
        QTest::keyClick(&pad, Qt::Key_Escape);
        CHECK(preferences->menuOpen() && !picture->hasFocus() && window.isActive() && focused() == "Resume");
        press(Qt::Key_Return, true);
        CHECK(!preferences->menuOpen() && pad.isActive() && picture->hasActiveFocus());
    }
    // Opened from the main window, it stays there.
    window.requestActivate();
    CHECK(window.isActive());
    press(Qt::Key_Escape);
    CHECK(preferences->menuOpen() && focused() == "Resume");
    press(Qt::Key_Return);
    QTest::qWait(50);
    CHECK(!preferences->menuOpen() && window.isActive() && guest->hasActiveFocus());
}

void WindowTest::cafeReplaced() {
    // The same Cafe written again is no update.
    link("cafe");
    end("The runtime crashed.");
    press(Qt::Key_Return);
    CHECK(started.size() == 4 && !nand->restartNeeded());
    guest->show(true);
    QTest::qWait(50);

    // Cafe is replaced while the title runs, and the title crashes. It does not start with the new Cafe
    // under the old window, and the dialog that says so has the focus.
    link("CAFE");
    end("The runtime crashed.");
    CHECK(focused() == "Restart game");
    press(Qt::Key_Return);
    CHECK(started.size() == 4 && !session->starting() && find("Restart Cafe to play") && focused() == "Restart Cafe");
    press(Qt::Key_Return);
    CHECK(restarts == 1);
    press(Qt::Key_Back, true); // B on a controller
    CHECK(!find("Restart Cafe to play"));

    // The library says the same.
    play();
    CHECK(started.size() == 4 && focused() == "Restart Cafe");
    press(Qt::Key_Left);
    CHECK(focused() == "Not now");
    press(Qt::Key_Return);
    CHECK(!find("Restart Cafe to play"));

    // So it does after a build that replaced Cafe, whether its popup was closed or hidden.
    for (const bool hide : {false, true}) {
        link("cafe");
        nand->recheck();
        CHECK(!nand->restartNeeded());
        write(base + "/update", "");
        rebuild(hide);
        CHECK(nand->restartNeeded());
        if (!hide) {
            CHECK(focused() == "Restart");
            press(Qt::Key_Escape);
        }
        play();
        CHECK(started.size() == 4 && focused() == "Restart Cafe");
        press(Qt::Key_Escape);
    }
}

void WindowTest::storageSetup() {
    nand->cancel();
    CHECK(!nand->busy());
    link("cafe");
    for (const char *file :
         {"storage_mlc01/sys/title/00050010/10040100/code/men.rpx", "system/title/00050010/1000400a/code/coreinit.rpl",
          "system/title/00050010/1000400a/code/root.rpx", "system/config/system.xml",
          "system/rights/ticket/apps/1.tik"})
        write(base + "/repo/build/dumps/console/" + file, "x");
    write(base + "/repo/target/release/rpxrecomp",
          ("#!/bin/sh\necho \"$1 $2\" >> " + base + "/resets\necho 'error: simulated storage failure'\nexit 1\n")
              .toUtf8(),
          true);
    QByteArray firmware(0x900, '\0');
    firmware.replace(0x604, 6,
                     QByteArray("\x7f"
                                "ELF\x01\x02",
                                6));
    firmware[0x604 + 0x13] = 40;
    write(base + "/repo/build/dumps/fw/fw-body.bin", firmware);
    nand->recheck();
    click(find("Storage"));

    // The system software's row and the guide agree on whether the storage is complete.
    preferences->set("vsync", !preferences->values().value("vsync").toBool());
    CHECK(!preferences->restartNeeded() && !nand->restartNeeded());
    CHECK(nand->exists() && !nand->complete() && status() == lacks && find("Set up your console") &&
          find("Reset storage…"));
    CHECK(!find("Console files…"));
    // Verifying looks at the files that are there, so its outcome does not hide what is missing.
    nand->verify();
    CHECK(!nand->busy() && nand->lastJob() == "verify" && status() == lacks);
    // No storage, also after creating it failed.
    CHECK(QDir().rename(base + "/nand", base + "/aside"));
    comeBack();
    CHECK(!find("System software") && !find("Reset…") && find("Set up your console") && find("Create storage"));
    nand->initialize();
    CHECK(!nand->busy() && nand->lastJob() == "init" && !nand->succeeded() && find(nand->result()) &&
          find("Set up your console"));
    CHECK(QDir().rename(base + "/aside", base + "/nand"));
    comeBack();
    CHECK(status() == lacks && find("Set up your console"));
    // The step that asks for the console's files links to the page that explains them.
    QDesktopServices::setUrlHandler("https", &browser, "open");
    click(find("Download instead"));
    CHECK(find("How to get them from your Wii U") && focused() == "Choose otp.bin…");
    QTest::qWait(50);
    click(find("How to get them from your Wii U"));
    CHECK(browser.opened.path().endsWith("/docs/getting-started.md"));
    QDesktopServices::unsetUrlHandler("https");
    find("Choose otp.bin…")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Escape);
    CHECK(find("Reset storage…") && focused() == "Reset storage…");
    // Repaired, it is ready, while a system app of the dump is still not built. The old failure is gone.
    write(base + "/repo/scripts/system-titles.txt", "menu:00050010/10040?00::Wii U Menu\n");
    for (const char *file : needed) {
        CHECK(!nand->complete());
        write(base + "/nand/slc/" + file, "x");
        comeBack();
    }
    CHECK(nand->complete() && nand->systemTotal() == 1 && nand->systemBuilt() == 0);
    CHECK(status().isEmpty() && !find("Set up your console") && !find("Reset storage…"));
}

// As when the user comes back to the window.
void WindowTest::comeBack() {
    preferences->setAppActive(false);
    preferences->setAppActive(true);
}

void WindowTest::storageVerify() {
    const auto check = [&] { return detail("Check for damage"); };
    const QString sys = base + "/nand/mlc/sys/title/00050010/";
    // A failed verify stays while nothing changed, and goes once the files did, without another command.
    const QString failed = "Problems found: simulated storage failure",
                  unsure = "Changed since the last check. Verify it again.";
    write(sys + "10040000/code/app.xml", "broken");
    nand->verify();
    CHECK(!nand->busy() && !nand->succeeded() && check() == failed && status() == "1 title, 6 bytes");
    comeBack();
    CHECK(!nand->busy() && check() == failed && find("Verify"));
    write(sys + "10040000/code/app.xml", "<app/>");
    comeBack();
    CHECK(!nand->busy() && nand->complete() && check() == unsure && find("Verify"));
    // The Reset row says what it needs.
    const QString program = base + "/repo/build/dumps/console/system/title/00050010/1000400a/code/root.rpx";
    CHECK(QFile::remove(program));
    nand->recheck();
    CHECK(nand->complete() && find("Choose a complete console dump first under Console files.") && !find(confirm));
    CHECK(!find("Creating is unavailable: Choose a complete console dump first."));
    write(program, "x");
    nand->recheck();
    CHECK(!find("Choose a complete console dump first under Console files.") && check() == unsure);
    nand->verify();
    CHECK(!nand->busy() && check() == failed);
    CHECK(QDir(sys + "10040000").removeRecursively());
    comeBack();
    CHECK(check() == unsure);
    // Folders that verifying requires are noticed too, inside one that is there.
    const QString kept = base + "/nand/mlc/usr/save/system/no_delete/";
    for (const char *folder : {"group", "pairing"}) CHECK(QDir().mkpath(kept + folder));
    for (const char *folder : {"group", "pairing"}) {
        CHECK(QDir(kept).rmdir(folder));
        nand->verify();
        CHECK(!nand->busy() && check() == failed);
        comeBack();
        CHECK(check() == failed);
        CHECK(QDir(kept).mkdir(folder));
        comeBack();
        CHECK(!nand->busy() && check() == unsure);
    }
    // The same after another program had the storage in use.
    {
        QFile lock(base + "/nand/.lock");
        CHECK(lock.open(QIODevice::ReadWrite) && flock(lock.handle(), LOCK_EX | LOCK_NB) == 0);
        nand->verify();
        CHECK(!nand->busy() && check() == failed);
        comeBack();
        CHECK(check() == failed);
    }
    comeBack();
    CHECK(check() == unsure);
    CHECK(QDir().mkpath(sys + "10040100"));
    nand->recheck();
    CHECK(status().startsWith("1 title, ") && nand->complete());
    CHECK(QDir().mkpath(sys + "10047100"));
    nand->recheck();
    CHECK(status() == "2 titles, 0 bytes");
}

void WindowTest::consoleFiles() {
    // The console's files have a page of their own, and so has copying tickets over the network. Back leads out again.
    click(find("Console files…"));
    CHECK(focused() == "Storage" && find("Console dump") && find("Game tickets") && !find("Maintenance"));
    for (const bool controller : {false, true}) {
        find("Copy over network…")->forceActiveFocus(Qt::TabFocusReason);
        press(Qt::Key_Return, controller);
        CHECK(find("Copy from your Wii U") && find("Console address") && !find("Console dump") &&
              focused() == "Cancel");
        press(controller ? Qt::Key_Back : Qt::Key_Escape, controller);
        CHECK(focused() == "Copy over network…");
        press(controller ? Qt::Key_Back : Qt::Key_Escape, controller);
        CHECK(focused() == "Console files…" && find("Maintenance") && !find("Game tickets"));
        press(Qt::Key_Return, controller);
    }
    // How adding tickets went stays in their row.
    nand->addTickets(base + "/repo");
    CHECK(!nand->busy() && !nand->succeeded() &&
          detail("Game tickets") == "Could not add the tickets: simulated storage failure");
    // No message repeats it there.
    CHECK(find(nand->result()) == find("Game tickets")->parentItem()->childItems()[1]);
    // A storage that is no longer complete needs the guide.
    for (const char *file : needed) QFile::remove(base + "/nand/slc/" + file);
    nand->recheck();
    CHECK(status() == lacks && find("Set up your console") && find("Reset storage…"));
}

// Resetting the storage asks first, in the setup guide and in the Storage page's own row. Only pressing
// another button than the one that asked confirms, so a held or repeated press does not.
void WindowTest::storageReset() {
    const auto resets = [&] {
        QFile log(base + "/resets");
        return log.open(QIODevice::ReadOnly) ? int(log.readAll().count('\n')) : 0;
    };
    int expected = resets();
    for (const QString ask : {"Reset storage…", "Reset…"}) {
        CHECK(find(ask));
        const auto focus = [&] {
            CHECK(find(ask) && !find(confirm) && !nand->busy());
            find(ask)->forceActiveFocus(Qt::TabFocusReason);
            CHECK(focused() == ask);
        };
        // Asks, with the focus on the way out, and starts nothing.
        const auto asks = [&] {
            CHECK(find(confirm) && !find(ask) && focused() == "Cancel" && !nand->busy() && resets() == expected);
        };
        for (const bool releases : {false, true})
            for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space}) {
                focus();
                hold(key, releases);
                asks();
                press(Qt::Key_Escape);
                CHECK(focused() == ask);
            }
        // The same button twice takes the question back.
        for (const bool controller : {false, true}) {
            focus();
            press(Qt::Key_Return, controller);
            asks();
            press(Qt::Key_Return, controller);
            CHECK(find(ask) && !find(confirm) && focused() == ask && !nand->busy() && resets() == expected);
        }
        // So does a double click, wherever on the button it is.
        for (const double part : {0.03, 0.5, 0.97}) {
            focus();
            settle();
            const QPoint point =
                find(ask)->mapToScene(QPointF(find(ask)->width() * part, find(ask)->height() / 2)).toPoint();
            click(point);
            CHECK(find(confirm));
            click(point, true);
            CHECK(!nand->busy() && resets() == expected);
            if (find(confirm)) press(Qt::Key_Escape);
        }
        // Going to the other button and pressing it resets, by key, controller and mouse.
        for (const int way : {0, 1, 2}) {
            focus();
            if (way == 2) {
                click(find(ask));
                CHECK(find(confirm));
                click(find(confirm));
            } else {
                press(Qt::Key_Return, way == 1);
                asks();
                // Cancel has the place of the button that asked, which is the first one in the setup guide.
                press(ask == "Reset…" ? Qt::Key_Left : Qt::Key_Right, way == 1);
                CHECK(focused() == confirm);
                press(Qt::Key_Return, way == 1);
            }
            ++expected;
            CHECK(resets() == expected && !nand->busy() && !nand->succeeded() && nand->lastJob() == "reset");
            CHECK(find(ask) && !find(confirm));
        }
    }
}

void WindowTest::rowsAndOverlay() {
    // Down goes on to the rows below the last control that takes the focus.
    window.resize(1280, 720);
    open(2);
    QMetaObject::invokeMethod(shell, "focusTab");
    for (int i = 0; i < 40; ++i) press(i ? Qt::Key_Down : Qt::Key_Right);
    QTest::qWait(400);
    QQuickItem *rows = find("Reset");
    CHECK(!inSidebar() && rows && rows->mapRectToScene(QRectF(0, 0, 1, rows->height())).bottom() < 720);
    // Buttons with the same label say what they are for.
    const auto name = [](QQuickItem *item) {
        return QAccessible::queryAccessibleInterface(item)->text(QAccessible::Name);
    };
    CHECK(name(find("Show in files")) == "Show in files, console storage");

    // What the overlay shows can be chosen only while it is on. The rows open and close in steps.
    open(3);
    click(find("Graphics"));
    CHECK(find("Performance overlay") && !find("Overlay position"));
    const auto accuracy = [&] { return find("Accuracy")->mapToScene(QPointF()).y(); };
    const qreal closed = accuracy();
    preferences->set("performanceOverlay", true);
    CHECK(accuracy() > closed);
    const qreal opening = accuracy();
    CHECK(find("Overlay position") && accuracy() > opening + 100);
    // F3 can hide a row that has the focus. The switch above takes it.
    const auto row = [] {
        return view->activeFocusItem() ? view->activeFocusItem()->property("label").toString() : QString();
    };
    QMetaObject::invokeMethod(shell, "focusTab");
    for (int i = 0; i < 40 && row() != "FPS"; ++i) press(i ? Qt::Key_Down : Qt::Key_Right);
    CHECK(row() == "FPS");
    preferences->set("performanceOverlay", false);
    CHECK(!find("Overlay position") && accuracy() == closed);
    CHECK(row() == "Performance overlay");
}

void WindowTest::emptyLibrary() {
    // An empty library starts on the open step's button, and comes back to it after a job that failed.
    CHECK(QDir(base + "/nand/mlc/usr/title").removeRecursively());
    TitleLibrary::setTitles(titles, 0);
    open(0);
    CHECK(find("Set up your console") && focused() == "Reset storage…");
    QMetaObject::invokeMethod(shell, "focusTab");
    QMetaObject::invokeMethod(shell, "focusResult");
    CHECK(focused() == "Reset storage…");

    // When not even the old storage could be put back, the guide says where it is.
    write(
        base + "/repo/target/release/rpxrecomp",
        "#!/bin/sh\nmkdir -p \"$5/slc\" \"$5/mlc\" && cp -r \"$4\"/system/* \"$5/slc\" && echo '{}' > \"$5/nand.json\"\n",
        true);
    int moves = 0;
    const auto move = NandStore::move;
    NandStore::move = [&](const QString &from, const QString &to) { return ++moves == 1 && QDir().rename(from, to); };
    nand->reset();
    CHECK(!nand->busy() && !nand->exists() && moves == 3 && nand->result().contains("Rename "));
    NandStore::move = move;
    CHECK(find(nand->result()) && find("Create storage"));
}

void WindowTest::firstSetup() {
    // Setup from the keys and a folder with the settings. Each choice moves the focus on to what is next.
    const QString mine = base + "/mine", otp = base + "/otp.bin", first = nand->dumpsPath(),
                  body = nand->firmwarePath();
    write(mine + "/system/config/system.xml", "x");
    write(mine + "/system/rights/ticket/apps/1.tik", "x");
    const auto nus = [&](const char *lines) {
        write(base + "/repo/target/release/rpxrecomp",
              QByteArray("#!/bin/sh\np() { echo \"rpx-progress: nus $*\"; }\np titles 3\np title 000500101000400a\n") +
                  lines,
              true);
    };
    open(0);
    nand->setDumpPath(base + "/nothing");
    CHECK(find("This folder is gone. Choose it again.") && find("Use a full dump, without downloading"));
    click(find("Use a full dump, without downloading"));
    CHECK(find("Use a full dump") && focused() == "Choose folder…" && find("Create storage") &&
          !find("Create storage")->isEnabled());
    press(Qt::Key_Escape);
    CHECK(find("Set up your console") && focused() == "Choose otp.bin…");
    write(otp, "short");
    nand->setKeysPath(otp);
    CHECK(find("This is not otp.bin. It has 5 bytes, and otp.bin has 1024.") && focused() == "Choose otp.bin…");
    write(otp, QByteArray(1024, 'k'));
    nand->setKeysPath(otp);
    CHECK(focused() == "Choose folder…");
    nand->setDumpPath(mine);
    // Nothing says the region, so the download waits for it.
    CHECK(find("Tickets for 0 games") && focused() == "Choose region…" &&
          !find("Download and create storage")->isEnabled());
    nand->setRegion("usa");
    CHECK(focused() == "Download and create storage");
    nus("p keys-rejected\nexit 1\n");
    press(Qt::Key_Return);
    CHECK(find("Rejected") && focused() == "Choose otp.bin…" && find("Try again"));
    nus("p saved 000500101000400a\np failed 0005001010047100\np failed 0005001010047200\nexit 1\n");
    click(find("Try again"));
    CHECK(find("Change…"));
    CHECK(find("2 titles are missing") && find("1 of 3 titles are saved. Logs says what went wrong with the others.") &&
          focused() == "Retry 2 titles");
    nus("p saved 000500101000400a\np title 0005001010047100\nsleep 30\n");
    press(Qt::Key_Return);
    CHECK(find("1 of 3 titles") && focused() == "Cancel" && find("Tasks (1)"));
    // It goes on elsewhere, and stops from there.
    open(5);
    CHECK(find("System software") && find("1 of 3 titles"));
    click(find("Cancel"));
    CHECK(!nand->busy() && find("No games or system apps are being prepared.") && find("Tasks"));
    open(0);
    CHECK(find("Download canceled") && find("1 of 3 titles are saved") && focused() == "Resume download");
    nus("echo 'error: the disk is full'\nexit 1\n");
    press(Qt::Key_Return);
    CHECK(find("The download stopped") && find("Could not download the system software: the disk is full") &&
          find("Open Logs"));
    nus("sleep 30\n");
    nand->download();
    CHECK(nand->busy());
    window.close();
    CHECK(window.isVisible() &&
          find("The system software is still downloading. If you quit, the titles that are saved stay."));
    press(Qt::Key_Escape);
    nand->cancel();
    CHECK(!nand->busy());
    nand->setKeysPath({});
    nand->setDumpPath(first);
    nand->setFirmwarePath(body);
    CHECK(find("Create storage"));
}

void WindowTest::droppedFiles() {
    // Without the storage, a dropped game says what comes first, and a dropped dump is chosen.
    open(0);
    write(base + "/game/code/app.xml", "<app/>");
    drop("/game");
    CHECK(find("Create the console storage first") && shell->property("page").toInt() == 0 && !nand->busy());
    const QString dumped = nand->dumpsPath();
    write(base + "/other dump/storage_mlc01/sys/title/x", "x");
    drop("/other dump");
    CHECK(nand->dumpsPath() == base + "/other dump" && shell->property("page").toInt() == 2);
    nand->setDumpPath(dumped);
}

void WindowTest::quitDuringTasks() {
    // Quitting asks during every task that it would leave undone, and says what is lost.
    write(base + "/repo/target/release/rpxrecomp", "#!/bin/sh\nsleep 30\n", true);
    const auto asked = [&](const char *question, const char *text, const char *keep) {
        CHECK(nand->busy());
        const int before = quits;
        window.close();
        CHECK(window.isVisible() && find(question) && find(text) && focused() == keep);
        press(Qt::Key_Return);
        CHECK(!find(question) && nand->busy() && quits == before);
        nand->cancel();
        CHECK(!nand->busy());
    };
    nand->initialize();
    asked("Stop and quit?", "The console storage is still being created. If you quit, you have to create it again.",
          "Keep going");
    write(base + "/nand/nand.json", "{}");
    nand->recheck();
    nand->importTitle(base + "/game");
    nand->showProgress();
    CHECK(find("Hide"));
    asked("Stop and quit?", "Your game is still being copied. If you quit, it is not added.", "Keep going");
    // The same for a compile.
    write(base + "/nand/mlc/usr/title/00050000/10000001/code/app.xml", "<app/>");
    // Once its code is done, only shaders are left. Clearing the shader cache is disabled until preparation ends.
    const QString cafe = std::exchange(NandStore::program, base + "/repo/target/release/rpxrecomp");
    const QString cacheFile = base + "/XDG_CACHE_HOME/rpxrecomp/latte/vulkan/prepared.shaders";
    QFile::remove(cacheFile);
    section(6);
    CHECK(find("Empty") && find("Clear…")->isEnabled());
    write(base + "/hold-shaders", "");
    write(NandStore::program,
          ("#!/bin/sh\nif [ \"$1\" = --prepare-shaders ]; then\n"
           "trap 'exit 130' TERM\n"
           "while [ -e '" +
           base +
           "/hold-shaders' ]; do sleep 0.02; done\n"
           "mkdir -p '" +
           base +
           "/XDG_CACHE_HOME/rpxrecomp/latte/vulkan'\n"
           "dd if=/dev/zero of='" +
           cacheFile +
           "' bs=1024 count=4 2>/dev/null\n"
           "fi\n")
              .toUtf8(),
          true);
    NandStore::shaderEnvironment = Preferences::shaderEnvironment;
    nand->rebuildTitle(kFirst, "First");
    nand->showProgress();
    CHECK(QTest::qWaitFor([&] { return nand->preparingShaders(); }, 5000));
    CHECK(!find("Clear…")->isEnabled());
    QFile::remove(base + "/hold-shaders");
    CHECK(QTest::qWaitFor([&] { return !nand->busy(); }, 5000));
    CHECK(nand->succeeded() && find("Clear…")->isEnabled() && !find("Empty"));
    press(Qt::Key_Escape);
    write(NandStore::program, "#!/bin/sh\n[ \"$1\" != --prepare-shaders ] || exec sleep 30\n", true);
    nand->rebuildTitle(kFirst, "First");
    nand->showProgress();
    CHECK(QTest::qWaitFor([&] { return nand->preparingShaders(); }, 5000));
    asked(
        "Stop and quit?",
        "The shaders of First are still being prepared. If you quit, the game stays compiled, and finished shaders are kept.",
        "Keep going");
    CHECK(nand->succeeded() && find("Canceled. First is compiled, and its finished shaders are kept."));
    NandStore::shaderEnvironment = {};
    NandStore::program = cafe;
    write(base + "/repo/target/release/rpxrecomp", "#!/bin/sh\nsleep 30\n", true);
    nand->rebuildTitle(kFirst, "First");
    asked("Stop compiling and quit?",
          "First is still compiling. If you quit, it starts over next time. Finished builds are kept.",
          "Keep compiling");
    TitleLibrary::setTitles(titles, 2);
}

void WindowTest::modRebuild() {
    // Play compiles a game again when its code mods changed since its build, and that ends the need.
    write(base + "/repo/target/release/rpxrecomp",
          ("#!/bin/sh\nwhile [ -e " + base + "/hold ]; do sleep 0.05; done\n").toUtf8(), true);
    hold_build(true);
    write(base + "/code/mod.toml", QByteArray("[mod]\nname = \"Code\"\ntitle_ids = [\"") + kFirst +
                                       "\", \"0005000010000009\"]\ncode_hooks = [\"02000000\"]\n");
    mods = window.engine()->singletonInstance<ModStore *>("Cafe.Ui", "ModStore");
    CHECK(mods->importMod(base + "/code"));
    settings(kFirst);
    CHECK(find("1 code hook. A change needs compiling again") && find("Needs compiling again for its mods"));
    // The compile that was canceled above is the reason below it.
    CHECK(find(
        "You changed its mods, so Cafe has to compile First again before you can play. Undo the change to play it as before.\n" +
        nand->result()));
    QMetaObject::invokeMethod(shell, "closeGame");
    CHECK(find("Needs compiling again for its mods"));
    started.clear();
    QMetaObject::invokeMethod(window.rootObject(), "start", QVariant(QString(kFirst)), QVariant(QString("First")));
    CHECK(nand->pendingPlay() == kFirst && !find("Hide"));
    CHECK(find("First needs compiling. It’s in the queue and will start automatically when ready."));
    nand->showProgress();
    CHECK(focused() == "Hide");
    press(Qt::Key_Return);
    CHECK(!find("Hide") && nand->pendingPlay() == kFirst && started.isEmpty());
    hold_build(false);
    CHECK(started == QStringList{kFirst} && nand->lastJob() == "play" && nand->succeeded() &&
          !mods->titleNeedsRebuild(kFirst));
    end({});
    // It also sees what another open Cafe changed.
    ModStore &other = anotherCafe.emplace();
    CHECK(other.setEnabled("code", false) && !mods->titleNeedsRebuild(kFirst));
    started.clear();
    const QString built = base + "/built";
    write(base + "/repo/target/release/rpxrecomp", "#!/bin/sh\ntouch '" + built.toUtf8() + "'\n", true);
    QMetaObject::invokeMethod(window.rootObject(), "start", QVariant(QString(kFirst)), QVariant(QString("First")));
    CHECK(started == QStringList{kFirst} && QFile::exists(built));
    end({});
}

void WindowTest::publish(const QString &version) {
    Server &server = catalogServer();
    const QString id = kSecond;
    const auto files = [&](const QString &mod, const QString &version) {
        return Files{{"mod.toml", manifest(mod, version, "name = \"" + mod.toUtf8() + "\"\n", id)},
                     {"content/data", QByteArray(300'000, 'x')}};
    };
    QJsonArray list;
    for (const QString mod : {"dials", "shelves"}) {
        const Files these = files(mod, version);
        for (const auto &[path, data] : these.asKeyValueRange())
            server.files["/" + commit + "/mods/" + mod + "/" + path] = data;
        auto entry = listed(mod, version, these, id);
        entry["name"] = "<b>" + mod + "</b>";
        entry["author"] = "<i>Ada</i>";
        list << entry;
    }
    auto newer = listed("newer", version, {{"mod.toml", "text"}}, id);
    newer["min_cafe"] = "9.0.0";
    list << newer << listed("elsewhere", version, {{"mod.toml", "text"}}, kFirst);
    server.files["/index.json"] = index(list);
}

// Find mods lists the catalog's mods for the game, and is what connects to it.
void WindowTest::catalogBrowse() {
    Server &server = catalogServer();
    catalog = window.engine()->singletonInstance<ModCatalog *>("Cafe.Ui", "ModCatalog");
    app.setApplicationVersion("v1.0.0");
    settings(kSecond);
    QTest::qWait(100);
    CHECK(server.requests.isEmpty());
    // Without the list it says so, and Try again asks once more.
    find("Find mods")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(find("Could not load the list of mods") && focused() == "Second");
    publish("1.0.0");
    press(Qt::Key_Down);
    CHECK(focused() == "Try again");
    press(Qt::Key_Return);
    CHECK(plain("<b>dials</b>") && find("3 mods for Second. A person checked each one before it was listed."));
    CHECK(!find("Mod elsewhere") && find("Needs Cafe 9.0.0 or newer"));
    CHECK(!named("Install Mod newer")->isEnabled());
    // Down goes from mod to mod and Right along its buttons, all on screen, at each size and in both modes.
    // Left is the way out.
    const auto mode = preferences->values().value("mode");
    for (const QSize size : {QSize(760, 480), QSize(960, 636)})
        for (const int dark : {0, 1}) {
            preferences->set("mode", dark);
            window.resize(size);
            press(Qt::Key_Back);
            CHECK(focused() == "Find mods");
            press(Qt::Key_Return);
            CHECK(focused() == "Second" && named("Install <b>dials</b>") && named("Install <b>dials</b>")->isEnabled());
            QStringList walked;
            for (const Qt::Key key : {Qt::Key_Down, Qt::Key_Right, Qt::Key_Down, Qt::Key_Left, Qt::Key_Down}) {
                press(key);
                QTest::qWait(50);
                QQuickItem *item = view->activeFocusItem();
                walked << QAccessible::queryAccessibleInterface(item)->text(QAccessible::Name);
                const QRectF box = item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
                if (!QRectF(0, 0, size.width(), size.height()).contains(box))
                    qFatal("%s is off screen", qPrintable(walked.last()));
            }
            CHECK(walked == QStringList{"Details of <b>dials</b>", "Install <b>dials</b>", "Install <b>shelves</b>",
                                        "Details of <b>shelves</b>", "Details of Mod newer"});
            press(Qt::Key_Left);
            CHECK(inSidebar());
            press(Qt::Key_Right);
            CHECK(focused() == "Second");
        }
    preferences->set("mode", mode);
    window.resize(1280, 720);
}

QQuickItem *WindowTest::named(const QString &name) {
    const std::function<QQuickItem *(QQuickItem *)> look = [&](QQuickItem *from) -> QQuickItem * {
        if (from->isVisible() && from->property("symbol").isValid() && QAccessible::queryAccessibleInterface(from) &&
            QAccessible::queryAccessibleInterface(from)->text(QAccessible::Name) == name)
            return from;
        for (QQuickItem *child : from->childItems())
            if (QQuickItem *found = look(child)) return found;
        return nullptr;
    };
    return look(view->contentItem());
}

void WindowTest::catalogInstall() {
    Server &server = catalogServer();
    // The details, with a link to the source.
    named("Details of <b>dials</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(plain("<i>Ada</i>") && find("hud") && find("300.1 kB, 2 files"));
    QDesktopServices::setUrlHandler("https", &browser, "open");
    click(find("example.com/"));
    CHECK(browser.opened == QUrl("https://example.com/"));
    QDesktopServices::unsetUrlHandler("https");
    // Installing keeps the focus near, and the mod is on.
    named("Install <b>dials</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(has("dials", "1.0.0") && find("Installed") && !named("Install <b>dials</b>") && focused() == "Hide details");
    // B goes back to the button that opened the page.
    press(Qt::Key_Back);
    CHECK(focused() == "Find mods" && find("Game settings") && find("dials"));
    // The next version is an update. Cancel stops its download and takes nothing away.
    publish("1.10.0");
    press(Qt::Key_Return);
    CHECK(find("Words. Version 1.10.0, you have 1.0.0"));
    server.silent = true;
    named("Update <b>dials</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(catalog->received() > 0 && named("Cancel <b>dials</b>") && !named("Install <b>shelves</b>")->isEnabled());
    CHECK(focused() == "Cancel");
    press(Qt::Key_Return);
    CHECK(catalog->installing().isEmpty() && focused() == "Update" && has("dials", "1.0.0"));
    // A download goes on while another page is open, which then says how it went.
    press(Qt::Key_Return);
    CHECK(catalog->received() > 0);
    open(3);
    CHECK(catalog->installing() == "dials");
    server.release();
    CHECK(has("dials", "1.10.0") &&
          find("Replaced dials 1.0.0 with 1.10.0. The old mod.toml is now mod.toml.previous"));
    // The page of another game shows that a download goes on, and can stop it.
    server.silent = true;
    settings(kSecond);
    find("Find mods")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(named("Install <b>shelves</b>") && named("Install <b>shelves</b>")->isEnabled() == false);
    server.release();
    CHECK(named("Install <b>shelves</b>")->isEnabled());
    server.silent = true;
    named("Install <b>shelves</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(catalog->received() > 0);
    settings(kFirst);
    find("Find mods")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(find("A mod for another game is downloading. You can install one here after it."));
    CHECK(named("Install Mod elsewhere") && !named("Install Mod elsewhere")->isEnabled());
    press(Qt::Key_Down);
    CHECK(focused() == "Cancel");
    press(Qt::Key_Return);
    CHECK(catalog->installing().isEmpty() && focused() == "Details" && named("Install Mod elsewhere")->isEnabled());
    server.release();
    press(Qt::Key_Back);
}

bool WindowTest::has(const QString &mod, const QString &version) {
    for (const auto &item : mods->modsForTitle(kSecond))
        if (item.toMap()["package"] == mod)
            return item.toMap()["version"] == version && item.toMap()["enabled"].toBool();
    return false;
}

void WindowTest::catalogErrors() {
    Server &server = catalogServer();
    // Without a connection the earlier list stays, with a way to try again. A damaged entry is counted.
    const QByteArray good = server.files["/index.json"];
    server.files["/index.json"] = QByteArray(good).replace("\"newer\"", "\"NEWER\"");
    server.status = 500;
    settings(kSecond);
    find("Find mods")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(find("The mods are not available right now. Try again later. This is the list from before.") &&
          find("Mod newer"));
    server.status = 200;
    press(Qt::Key_Down);
    CHECK(focused() == "Try again");
    press(Qt::Key_Return);
    CHECK(focused() == "Details" && !find("Try again") && !find("Mod newer") &&
          find("1 mod in the list is damaged and not shown. The list is for all games."));
    server.files["/index.json"] = good;
    press(Qt::Key_Back);
    // A download from the earlier list says how it went, beside why the list is old.
    server.status = 500;
    press(Qt::Key_Return);
    const char *old = "The mods are not available right now. Try again later. This is the list from before.";
    CHECK(find(old) && named("Install <b>shelves</b>"));
    server.status = 200;
    const auto kept = server.files.take("/" + commit + "/mods/shelves/content/data");
    named("Install <b>shelves</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(find("The mods are not available right now. Try again later.") && find(old) &&
          find("Try again")->isEnabled());
    server.files["/" + commit + "/mods/shelves/content/data"] = kept;
    // Another game's page does not show that error. Its focus stays on the page when the other download ends.
    server.silent = true;
    named("Install <b>shelves</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(catalog->received() > 0);
    settings(kFirst);
    find("Find mods")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(find("A mod for another game is downloading. You can install one here after it.") &&
          !find("Try again")->isEnabled());
    named("Cancel the download of the other mod")->forceActiveFocus(Qt::TabFocusReason);
    server.files["/" + commit + "/mods/shelves/mod.toml"] = "damaged";
    for (auto &[socket, rest] : server.held) rest.fill('?');
    server.release();
    CHECK(catalog->installing().isEmpty() && focused() == "Details" && !find("Try again later."));
    CHECK(catalog->failedId() == "shelves" && !find(catalog->error() + "."));
    press(Qt::Key_Back);
    publish("1.10.0");
    // Its own page takes the focus from a Cancel that is gone.
    settings(kSecond);
    find("Find mods")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(named("Install <b>shelves</b>") && named("Install <b>shelves</b>")->isEnabled());
    server.silent = true;
    named("Install <b>shelves</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(catalog->received() > 0);
    press(Qt::Key_Back);
    press(Qt::Key_Return);
    named("Cancel <b>shelves</b>")->forceActiveFocus(Qt::TabFocusReason);
    server.release();
    CHECK(has("shelves", "1.10.0") && focused() == "Details");
    CHECK(mods->removeMod("shelves"));
    press(Qt::Key_Back);
}

void WindowTest::catalogStorageTask() {
    Server &server = catalogServer();
    // A storage task ends it.
    write(base + "/nand/mlc/usr/title/00050000/10000002/code/app.xml", "<app/>");
    settings(kSecond);
    find("Find mods")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(named("Install <b>shelves</b>") && named("Install <b>shelves</b>")->isEnabled());
    server.silent = true;
    named("Install <b>shelves</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(catalog->received() > 0);
    write(base + "/hold", "");
    write(base + "/repo/target/release/rpxrecomp",
          ("#!/bin/sh\nwhile [ -e " + base + "/hold ]; do sleep 0.05; done\n").toUtf8(), true);
    nand->rebuildTitle(kSecond, "Second");
    nand->showProgress();
    CHECK(nand->busy() && catalog->installing().isEmpty() && !has("shelves", "1.10.0"));
    CHECK(find("Stopped the download of a mod"));
    CHECK(find("You can install mods when the current task finishes.") &&
          !named("Install <b>shelves</b>")->isEnabled());
    QFile::remove(base + "/hold");
    CHECK(!nand->busy());
    press(Qt::Key_Escape);
    server.silent = false;
    // A server that fails afterwards is named on the page.
    CHECK(named("Install <b>shelves</b>")->isEnabled());
    server.status = 500;
    named("Install <b>shelves</b>")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(find("The mods are not available right now. Try again later.") && focused() == "Install");
    press(Qt::Key_Escape);
    CHECK(focused() == "Find mods" && mods->removeMod("dials"));
    app.setApplicationVersion("1a2b3c4d");
}

// Names from titles and mods are shown as they are, never read as markup. An image in one would be fetched.
void WindowTest::namesAsTheyAre() {
    marked = (base + "/meta/3").toUtf8();
    write(marked + "/meta.xml", "<menu><longname_en>&lt;b&gt;Name&lt;/b&gt;</longname_en>"
                                "<product_code>&lt;b&gt;Code&lt;/b&gt;</product_code></menu>");
    renamed[0] = titles[0], renamed[1] = {0x0005000010000002, marked.constData(), ""};
    write(base + "/nand/mlc/usr/title/00050000/10000002/code/app.xml", "<app/>");
    TitleLibrary::setTitles(renamed, 2);
    settings(kSecond, 3);
    CHECK(plain("<b>Code</b>"));
    session->missing(0x0005000010000002, false);
    CHECK(plain(markedName));
    settings(kSecond);
    write(base + "/marked/mod.toml", QByteArray("[mod]\nname = \"<b>Mod</b>\"\ntitle_ids = [\"") + kSecond + "\"]\n");
    CHECK(mods->importMod(base + "/marked"));
    QTest::qWait(50);
    CHECK(plain("<b>Mod</b>"));
    write(base + "/versioned/mod.toml",
          QByteArray("[mod]\nid = \"versioned\"\nversion = \"1.2.0\"\ntitle_ids = [\"") + kSecond + "\"]\n");
    CHECK(mods->importMod(base + "/versioned"));
    QTest::qWait(50);
    CHECK(find("Version 1.2.0. Changes nothing"));
    // A mod for another program says that it is not used.
    const QByteArray hash(64, 'a'), foreign(64, 'b');
    write(base + "/foreign/mod.toml",
          QByteArray("[mod]\nprograms = [\"") + foreign + "\"]\ntitle_ids = [\"" + kSecond + "\"]\n");
    write(base + "/bundles/" + kSecond + "/game.so", "");
    write(base + "/bundles/" + kSecond + "/game.sources", hash + "  /game.rpx\n");
    qputenv("CAFE_PACKAGE_ROOT", base.toUtf8());
    qputenv("CAFE_BUILD_ROOT", base.toUtf8());
    CHECK(mods->importMod(base + "/foreign"));
    QTest::qWait(50);
    CHECK(find("Made for another version of this game, so it is not used. Changes nothing"));
    qunsetenv("CAFE_PACKAGE_ROOT");
    qunsetenv("CAFE_BUILD_ROOT");
    CHECK(mods->removeMod("foreign"));
}

void WindowTest::nativeCodeMod() {
    // Turning on native code asks first, and the answer at hand leaves it off.
    write(base + "/plugged/mod.toml",
          QByteArray("[mod]\nname = \"Plugged\"\nplugin = \"p.so\"\ntitle_ids = [\"") + kSecond + "\"]\n");
    write(base + "/plugged/p.so", "code");
    CHECK(mods->importMod(base + "/plugged"));
    const auto plugged = [&] {
        for (const auto &item : mods->modsForTitle(kSecond))
            if (item.toMap()["id"] == "plugged") return item.toMap()["enabled"].toBool();
        return true;
    };
    for (const bool accept : {false, true}) {
        QTest::qWait(50);
        with("label", "Plugged")->forceActiveFocus(Qt::TabFocusReason);
        press(Qt::Key_Return);
        CHECK(find("Turn on Plugged?") && focused() == "Leave off" && !plugged());
        if (accept) press(Qt::Key_Right);
        press(Qt::Key_Return);
        CHECK(!find("Turn on Plugged?") && plugged() == accept);
    }
    // Turning it off does not.
    QTest::qWait(50);
    with("label", "Plugged")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(!find("Turn on Plugged?") && !plugged());
}

void WindowTest::cemuPackOptions() {
    // The presets of a Cemu pack are options under it. A choice keeps the focus while others come and go.
    QByteArray rules =
        QByteArray("[Definition]\nname = Pack\ntitleIds = ") + kSecond +
        "\nversion = 6\n[Default]\n$fps = 60\n$mode = 0\n"
        "[Preset]\nname = Normal\ncategory = Mode\n[Preset]\nname = Advanced\ncategory = Mode\n$mode = 1\n"
        "[Preset]\nname = <b>60</b>\ncategory = Limit\ncondition = $mode == 0\n[Preset]\nname = 30\ncategory = Limit\ncondition = $mode == 0\n$fps = 30\n";
    const auto pack = [&](const QString &folder, const QByteArray &text) {
        write(base + "/" + folder + "/rules.txt", text);
        write(base + "/" + folder + "/patch_a.asm", "[p]\nmoduleMatches=0\n0x1000 = .int $fps\n");
        CHECK(mods->importMod(base + "/" + folder));
    };
    const auto chosen = [&](int option) { return with("label", QString(option ? "Limit" : "Mode") + " of Pack"); };
    pack("pack", rules);
    mods->clearRebuildNeeded("");
    CHECK(chosen(0) && chosen(1) && plain("<b>60</b> (default)") && !find("Reset to defaults") &&
          !find("Needs compiling again"));
    CHECK(find("1 code patch. A change needs compiling again"));
    chosen(1)->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Right);
    CHECK(find("30") && find("Reset to defaults") && find("Needs compiling again") && find("Compile") &&
          chosen(1)->hasActiveFocus());
    press(Qt::Key_Left);
    CHECK(plain("<b>60</b> (default)") && !find("Reset to defaults") && !find("Needs compiling again") &&
          chosen(1)->hasActiveFocus());
    // Pressing it opens the list, and the way up leads to the option above.
    press(Qt::Key_Return);
    press(Qt::Key_Down);
    press(Qt::Key_Return);
    CHECK(find("30") && chosen(1)->hasActiveFocus());
    press(Qt::Key_Up);
    CHECK(chosen(0)->hasActiveFocus());
    press(Qt::Key_Right);
    CHECK(find("Advanced") && !chosen(1) && chosen(0)->hasActiveFocus());
    press(Qt::Key_Down);
    CHECK(focused() == "Reset to defaults");
    press(Qt::Key_Return);
    CHECK(find("Normal (default)") && chosen(1) && !find("Reset to defaults") && !find("Needs compiling again"));
    CHECK(with("label", "Pack")->hasActiveFocus());
    // Many options start folded.
    for (const char *name : {"One", "Two", "Three"})
        rules +=
            QByteArray("[Preset]\nname = A\ncategory = ") + name + "\n[Preset]\nname = B\ncategory = " + name + "\n";
    CHECK(mods->removeMod("pack"));
    pack("pack", rules);
    CHECK(find("5 options") && !chosen(0));
    find("5 options")->forceActiveFocus(Qt::TabFocusReason);
    press(Qt::Key_Return);
    CHECK(chosen(0) && with("label", "Three of Pack") && focused() == "5 options");
    press(Qt::Key_Down);
    press(Qt::Key_Down);
    press(Qt::Key_Right);
    CHECK(find("5 options, 1 changed") && chosen(1)->hasActiveFocus());
    // Down goes along all of them, on screen, at each size and in both modes.
    const auto mode = preferences->values().value("mode");
    for (const QSize size : {QSize(760, 480), QSize(960, 636)})
        for (const int dark : {0, 1}) {
            preferences->set("mode", dark);
            window.resize(size);
            CHECK(QTest::qWaitFor([&] { return window.rootObject()->size() == size; }));
            settle();
            find("5 options, 1 changed")->forceActiveFocus(Qt::TabFocusReason);
            for (const char *label : {"Mode of Pack", "Limit of Pack", "One of Pack", "Two of Pack", "Three of Pack",
                                      "Reset to defaults"}) {
                press(Qt::Key_Down);
                QTest::qWait(50);
                QQuickItem *item = view->activeFocusItem();
                CHECK(focused() == label || with("label", label) == item);
                CHECK(QRectF(QPointF(), size)
                          .contains(item->mapRectToScene(QRectF(0, 0, item->width(), item->height()))));
            }
        }
    preferences->set("mode", mode);
    window.resize(1280, 720);
    chosen(1)->forceActiveFocus(Qt::TabFocusReason);
    // While a game runs they stay as they are.
    session->launch(kSecond, markedName);
    CHECK(!chosen(1)->isEnabled());
    end({});
    CHECK(chosen(1)->isEnabled() && mods->removeMod("pack"));
}

void WindowTest::namesWhileBusy() {
    // The page and the popup name the game while it compiles.
    write(base + "/hold", "");
    write(base + "/repo/target/release/rpxrecomp",
          ("#!/bin/sh\necho 'rpx-progress: stage 1 2 game'\nwhile [ -e " + base + "/hold ]; do sleep 0.05; done\n")
              .toUtf8(),
          true);
    nand->rebuildTitle(kSecond, markedName);
    nand->showProgress();
    CHECK(find("Step 1 of 2: Compiling " + markedName) && find("Compiling " + markedName + "\u2026"));
    CHECK(plain(markedName));
    QFile::remove(base + "/hold");
    CHECK(!nand->busy());
    press(Qt::Key_Escape);
    // A bundle to build again is named on the Storage page.
    const auto bundles = host.library.bundles;
    host.library.bundles = [](void *, const CafeUiBundle **list, uint32_t *count) {
        static const CafeUiBundle stale[] = {{CAFE_UI_BUNDLE_TITLE, 0, "/b/0005000010000002/title.so", "outdated"}};
        *list = stale;
        *count = 1;
    };
    NandStore::nameOf = [](const QString &) { return QString("<b>Stale</b>"); };
    nand->recheck();
    open(2);
    CHECK(plain("<b>Stale</b>"));
    host.library.bundles = bundles;
    NandStore::nameOf = {};
    nand->recheck();
    // The running title, also in a library without titles.
    session->launch(kSecond, markedName);
    guest->show(true);
    QTest::qWait(50);
    press(Qt::Key_Escape);
    TitleLibrary::setTitles(renamed, 0);
    open(0);
    CHECK(plain(markedName));
    TitleLibrary::setTitles(titles, 2);
    end({});
}

// Games that an update of Cafe made outdated: the Library counts them until none is left, and says first when
// the dump that Cafe's own files are compiled from is missing.
void WindowTest::outdatedGames() {
    static std::vector<CafeUiBundle> found;
    const auto bundles = host.library.bundles;
    host.library.bundles = [](void *, const CafeUiBundle **list, uint32_t *count) {
        *list = found.data(), *count = uint32_t(found.size());
    };
    host.library.rescan = [](void *, const CafeUiTitle **, uint32_t *count) { *count = 0; };
    const CafeUiBundle first{CAFE_UI_BUNDLE_TITLE, 0, "/b/0005000010000001/game.so", "old"},
        second{CAFE_UI_BUNDLE_TITLE, 0, "/b/0005000010000002/game.so", "old"},
        iosu{CAFE_UI_BUNDLE_IOSU, 0, "/iosu/iosu.so", ""}, root{CAFE_UI_BUNDLE_ROOT, 0, "/root/root.so", ""},
        oldRoot{CAFE_UI_BUNDLE_ROOT, 0, "/root/root.so", "old"};
    for (const char *low : {"10000001", "10000002"})
        write(base + "/nand/mlc/usr/title/00050000/" + low + "/code/game.rpx", "rpx");
    const auto show = [&](std::vector<CafeUiBundle> list) {
        found = std::move(list);
        TitleLibrary::reload();
        nand->recheck();
    };
    const QString kept = nand->dumpsPath();
    open(0);
    show({first, second, iosu, root});
    CHECK(find("2 games need compiling again. Each one compiles when you play it. Your saves stay.") &&
          find("Needs compiling again") && find("Play") && find("Play")->isEnabled() && !find("Open Storage"));
    // Without the dump, but with Cafe's own files ready, the games still compile.
    nand->setDumpPath(base + "/no dump");
    CHECK(find("2 games need compiling again. Each one compiles when you play it. Your saves stay.") &&
          !find("Open Storage"));
    show({first, iosu, oldRoot});
    CHECK(!nand->playBlocked().isEmpty() &&
          find("1 game needs compiling again before you can play. " + nand->playBlocked() + ".") &&
          find("Open Storage"));
    click(find("Open Storage"));
    CHECK(shell->property("page").toInt() == 2);
    nand->setDumpPath(kept);
    show({first, iosu, root});
    open(0);
    CHECK(find("1 game needs compiling again. It compiles when you play it. Your saves stay."));
    // Not now hides it until Cafe restarts.
    click(find("Not now"));
    CHECK(!find("Not now") && !find("1 game needs compiling again. It compiles when you play it. Your saves stay."));
    preferences->setProperty("setupDismissed", false);
    CHECK(find("1 game needs compiling again. It compiles when you play it. Your saves stay."));
    find("Not now")->forceActiveFocus(Qt::TabFocusReason);
    CHECK(focused() == "Not now");
    show({iosu, root});
    CHECK(scrollerOf(window.contentItem())->hasActiveFocus());
    CHECK(!find("1 game needs compiling again. It compiles when you play it. Your saves stay.") &&
          find("Not compiled yet"));
    host.library.bundles = bundles;
    host.library.rescan = nullptr;
    TitleLibrary::setTitles(titles, 2);
    nand->recheck();
    CHECK(find("Play") && find("Ready to play"));
}

void WindowTest::closing() {
    // With nothing to lose the window closes and Cafe quits.
    CHECK(quits == 1);
    window.close();
    CHECK(!window.isVisible() && quits == 2);
    // So does it when the application is already ending, whatever runs.
    write(base + "/repo/target/release/rpxrecomp", "#!/bin/sh\nsleep 30\n", true);
    window.show();
    nand->rebuildTitle(kFirst, "First");
    CHECK(nand->busy());
    window.rootObject()->setProperty("quitting", true);
    window.close();
    CHECK(!window.isVisible() && quits == 2);
    nand->cancel();
}

} // namespace

int main(int argc, char **argv) {
    WindowTest test(argc, argv);
    if (!test.start()) return 1;
    // The sections share one window and each goes on where the one before it left off, so they run only all of
    // them, in this order.
    const struct {
        const char *name;
        void (WindowTest::*run)();
    } sections[] = {
        {"library icons", &WindowTest::libraryIcons},
        {"key binding", &WindowTest::keyBinding},
        {"controller settings", &WindowTest::controllerSettings},
        {"controller buttons", &WindowTest::controllerButtons},
        {"controller models", &WindowTest::controllerModels},
        {"sliders and held keys", &WindowTest::slidersAndHeldKeys},
        {"cache and mod removal", &WindowTest::cacheAndModRemoval},
        {"unreadable mods folder", &WindowTest::unreadableModsFolder},
        {"logs", &WindowTest::logView},
        {"search", &WindowTest::librarySearch},
        {"library names", &WindowTest::libraryNames},
        {"starting and canceling", &WindowTest::startAndCancel},
        {"menu over a game", &WindowTest::menuOverGame},
        {"another title while one runs", &WindowTest::anotherTitle},
        {"stopping and quitting", &WindowTest::stopAndQuit},
        {"long names in a question", &WindowTest::longNames},
        {"mods while a game runs", &WindowTest::modsWhileRunning},
        {"save backups", &WindowTest::saveBackups},
        {"restoring a backup", &WindowTest::restoreBackup},
        {"game update", &WindowTest::gameUpdate},
        {"options of one game", &WindowTest::gameOptions},
        {"rows with a controller", &WindowTest::rowNavigation},
        {"starting strip and back link", &WindowTest::stripAndBackLink},
        {"missing HOME Menu", &WindowTest::missingHomeMenu},
        {"compiling for the running game", &WindowTest::compileRequest},
        {"shaders of a requested game", &WindowTest::compileShaders},
        {"request behind another build", &WindowTest::queuedRequest},
        {"changed game files", &WindowTest::changedFiles},
        {"crash and refusal", &WindowTest::crashAndRefusal},
        {"failed starts", &WindowTest::failedStarts},
        {"save failures", &WindowTest::saveFailures},
        {"playing during a build", &WindowTest::playDuringBuild},
        {"GamePad window menu", &WindowTest::gamePadMenu},
        {"Cafe replaced", &WindowTest::cafeReplaced},
        {"storage setup", &WindowTest::storageSetup},
        {"storage verify", &WindowTest::storageVerify},
        {"console files", &WindowTest::consoleFiles},
        {"storage reset", &WindowTest::storageReset},
        {"rows below and overlay", &WindowTest::rowsAndOverlay},
        {"empty library", &WindowTest::emptyLibrary},
        {"first setup", &WindowTest::firstSetup},
        {"dropped files", &WindowTest::droppedFiles},
        {"quitting during tasks", &WindowTest::quitDuringTasks},
        {"rebuild for changed mods", &WindowTest::modRebuild},
        {"browsing the mod catalog", &WindowTest::catalogBrowse},
        {"installing from the catalog", &WindowTest::catalogInstall},
        {"catalog errors", &WindowTest::catalogErrors},
        {"catalog and storage tasks", &WindowTest::catalogStorageTask},
        {"names shown as they are", &WindowTest::namesAsTheyAre},
        {"mod with native code", &WindowTest::nativeCodeMod},
        {"options of a Cemu pack", &WindowTest::cemuPackOptions},
        {"names while compiling and running", &WindowTest::namesWhileBusy},
        {"games outdated by an update", &WindowTest::outdatedGames},
        {"closing the window", &WindowTest::closing},
    };
    for (const auto &[name, run] : sections) {
        currentSection = name;
        (test.*run)();
    }
    std::printf("window: ok\n");
    return 0;
}

#include "window_test.moc"
