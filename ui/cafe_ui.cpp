#include "cafe_ui.h"
#include "guestview.h"
#include "logs.h"
#include "nandstore.h"
#include "preferences.h"
#include "session.h"
#include "titles.h"
#include <QFont>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QKeySequence>
#include <QPointer>
#include <QQuickGraphicsConfiguration>
#include <QQuickGraphicsDevice>
#include <QQuickStyle>
#include <QQuickView>
#include <QTimer>
#include <QVulkanInstance>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

// A library loaded at run time does not get its module registered by Qt's plugin machinery.
void qml_register_types_Cafe_Ui();

static void register_module() {
    Q_INIT_RESOURCE(qmake_Cafe_Ui);
    Q_INIT_RESOURCE(qmlcache_cafe_ui);
    Q_INIT_RESOURCE(cafe_ui_raw_qml_0);
    qml_register_types_Cafe_Ui();
}

namespace {
std::atomic<bool> quit_requested{false}, window_active{false};
QPointer<QQuickView> main_view;
std::mutex app_lock;
QCoreApplication *running_app;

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

// Development hooks: CAFE_UI_SIZE=WxH, CAFE_UI_KEYS=Esc@2000,Shift+Tab@2500,... presses each key at its time
// in milliseconds, and CAFE_UI_SHOT=file.png saves the window after CAFE_UI_SHOT_MS (default 4000), then
// exits.
void install_dev_hooks(QQuickView &view) {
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
        QTimer::singleShot(qEnvironmentVariableIntValue("CAFE_UI_SHOT_MS") ?: 4000, &view, [&view, shot] {
            view.grabWindow().save(shot);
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
        for (const char *name : {"VK_KHR_surface", "VK_KHR_xcb_surface", "VK_KHR_xlib_surface", "VK_KHR_wayland_surface"})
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
    LogModel::capture();
    qputenv("QSG_RENDER_LOOP", "basic");
    int argc = 1;
    char name[] = "cafe";
    char *argv[] = {name, nullptr};
    QGuiApplication app(argc, argv);
    AppScope scope(&app);
    QQuickStyle::setStyle("Basic");
    app.setFont(QFont("Fira Sans"));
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
    NandStore::setHost(host);
    TitleLibrary::setTitles(host->titles, host->title_count);

    register_module();
    QQuickView view;
    view.setVulkanInstance(&instance);
    view.setGraphicsDevice(QQuickGraphicsDevice::fromDeviceObjects(host->gpu, host->device, host->queue_family, 0));
    QQuickGraphicsConfiguration config;
    config.setDeviceExtensions({"VK_KHR_swapchain"});
    view.setGraphicsConfiguration(config);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.setTitle("Cafe");
    const QStringList size = qEnvironmentVariable("CAFE_UI_SIZE", "1280x720").split('x');
    view.resize(size.value(0).toInt(), size.value(1).toInt());
    view.engine()->addImageProvider("title", new TitleIcons);
    view.setSource(QUrl("qrc:/qt/qml/Cafe/Ui/Main.qml"));
    if (view.status() != QQuickView::Ready) {
        for (const auto &error : view.errors()) std::fprintf(stderr, "cafe: %s\n", qPrintable(error.toString()));
        return 1;
    }
    main_view = &view;
    QObject::connect(&view, &QWindow::activeChanged, &view, [&view] { window_active = view.isActive(); });
    view.show();
    install_dev_hooks(view);
    if (quit_requested) return 0;
    const int status = app.exec();
    window_active = false;
    if (auto *guest = view.rootObject()->findChild<GuestView *>()) guest->releaseQueue();
    return status;
}

extern "C" void cafe_ui_quit() {
    quit_requested = true;
    std::lock_guard guard(app_lock);
    if (running_app) QMetaObject::invokeMethod(running_app, &QCoreApplication::quit, Qt::QueuedConnection);
}

extern "C" void cafe_ui_frame_ready() { GuestView::frameReady(); }

extern "C" int cafe_ui_input_target() {
    if (GuestView::hasInput()) return CAFE_UI_INPUT_GUEST;
    return window_active ? CAFE_UI_INPUT_MENU : CAFE_UI_INPUT_NONE;
}

extern "C" void cafe_ui_key(int key, bool down, bool repeat) {
    std::lock_guard guard(app_lock);
    if (!running_app) return;
    QMetaObject::invokeMethod(running_app, [key, down, repeat] {
        if (!main_view) return;
        QKeyEvent event(down ? QEvent::KeyPress : QEvent::KeyRelease, key, Qt::NoModifier, QString(), repeat);
        QCoreApplication::sendEvent(main_view, &event);
    }, Qt::QueuedConnection);
}
