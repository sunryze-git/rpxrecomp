#include "guestview.h"
#include "gpu.h"
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QtQuick/qsgtexture_platform.h>
#include <cstdio>

namespace {
// Held by the render thread from the start of a Qt frame to its end, so that Qt's submit and
// present never overlap a guest submit on the shared queue.
thread_local bool holding = false;
void lock_queue() {
    if (holding) return;
    spike::gpu().queue_lock.lock();
    holding = true;
}
void unlock_queue() {
    if (!holding) return;
    holding = false;
    spike::gpu().queue_lock.unlock();
}
} // namespace

GuestView::GuestView(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    timer.setInterval(500);
    connect(&timer, &QTimer::timeout, this, &GuestView::sample);
    timer.start();
}

void GuestView::itemChange(ItemChange change, const ItemChangeData &value) {
    if (change == ItemSceneChange && value.window) {
        QQuickWindow *window = value.window;
        if (!qEnvironmentVariableIsSet("SPIKE_NOLOCK")) {
            connect(window, &QQuickWindow::beforeRendering, this, lock_queue, Qt::DirectConnection);
            connect(window, &QQuickWindow::afterFrameEnd, this, unlock_queue, Qt::DirectConnection);
        }
        connect(window, &QQuickWindow::frameSwapped, this, [this] {
            ++swapped;
            update();
        });
        window->update();
    }
    QQuickItem::itemChange(change, value);
}

QSGNode *GuestView::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    spike::Gpu &g = spike::gpu();
    if (!g.device) {
        delete old;
        return nullptr;
    }
    auto *node = static_cast<QSGSimpleTextureNode *>(old);
    if (!node) {
        node = new QSGSimpleTextureNode;
        node->setOwnsTexture(true);
        node->setFiltering(QSGTexture::Linear);
    }
    const uint32_t image = g.newest;
    if (image != last_image || !node->texture()) {
        node->setTexture(QNativeInterface::QSGVulkanTexture::fromNative(
            g.images[image], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, window(),
            QSize(spike::kWidth, spike::kHeight)));
        last_image = image;
        ++shown;
    }
    node->setRect(boundingRect());
    return node;
}

void GuestView::sample() {
    const double seconds = timer.interval() / 1000.0;
    const uint64_t produced = spike::gpu().produced, shown_now = shown, swapped_now = swapped;
    producer_fps = (produced - last_produced) / seconds;
    shown_fps = (shown_now - last_shown) / seconds;
    window_fps = (swapped_now - last_swapped) / seconds;
    last_produced = produced;
    last_shown = shown_now;
    last_swapped = swapped_now;
    std::fprintf(stderr, "guest %.1f fps, new images shown %.1f fps, window %.1f fps\n", producer_fps, shown_fps,
                 window_fps);
    emit statsChanged();
}
