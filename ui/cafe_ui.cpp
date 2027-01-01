#include "cafe_ui.h"
#include "controllers.h"
#include "crashreport.h"
#include "guestview.h"
#include "logs.h"
#include "nandstore.h"
#include "preferences.h"
#include "screenawake.h"
#include "session.h"
#include "titles.h"
#include "typeface.h"
#include <QAnimationDriver>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QQuickGraphicsConfiguration>
#include <QQuickGraphicsDevice>
#include <QQuickStyle>
#include <QQuickView>
#include <QScreen>
#include <QSettings>
#include <QTimer>
#include <QVulkanInstance>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {
std::atomic<bool> quit_requested{false}, window_active{false};
QPointer<QQuickView> main_view;
std::mutex app_lock;
QCoreApplication *running_app;
bool controller_key; // main thread, while cafe_ui_key delivers a controller's key

// cafe_ui_quit may come from any thread while the application is being set up or torn down.
struct AppScope {
    explicit AppScope(QCoreApplication *app) {
        std::lock_guard guard(app_lock);
        running_app = app;
    }
    ~AppScope() {
        std::lock_guard guard(app_lock);
        running_app = nullptr;
    }
};

// The basic render loop shares the guest's Vulkan queue but defaults to a 16 ms animation tick.
class AnimationClock : public QAnimationDriver {
    QTimer timer;
    QMetaObject::Connection rateChanged;
    const CafeUiHost &host;

    void setRate(qreal hz) {
        host.setting(host.user, "screen.hz", hz);
        timer.setInterval(hz > 0 ? qMax(1, qRound(1000 / hz)) : 16);
    }

    void followScreen(QScreen *screen) {
        disconnect(rateChanged);
        setRate(screen ? screen->refreshRate() : 0);
        if (screen) rateChanged = connect(screen, &QScreen::refreshRateChanged, this, &AnimationClock::setRate);
    }

public:
    AnimationClock(QWindow &window, const CafeUiHost &host) : host(host) {
        timer.setTimerType(Qt::PreciseTimer);
        followScreen(window.screen());
        connect(&window, &QWindow::screenChanged, this, &AnimationClock::followScreen);
        connect(this, &QAnimationDriver::started, &timer, [this] { timer.start(); });
        connect(this, &QAnimationDriver::stopped, &timer, &QTimer::stop);
        connect(&timer, &QTimer::timeout, this, &QAnimationDriver::advance);
        install();
    }
    ~AnimationClock() override { uninstall(); }
};

// Quitting closes every window, which a user closing the GamePad's window must be told from. A window
// losing its surface releases its swapchain, which waits for the shared queue: application filters
// see the event before the render loop's own filter on the window does.
struct QuitWatcher : QObject {
    bool quitting = false;
    bool eventFilter(QObject *object, QEvent *event) override {
        if (event->type() == QEvent::Quit) {
            quitting = true;
            // Else the window would refuse to close and ask first.
            if (main_view) main_view->rootObject()->setProperty("quitting", true);
        }
        if (event->type() == QEvent::PlatformSurface && object->isWindowType() &&
            static_cast<QPlatformSurfaceEvent *>(event)->surfaceEventType() ==
                QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
            GuestView::holdQueue();
        return false;
    }
};

// Tells Preferences whether the main window's last key or click came from a controller, and whether the
// mouse was used last.
struct InputWatcher : QObject {
    Preferences *preferences = nullptr;
    QPointF pointer;
    bool eventFilter(QObject *, QEvent *event) override {
        switch (event->type()) {
        case QEvent::ShortcutOverride: // a key that opens the menu comes only as this
        case QEvent::KeyPress:
            preferences->noteInput(controller_key);
            // The desktop's own file and color pickers do not hear the controller, and Cafe's do.
            QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, controller_key);
            preferences->notePointer(false);
            break;
        case QEvent::MouseMove:
            // Qt also sends one when the scene changes under a resting mouse.
            if (const QPointF at = static_cast<QMouseEvent *>(event)->globalPosition();
                at != std::exchange(pointer, at))
                preferences->notePointer(true);
            break;
        case QEvent::MouseButtonPress:
        case QEvent::TouchBegin:
        case QEvent::Wheel:
            preferences->noteInput(false);
            QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, false);
            preferences->notePointer(true);
            break;
        default: break;
        }
        return false;
    }
};

