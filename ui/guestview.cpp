#include "guestview.h"
#include <QFocusEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QtQuick/qsgtexture_platform.h>
#include <atomic>
#include <mutex>

namespace {
const CafeUiHost *host;
std::mutex active_lock;
GuestView *active;
std::atomic<bool> frame_pending{false};
std::atomic<int> focused_views{0};
} // namespace

void GuestView::setHost(const CafeUiHost *value) { host = value; }

bool GuestView::hasInput() { return focused_views > 0; }

GuestView::GuestView(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    setAcceptedMouseButtons(Qt::LeftButton);
    std::lock_guard guard(active_lock);
    active = this;
}

GuestView::~GuestView() {
    std::lock_guard guard(active_lock);
    if (active == this) active = nullptr;
    if (focused) --focused_views;
    frame_pending = false; // a queued update for this view is dropped with it
}

void GuestView::frameReady() {
    if (frame_pending.exchange(true)) return;
    std::lock_guard guard(active_lock);
    if (!active) {
        frame_pending = false;
        return;
    }
    QMetaObject::invokeMethod(active, [view = active] {
        frame_pending = false;
        view->update();
    }, Qt::QueuedConnection);
}

// The render loop is the basic one, so these run on the thread that owns the host's recorder.
void GuestView::itemChange(ItemChange change, const ItemChangeData &value) {
    if (change == ItemSceneChange && value.window) {
        QQuickWindow *window = value.window;
        connect(window, &QQuickWindow::beforeSynchronizing, this, &GuestView::compose, Qt::DirectConnection);
        // Qt's submit and present on the shared graphics queue must not overlap the host's submits.
        connect(window, &QQuickWindow::beforeRendering, this, [this] {
            if (std::exchange(holding, true)) return;
            host->lock_queue(host->user);
        }, Qt::DirectConnection);
        connect(window, &QQuickWindow::afterFrameEnd, this, &GuestView::releaseQueue, Qt::DirectConnection);
    }
    QQuickItem::itemChange(change, value);
}

void GuestView::focusInEvent(QFocusEvent *event) {
    if (!std::exchange(focused, true)) ++focused_views;
    QQuickItem::focusInEvent(event);
}

void GuestView::focusOutEvent(QFocusEvent *event) {
    if (std::exchange(focused, false)) --focused_views;
    QQuickItem::focusOutEvent(event);
}

void GuestView::releaseQueue() {
    if (!std::exchange(holding, false)) return;
    host->unlock_queue(host->user);
}

void GuestView::compose() {
    // The host's submits below lock the queue, so a hold left by a frame that did not end must go.
    releaseQueue();
    const qreal ratio = window()->effectiveDevicePixelRatio();
    const uint32_t width = uint32_t(qRound(this->width() * ratio)), height = uint32_t(qRound(this->height() * ratio));
    const bool shown = width && height && host->frame(host->user, width, height, &frame);
    if (shown != has_frame) {
        has_frame = shown;
        QMetaObject::invokeMethod(this, &GuestView::liveChanged, Qt::QueuedConnection);
    }
}

QSGNode *GuestView::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    if (!has_frame) {
        delete old;
        return nullptr;
    }
    auto *node = static_cast<QSGSimpleTextureNode *>(old);
    if (!node) {
        node = new QSGSimpleTextureNode;
        node->setOwnsTexture(true);
        node->setFiltering(QSGTexture::Linear);
    }
    node->setTexture(QNativeInterface::QSGVulkanTexture::fromNative(
        frame.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, window(), QSize(frame.width, frame.height)));
    node->setRect(boundingRect());
    return node;
}

void GuestView::keyPressEvent(QKeyEvent *event) {
    if (event->isAutoRepeat()) return;
    host->key(host->user, event->key(), true);
}

void GuestView::keyReleaseEvent(QKeyEvent *event) {
    if (event->isAutoRepeat()) return;
    host->key(host->user, event->key(), false);
}

void GuestView::pointer(QMouseEvent *event, bool pressed) {
    host->pointer(host->user, float(event->position().x()), float(event->position().y()), float(width()),
                  float(height()), pressed);
}

void GuestView::mousePressEvent(QMouseEvent *event) { pointer(event, true); }
void GuestView::mouseMoveEvent(QMouseEvent *event) { pointer(event, event->buttons() & Qt::LeftButton); }
void GuestView::mouseReleaseEvent(QMouseEvent *event) { pointer(event, false); }
