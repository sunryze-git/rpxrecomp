#include "gpu.h"
#include <QFont>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QQuickGraphicsConfiguration>
#include <QQuickGraphicsDevice>
#include <QQuickStyle>
#include <QQuickView>
#include <QTimer>
#include <QVulkanInstance>
#include <cstdio>
#include <cstdlib>
#include <exception>

int main(int argc, char **argv) {
    try {
        QGuiApplication app(argc, argv);
        QQuickStyle::setStyle("Basic");
        app.setFont(QFont("Fira Sans"));
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);

        const bool baseline = std::getenv("SPIKE_BASELINE");
        QVulkanInstance instance;
        QQuickView view;
        if (baseline) {
            // Qt creates its own instance and device; no guest image is shown.
            instance.setExtensions(QQuickGraphicsConfiguration::preferredInstanceExtensions());
            if (!instance.create()) throw std::runtime_error("QVulkanInstance::create failed");
            view.setVulkanInstance(&instance);
        } else {
            spike::create_instance();
            spike::create_device();
            spike::Gpu &gpu = spike::gpu();
            instance.setVkInstance(gpu.instance);
            if (!instance.create()) throw std::runtime_error("QVulkanInstance::create failed");
            view.setVulkanInstance(&instance);
            view.setGraphicsDevice(
                QQuickGraphicsDevice::fromDeviceObjects(gpu.physical, gpu.device, gpu.family, 0));
            QQuickGraphicsConfiguration config;
            config.setDeviceExtensions({"VK_KHR_swapchain"});
            view.setGraphicsConfiguration(config);
        }
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.setTitle("Cafe UI spike");
        const QStringList size = qEnvironmentVariable("SPIKE_SIZE", "1280x720").split('x');
        view.resize(size.value(0).toInt(), size.value(1).toInt());
        view.loadFromModule("Cafe.Spike", "Main");
        if (view.status() != QQuickView::Ready) throw std::runtime_error("QML did not load");

        view.show();
        if (const int presses = qEnvironmentVariableIntValue("SPIKE_TAB")) {
            QTimer::singleShot(1500, &app, [&view, presses] {
                for (int i = 0; i < presses; ++i) {
                    QKeyEvent press(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
                    QKeyEvent release(QEvent::KeyRelease, Qt::Key_Tab, Qt::NoModifier);
                    QCoreApplication::sendEvent(&view, &press);
                    QCoreApplication::sendEvent(&view, &release);
                }
            });
        }
        if (const char *shot = std::getenv("SPIKE_SHOT")) {
            QTimer::singleShot(qEnvironmentVariableIntValue("SPIKE_SHOT_MS") ?: 4000, &app, [&view, &app, path = QString(shot)] {
                view.grabWindow().save(path);
                app.quit();
            });
        }
        const int status = app.exec();
        spike::stop_producer();
        return status;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "spike: %s\n", e.what());
        return 1;
    }
}