// Destroying the windows releases their swapchains and Qt's Vulkan objects, which wait for the shared
// queue. Taken once the event loop has ended, and kept until the windows are gone.
struct TeardownHold {
    void take() { GuestView::holdQueue(); }
    ~TeardownHold() { GuestView::releaseQueue(); }
};

// Development hooks: CAFE_UI_SIZE=WxH, CAFE_UI_KEYS=Esc@2000,Shift+Tab@2500,... presses each key at its time
// in milliseconds, and CAFE_UI_SHOT=file.png saves the window after CAFE_UI_SHOT_MS (default 4000), then
// exits. CAFE_UI_GAMEPAD_SHOT=file.png saves the GamePad's window then too, and
// CAFE_UI_TAP=XxY@ms,... taps that window at the given pixels.
void install_dev_hooks(QQuickView &view, QQuickView &gamepad) {
    for (const QString &entry : qEnvironmentVariable("CAFE_UI_TAP").split(',', Qt::SkipEmptyParts)) {
        const QStringList parts = entry.split('@'), position = parts[0].split('x');
        const QPointF point(position.value(0).toDouble(), position.value(1).toDouble());
        QTimer::singleShot(parts.value(1).toInt(), &gamepad, [&gamepad, point] {
            QMouseEvent press(QEvent::MouseButtonPress, point, point, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(&gamepad, &press);
            QTimer::singleShot(200, &gamepad, [&gamepad, point] {
                QMouseEvent release(QEvent::MouseButtonRelease, point, point, Qt::LeftButton, Qt::NoButton,
                                    Qt::NoModifier);
                QCoreApplication::sendEvent(&gamepad, &release);
            });
        });
    }
    for (const QString &entry : qEnvironmentVariable("CAFE_UI_KEYS").split(',', Qt::SkipEmptyParts)) {
        const QStringList parts = entry.split('@');
        const QKeyCombination combination = QKeySequence::fromString(parts[0])[0];
        QTimer::singleShot(parts.value(1).toInt(), &view, [&view, combination] {
            QKeyEvent press(QEvent::KeyPress, combination.key(), combination.keyboardModifiers());
            QCoreApplication::sendEvent(&view, &press);
            // The guest samples input once per frame.
            QTimer::singleShot(200, &view, [&view, combination] {
                QKeyEvent release(QEvent::KeyRelease, combination.key(), combination.keyboardModifiers());
                QCoreApplication::sendEvent(&view, &release);
            });
        });
    }
    if (const QString shot = qEnvironmentVariable("CAFE_UI_SHOT"); !shot.isEmpty()) {
        QTimer::singleShot(qEnvironmentVariableIntValue("CAFE_UI_SHOT_MS") ?: 4000, &view, [&view, &gamepad, shot] {
            // A grabbed frame never reaches afterFrameEnd.
            view.grabWindow().save(shot);
            GuestView::releaseQueue();
            if (const QString path = qEnvironmentVariable("CAFE_UI_GAMEPAD_SHOT"); !path.isEmpty()) {
                gamepad.grabWindow().save(path);
                GuestView::releaseQueue();
            }
            QGuiApplication::quit();
        });
    }
}
} // namespace

extern "C" const char *const *cafe_ui_instance_extensions(uint32_t *count) {
    static const std::vector<QByteArray> names = [] {
        std::vector<QByteArray> result;
        for (const QByteArray &name : QQuickGraphicsConfiguration::preferredInstanceExtensions())
            result.push_back(name);
        for (const char *name : {"VK_KHR_surface", "VK_KHR_xcb_surface", "VK_KHR_xlib_surface",
                                 "VK_KHR_wayland_surface", "VK_KHR_win32_surface"})
            result.push_back(name);
        return result;
    }();
    static const std::vector<const char *> pointers = [] {
        std::vector<const char *> result;
        for (const QByteArray &name : names) result.push_back(name.constData());
        return result;
    }();
    *count = uint32_t(pointers.size());
    return pointers.data();
}

extern "C" int cafe_ui_run(const CafeUiHost *host) {
    qputenv("QSG_RENDER_LOOP", "basic");
    int argc = 1;
    char name[] = "cafe";
    char *argv[] = {name, nullptr};
    QGuiApplication app(argc, argv);
    app.setApplicationVersion(host->version);
    LogCapture logs;
    std::fprintf(stderr, "Cafe %s\n", host->version);
    AppScope scope(&app);
    QuitWatcher watcher;
    app.installEventFilter(&watcher);
    bool fullscreen = false; // whether the window was last asked to fill the screen
    QQuickStyle::setStyle("Basic");
    // The interface's typeface comes with the library, so a machine without it looks the same.
    useTypeface(":/fonts");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);

    QVulkanInstance instance;
    instance.setVkInstance(host->instance);
    if (!instance.create()) {
        std::fprintf(stderr, "cafe: cannot use the Vulkan instance\n");
        return 1;
    }
    GuestView::setHost(host);
    Session::setHost(host);
    Preferences::setHost(host);
    Controllers::setHost(host);
    NandStore::setHost(&host->library);
    TitleLibrary::setHost(&host->library);
    TitleLibrary::setTitles(host->library.titles, host->library.title_count);
    TitleLibrary::reload();
    NandStore::onTitlesBuilt = [] { TitleLibrary::reload(); };
    NandStore::isReady = [](const QString &id) { return TitleLibrary::ready(id.toULongLong(nullptr, 16)); };
    NandStore::isStandalone = [](const QString &id) { return TitleLibrary::standalone(id.toULongLong(nullptr, 16)); };
    NandStore::nameOf = [](const QString &id) { return TitleLibrary::name(id.toULongLong(nullptr, 16)); };

    NandStore::shaderEnvironment = Preferences::shaderEnvironment;
    NandStore::isRunning = [host](const QString &id) {
        return host->title_id(host->user) == id.toULongLong(nullptr, 16);
    };

    ScreenAwake awake;
    TeardownHold teardown;
    QQuickView view;
    AnimationClock clock(view, *host);
#ifdef CAFE_QML_DIR
    view.engine()->addImportPath(QStringLiteral(CAFE_QML_DIR));
#endif
    view.setMinimumSize({760, 480});
    // The GamePad's window shares the engine, and with it the preferences.
    QQuickView gamepad_view(view.engine(), nullptr);
    // Without vsync Qt presents in mailbox mode, or immediate where mailbox is missing. Vsync on Wayland
    // can stall the GUI thread on swap during a screencast.
    const int swap_interval = Preferences::saved("vsync").toBool() ? 1 : 0;
    for (QQuickView *window : {&view, &gamepad_view}) {
        auto format = window->requestedFormat();
        format.setSwapInterval(swap_interval);
        window->setFormat(format);
        window->setVulkanInstance(&instance);
        window->setGraphicsDevice(
            QQuickGraphicsDevice::fromDeviceObjects(host->gpu, host->device, host->queue_family, 0));
        QQuickGraphicsConfiguration config;
        config.setDeviceExtensions({"VK_KHR_swapchain"});
        window->setGraphicsConfiguration(config);
        window->setResizeMode(QQuickView::SizeRootObjectToView);
    }
    view.setTitle("Cafe");
    gamepad_view.setTitle("Cafe GamePad");
    gamepad_view.resize(854, 480);
    const QStringList size = qEnvironmentVariable("CAFE_UI_SIZE", "1280x720").split('x');
    view.resize(size.value(0).toInt(), size.value(1).toInt());
    // As it was closed, if a screen has room for it.
    bool maximized = false;
    if (!qEnvironmentVariableIsSet("CAFE_UI_SIZE")) {
        const QSettings saved("cafe", "cafe");
        const QSize last = saved.value("window/size").toSize();
        maximized = saved.value("window/maximized").toBool();
        for (const QScreen *screen : app.screens())
            if (!last.isEmpty() && last.boundedTo(screen->availableSize()) == last) view.resize(last);
        QObject::connect(&view, &QQuickWindow::closing, &view, [&view] {
            if (view.visibility() != QWindow::Windowed && view.visibility() != QWindow::Maximized) return;
            QSettings now("cafe", "cafe");
            now.setValue("window/maximized", view.visibility() == QWindow::Maximized);
            if (view.visibility() == QWindow::Windowed) now.setValue("window/size", view.size());
        });
    }
    // Qt adopts the guest device and queue. Check the actual surface before
    // Qt tries to build a swapchain on a GPU that cannot present to it.
    view.create();
    const auto surface = QVulkanInstance::surfaceForWindow(&view);
    const auto support = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(
        instance.getInstanceProcAddr("vkGetPhysicalDeviceSurfaceSupportKHR"));
    VkBool32 supported = VK_FALSE;
    if (!surface || !support || support(host->gpu, host->queue_family, surface, &supported) != VK_SUCCESS ||
        !supported) {
        std::fprintf(stderr, "Cafe cannot present to this display with the selected Vulkan driver. "
                             "Select a GPU and driver that support this window system.\n");
        return 1;
    }
    // Qt.quit() only emits this signal; a QQuickView does not quit by itself.
    QObject::connect(view.engine(), &QQmlEngine::quit, &app, &QCoreApplication::quit);
    view.engine()->addImageProvider("title", new TitleIcons);
    view.setSource(QUrl("qrc:/qt/qml/Cafe/Ui/Main.qml"));
    if (view.status() != QQuickView::Ready) {
        for (const auto &error : view.errors()) std::fprintf(stderr, "cafe: %s\n", qPrintable(error.toString()));
        return 1;
    }
    gamepad_view.setSource(QUrl("qrc:/qt/qml/Cafe/Ui/GamePad.qml"));
    if (gamepad_view.status() != QQuickView::Ready) {
        for (const auto &error : gamepad_view.errors())
            std::fprintf(stderr, "cafe: %s\n", qPrintable(error.toString()));
        return 1;
    }
    main_view = &view;
    QObject::connect(&app, &QGuiApplication::focusWindowChanged, &view,
                     [](QWindow *focus) { window_active = focus != nullptr; });
    // Follow the main view's first frame, since the hidden GamePad cannot render its own.
    auto *guest = view.rootObject()->findChild<GuestView *>();
    auto *preferences = view.engine()->singletonInstance<Preferences *>("Cafe.Ui", "Preferences");
    // It sends what the user set for the controllers, which count before the settings page is ever opened.
    auto *controllers = view.engine()->singletonInstance<Controllers *>("Cafe.Ui", "Controllers");
    auto *nand = view.engine()->singletonInstance<NandStore *>("Cafe.Ui", "NandStore");
    InputWatcher input;
    input.preferences = preferences;
    view.installEventFilter(&input);
    // The menu asks for the focus of the GamePad's window. A compositor can refuse, as Wayland's do after a
    // controller's button. The main window gets the focus when the GamePad's window goes until play goes on.
    bool menu_open = false, gamepad_away = false;
    const auto show_gamepad = [guest, preferences, &gamepad_view, &gamepad_away] {
        gamepad_view.setVisible(guest->live() && preferences->effective("gamepad").toInt() == 2 && !gamepad_away);
    };
    QTimer refused;
    refused.setSingleShot(true);
    refused.setInterval(300);
    QObject::connect(&refused, &QTimer::timeout, &gamepad_view, [&gamepad_view, &gamepad_away, show_gamepad] {
        gamepad_away = gamepad_view.isActive();
        show_gamepad();
    });
    QObject::connect(preferences, &Preferences::changed, &gamepad_view,
                     [preferences, &menu_open, &gamepad_away, &refused] {
                         if (preferences->menuOpen() == menu_open) return;
                         menu_open = !menu_open;
                         gamepad_away = false;
                         if (menu_open) refused.start();
                         else refused.stop();
                     });
    QObject::connect(guest, &GuestView::liveChanged, &gamepad_view, show_gamepad);
    QObject::connect(preferences, &Preferences::changed, &gamepad_view, show_gamepad);
    const auto keep_awake = [guest, preferences, &awake] { awake.set(guest->live() && !preferences->menuOpen()); };
    QObject::connect(guest, &GuestView::liveChanged, &gamepad_view, keep_awake);
    QObject::connect(preferences, &Preferences::changed, &gamepad_view, keep_awake);
    QObject::connect(&gamepad_view, &QQuickWindow::closing, preferences, [preferences, &watcher] {
        if (!watcher.quitting) preferences->setEffective("gamepad", 1);
    });
    // The window follows the fullscreen preference, and the preference follows the window manager.
    const auto apply_fullscreen = [preferences, &view, &fullscreen] {
        const bool wanted = preferences->values().value("fullscreen").toBool();
        if (wanted == fullscreen) return;
        fullscreen = wanted;
        view.setVisibility(wanted ? QWindow::FullScreen : QWindow::Windowed);
    };
    QObject::connect(preferences, &Preferences::changed, &view, apply_fullscreen);
    QObject::connect(
        &app, &QGuiApplication::applicationStateChanged, preferences,
        [preferences](Qt::ApplicationState state) { preferences->setAppActive(state == Qt::ApplicationActive); });
    // Closing the main window ends the run, also while the GamePad's window is open. Main.qml does it.
    app.setQuitOnLastWindowClosed(false);
    show_gamepad();
    apply_fullscreen();
    if (!view.isVisible()) maximized ? view.showMaximized() : view.show();
    QObject::connect(&view, &QWindow::visibilityChanged, preferences,
                     [preferences, &fullscreen](QWindow::Visibility visibility) {
                         // Hidden and minimized say nothing about it.
                         if (visibility == QWindow::Windowed || visibility == QWindow::Maximized ||
                             visibility == QWindow::FullScreen)
                             preferences->set("fullscreen", fullscreen = visibility == QWindow::FullScreen);
                     });
    auto *session = view.rootObject()->findChild<Session *>();
    const auto prepare = [host, nand] {
        if (!qEnvironmentVariableIsSet("RECOMP_FW_IMG") && nand->hasFirmware())
            qputenv("RECOMP_FW_IMG", nand->firmwarePath().toUtf8());
        host->text(host->user, "audio.device", Preferences::outputDevice().constData());
    };
    QObject::connect(session, &Session::launchRequested, &view, [=](const QString &id, const QString &) {
        QSettings("cafe", "cafe").sync();
        Preferences::applyGameSettings(id);
        preferences->resend();
        controllers->resend();
        prepare();
        host->launch(host->user, id.toULongLong(nullptr, 16));
    });
    if (host->boot) {
        prepare();
        host->boot(host->user);
    }
    install_dev_hooks(view, gamepad_view);
    QTimer events;
    events.setTimerType(Qt::PreciseTimer);
    events.setSingleShot(true);
    QObject::connect(&events, &QTimer::timeout, &app, [&events, host] {
        if (const int delay = host->poll_events(host->user)) events.start(delay);
    });
    events.start(0);
    const int status = quit_requested ? 0 : app.exec();
    window_active = false;
    teardown.take();
    return status;
}

extern "C" void cafe_ui_environment(void (*set)(const char *name, const char *value)) {
    Preferences::exportEnvironment(set);
}

extern "C" void cafe_ui_quit() {
    quit_requested = true;
    std::lock_guard guard(app_lock);
    if (running_app) QMetaObject::invokeMethod(running_app, &QCoreApplication::quit, Qt::QueuedConnection);
}

extern "C" void cafe_ui_frame_ready() {
    std::lock_guard guard(app_lock);
    GuestView::frameReady();
}

extern "C" void cafe_ui_missing_title(uint64_t id, bool home_pressed, uint64_t wanted) {
    std::lock_guard guard(app_lock);
    if (!running_app) return;
    QMetaObject::invokeMethod(
        running_app,
        [id, home_pressed, wanted] {
            if (main_view) main_view->rootObject()->findChild<Session *>()->missing(id, home_pressed, wanted);
        },
        Qt::QueuedConnection);
}

extern "C" bool cafe_ui_compile_title(uint64_t id) {
    std::lock_guard guard(app_lock);
    if (!running_app) return false;
    QMetaObject::invokeMethod(
        running_app,
        [id] {
            if (main_view) main_view->rootObject()->findChild<Session *>()->compile(id);
        },
        Qt::QueuedConnection);
    return true;
}

static void title_returned(const char *message, const char *path) {
    std::lock_guard guard(app_lock);
    if (!running_app) return;
    QMetaObject::invokeMethod(
        running_app,
        [error = QString::fromUtf8(message), report = QString::fromUtf8(path)] {
            if (!main_view) return;
            GuestView::endSession();
            Preferences::applyGameSettings({});
            auto *session = main_view->rootObject()->findChild<Session *>();
            session->returned(error, report, report.isEmpty() ? QString() : crash_report_title(report));
        },
        Qt::QueuedConnection);
}

static void save_failed(uint64_t id, int error, bool over) {
    std::lock_guard guard(app_lock);
    if (!running_app) return;
    QMetaObject::invokeMethod(
        running_app,
        [id, error, over] {
            if (main_view) main_view->rootObject()->findChild<Session *>()->saveFailed(id, error, over);
        },
        Qt::QueuedConnection);
}

extern "C" int cafe_ui_input_target() {
    if (Controllers::capturing()) return CAFE_UI_INPUT_NONE;
    if (GuestView::hasInput()) return CAFE_UI_INPUT_GUEST;
    return window_active ? CAFE_UI_INPUT_MENU : CAFE_UI_INPUT_NONE;
}

// Another window than the main one is the GamePad's, which has only Escape, or a file or color picker of Qt's:
// B closes it, L and R step through its list and buttons, and its buttons take only Space.
static int picker_key(QWindow *window, int key) {
    const auto *picker = qobject_cast<QQuickWindow *>(window);
    const QQuickItem *item = picker ? picker->activeFocusItem() : nullptr;
    switch (key) {
    case Qt::Key_Back: return Qt::Key_Escape;
    case Qt::Key_PageUp: return Qt::Key_Backtab;
    case Qt::Key_PageDown: return Qt::Key_Tab;
    case Qt::Key_Return: return item && item->inherits("QQuickButton") ? Qt::Key_Space : key;
    default: return key;
    }
}

extern "C" void cafe_ui_key(int key, bool down, bool repeat) {
    std::lock_guard guard(app_lock);
    if (!running_app) return;
    QMetaObject::invokeMethod(
        running_app,
        [key, down, repeat] {
            if (!main_view) return;
            QWindow *focus = QGuiApplication::focusWindow();
            const bool other = focus && focus != main_view;
            QKeyEvent event(down ? QEvent::KeyPress : QEvent::KeyRelease, other ? picker_key(focus, key) : key,
                            Qt::NoModifier, QString(), repeat);
            controller_key = true;
            QCoreApplication::sendEvent(other ? focus : main_view.data(), &event);
            controller_key = false;
        },
        Qt::QueuedConnection);
}

int main(int argc, char **argv) {
    const CafeFrontend frontend{cafe_ui_environment,
                                cafe_ui_instance_extensions,
                                cafe_ui_run,
                                cafe_ui_quit,
                                cafe_ui_frame_ready,
                                cafe_ui_input_target,
                                cafe_ui_key,
                                cafe_ui_missing_title,
                                cafe_ui_compile_title,
                                title_returned,
                                save_failed};
    return runtime_main(argc, argv, frontend);
}
