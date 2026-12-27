#include "guestview.h"
#include "latinkey.h"
#include "remote.h"
#include <QCoreApplication>
#include <QFocusEvent>
#include <QGuiApplication>
#include <QInputMethod>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QtQuick/qsgtexture_platform.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

namespace {
const CafeUiHost *host;
std::mutex active_lock;
std::vector<GuestView *> views;
std::atomic<bool> frame_pending{false};
bool holding = false; // main thread

// A made up event has no scan code.
quint64 heldId(const QKeyEvent *event) {
    return event->nativeScanCode() ? event->nativeScanCode() : quint64(event->key()) << 32;
}
} // namespace

void GuestView::setHost(const CafeUiHost *value) { host = value; }

QVariantMap GuestView::performance(bool show) {
    CafeUiPerformance s;
    if (host && host->performance) host->performance(show, &s);
    if (!show) return {};

    QVariantList history;
    for (uint32_t i = 0; i < s.count; ++i) history.append(s.intervals[i] / 1e6);
    QVariantMap result{{"history", history}, {"capacity", int(s.capacity)},
                       {"width", int(frame.width)}, {"height", int(frame.height)}};
    if (!s.elapsed) return result;
    const double frames = s.frames, ms = frames * 1e6, mib = frames * 1048576;
    result.insert({{"fps", frames * 1e9 / s.elapsed}, {"average", s.elapsed / ms},
                   {"longest", s.longest / 1e6}, {"draws", s.draws / frames},
                   {"cpu", s.draw_cpu / ms}, {"drawTime", s.draw_time / ms},
                   {"wait", s.waits / ms}, {"readback", s.readback / ms},
                   {"submits", s.submits / frames}, {"upload", s.uploaded / mib},
                   {"download", s.downloaded / mib}, {"stages", double(s.stages)},
                   {"pipelines", double(s.pipelines)}, {"cached", double(s.cached)},
                   {"deferred", double(s.deferred)}, {"frames", frames}});
    if (const uint64_t slowest = s.percentile(99)) result.insert({{"p99", slowest / 1e6}, {"low", 1e9 / slowest}});
    if (s.gpu_time) result.insert("gpu", s.gpu_time / ms);
    return result;
}

void GuestView::syncInput() {
    if (auto *link = remote::Link::current(); link && link->connected()) link->input(hasInput());
}

void GuestView::syncMouse() {
    for (GuestView *view : views) view->updateCapture();
}

bool GuestView::hasInput() {
    std::lock_guard guard(active_lock);
    return std::ranges::any_of(views, [](GuestView *view) { return view->focused && view->has_frame; });
}

GuestView::GuestView(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    if (auto *link = remote::Link::current())
        connect(link, &remote::Link::textFormChanged, this, &GuestView::updateTextForm);
    setAcceptedMouseButtons(Qt::AllButtons);
    capture.moved = [this](float dx, float dy) { mouse({.kind = CAFE_UI_MOUSE_MOVE, .x = dx, .y = dy}); };
    capture.changed = [this](bool captured) {
        if (captured) cancelPointer();
        mouse({.kind = CAFE_UI_MOUSE_CAPTURED, .down = captured});
        showPointer();
    };
    setAcceptHoverEvents(true);
    // The pointer hides when the mouse is left alone during play.
    pointer_rest.setSingleShot(true);
    pointer_rest.setInterval(2000);
    connect(&pointer_rest, &QTimer::timeout, this, [this] {
        if (dragging || aim_start) pointer_rest.start();
        else if (hasInput()) setCursor(Qt::BlankCursor);
    });
    std::lock_guard guard(active_lock);
    views.push_back(this);
}

GuestView::~GuestView() {
    releaseInput();
    std::lock_guard guard(active_lock);
    std::erase(views, this);
    frame_pending = false; // a queued update for this view is dropped with it
}

void GuestView::frameReady() {
    if (frame_pending.exchange(true)) return;
    std::lock_guard guard(active_lock);
    if (views.empty()) {
        frame_pending = false;
        return;
    }
    // One queued update per view, the last of which clears the pending flag.
    for (GuestView *view : views)
        QMetaObject::invokeMethod(view, [view, last = view == views.back()] {
            if (last) frame_pending = false;
            view->update();
        }, Qt::QueuedConnection);
}

// The render loop is the basic one, so these run on the thread that owns the host's recorder.
void GuestView::itemChange(ItemChange change, const ItemChangeData &value) {
    if (change == ItemSceneChange && value.window) {
        QQuickWindow *window = value.window;
        connect(window, &QQuickWindow::beforeSynchronizing, this, &GuestView::compose, Qt::DirectConnection);
        // Between these the render loop resizes the swapchain, which waits for the queue to idle, and
        // then submits and presents the frame. Acquiring an image, which can wait on the display, is free.
        connect(window, &QQuickWindow::afterAnimating, this, &GuestView::holdQueue, Qt::DirectConnection);
        connect(window, &QQuickWindow::beforeFrameBegin, this, &GuestView::releaseQueue, Qt::DirectConnection);
        connect(window, &QQuickWindow::beforeRendering, this, &GuestView::holdQueue, Qt::DirectConnection);
        connect(window, &QQuickWindow::afterFrameEnd, this, &GuestView::releaseQueue, Qt::DirectConnection);
    }
    QQuickItem::itemChange(change, value);
}

void GuestView::mouse(CafeUiMouse event) {
    // Without the focus the guest hears only what ends: a button's release and the capture.
    if (!focused && event.kind != CAFE_UI_MOUSE_CAPTURED && (event.kind != CAFE_UI_MOUSE_BUTTON || event.down)) return;
    event.screens = uint32_t(screens_);
    event.width = float(width());
    event.height = float(height());
    if (host->mouse) host->mouse(host->user, &event);
}

void GuestView::updateCapture() {
    const bool wanted = focused && has_frame && (screens_ & Tv) && window() && host->wants_mouse && host->wants_mouse(host->user);
    const QPointF middle = mapRectToScene(boundingRect()).center();
    if (!wanted) capture.stop();
    else if (capture.wanted()) capture.setHome(middle);
    else capture.start(window(), middle);
}

void GuestView::showPointer() {
    if (capture.active()) {
        pointer_rest.stop();
        setCursor(Qt::BlankCursor);
        return;
    }
    unsetCursor();
    pointer_rest.start();
}

// The menu over one view can open while the other has the focus.
void GuestView::showPointers() {
    std::lock_guard guard(active_lock);
    for (GuestView *view : views) view->showPointer();
}

void GuestView::hoverEnterEvent(QHoverEvent *event) {
    hovered = event->scenePosition();
    showPointer();
}

void GuestView::hoverMoveEvent(QHoverEvent *event) {
    // Qt also sends one for a frame under a resting mouse.
    if (event->scenePosition() == std::exchange(hovered, event->scenePosition())) return;
    moved(event->position());
    if (!capture.active()) showPointer();
}

void GuestView::focusInEvent(QFocusEvent *event) {
    focused = true;
    updateTextForm();
    showPointers();
    syncInput();
    updateCapture();
    QQuickItem::focusInEvent(event);
}

void GuestView::focusOutEvent(QFocusEvent *event) {
    focused = false;
    showPointers();
    releaseInput();
    syncInput();
    updateCapture();
    QQuickItem::focusOutEvent(event);
}

void GuestView::releaseKeys() {
    for (const HeldKey &held : std::as_const(held_keys)) host->key(host->user, held.key, held.latin, held.position, false);
    held_keys.clear();
}

void GuestView::releaseInput() {
    releaseKeys();
    cancelPointer();
}

void GuestView::setScreens(int value) {
    if (value == screens_) return;
    screens_ = value;
    updateCapture();
    update();
    emit screensChanged();
}

void GuestView::holdQueue() {
    if (std::exchange(holding, true)) return;
    host->lock_queue(host->user);
    // Some paths out of a frame skip afterFrameEnd.
    QMetaObject::invokeMethod(QCoreApplication::instance(), &GuestView::releaseQueue, Qt::QueuedConnection);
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
    auto *link = remote::Link::current();
    bool shown;
    if (link && link->connected()) {
        // The title runs in another process, which sends its picture as pixels.
        if (width && height) link->want(uint32_t(screens_), width, height);
        picture = link->frame(uint32_t(screens_));
        picture_serial = link->serial(uint32_t(screens_));
        frame.width = uint32_t(picture.width());
        frame.height = uint32_t(picture.height());
        shown = !picture.isNull();
    } else {
        picture = {};
        picture_serial = 0;
        shown = width && height && host->frame(host->user, uint32_t(screens_), width, height, &frame);
    }
    if (shown != has_frame) {
        has_frame = shown;
        syncInput();
        QMetaObject::invokeMethod(this, &GuestView::liveChanged, Qt::QueuedConnection);
    }
    updateCapture();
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
        texture_serial = 0;
    }
    if (picture.isNull()) {
        node->setTexture(QNativeInterface::QSGVulkanTexture::fromNative(
            frame.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, window(), QSize(frame.width, frame.height),
            QQuickWindow::TextureIsOpaque));
        texture_serial = 0;
    } else if (texture_serial != picture_serial) {
        node->setTexture(window()->createTextureFromImage(picture, QQuickWindow::TextureIsOpaque));
        texture_serial = picture_serial;
    }
    node->setRect(boundingRect());
    return node;
}

void GuestView::updateTextForm() {
    const uint64_t form = host->text_form ? host->text_form(host->user) : 0;
    if (form == text_form) return;
    if (text_form && focused) QGuiApplication::inputMethod()->reset();
    text_form = form;
    if (form) releaseKeys();
    setFlag(ItemAcceptsInputMethod, form != 0);
    if (focused) QGuiApplication::inputMethod()->update(Qt::ImEnabled);
}

bool GuestView::event(QEvent *event) {
    // Escape normally opens the menu, even when the GamePad has its own window.
    if (text_form && event->type() == QEvent::ShortcutOverride && static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return QQuickItem::event(event);
}

void GuestView::type(const QString &text) {
    for (char32_t ch : text.toUcs4())
        if (ch >= 0x20) host->character(host->user, text_form, ch);
}

void GuestView::inputMethodEvent(QInputMethodEvent *event) {
    if (!text_form) return QQuickItem::inputMethodEvent(event);
    type(event->commitString());
    event->accept();
}

void GuestView::keyPressEvent(QKeyEvent *event) {
    if (text_form) {
        switch (event->key()) {
        case Qt::Key_Backspace: host->character(host->user, text_form, '\b'); break;
        case Qt::Key_Return:
        case Qt::Key_Enter:
            if (!event->isAutoRepeat()) host->character(host->user, text_form, '\r');
            break;
        case Qt::Key_Escape:
            if (!event->isAutoRepeat()) host->character(host->user, text_form, 0x1b);
            break;
        default: type(event->text()); break;
        }
        return;
    }
    if (event->isAutoRepeat()) return;
    const HeldKey held{event->key(), latinKey(event->key(), event->nativeScanCode()),
                       keyPosition(event->nativeScanCode())};
    held_keys.insert(heldId(event), held);
    host->key(host->user, held.key, held.latin, held.position, true);
}

void GuestView::keyReleaseEvent(QKeyEvent *event) {
    if (event->isAutoRepeat()) return;
    if (const auto held = held_keys.find(heldId(event)); held != held_keys.end()) {
        host->key(host->user, held->key, held->latin, held->position, false);
        held_keys.erase(held);
    }
}

void GuestView::cancelPointer() {
    for (const auto held : {Qt::LeftButton, Qt::RightButton, Qt::MiddleButton, Qt::BackButton, Qt::ForwardButton})
        if (held_buttons & held) button(held, false);
    aim_start.reset();
    if (std::exchange(dragging, false)) host->pointer(host->user, uint32_t(screens_), 0, 0, 0, 0, false);
}

void GuestView::mouseUngrabEvent() {
    cancelPointer();
    QQuickItem::mouseUngrabEvent();
}

void GuestView::button(Qt::MouseButton button, bool down) {
    const uint32_t number = button == Qt::LeftButton      ? 1
                            : button == Qt::RightButton   ? 2
                            : button == Qt::MiddleButton  ? 3
                            : button == Qt::BackButton    ? 4
                            : button == Qt::ForwardButton ? 5
                                                          : 0;
    if (!number || (down && !focused)) return;
    held_buttons.setFlag(button, down);
    mouse({.kind = CAFE_UI_MOUSE_BUTTON, .button = number, .down = down});
}

void GuestView::moved(QPointF position) {
    if (capture.active()) capture.pointerAt(mapToScene(position));
    else mouse({.kind = CAFE_UI_MOUSE_POSITION, .x = float(position.x()), .y = float(position.y())});
}

void GuestView::wheelEvent(QWheelEvent *event) {
    const QPointF notches = QPointF(event->angleDelta()) / QWheelEvent::DefaultDeltasPerStep;
    mouse({.kind = CAFE_UI_MOUSE_WHEEL, .x = float(-notches.x()), .y = float(notches.y())});
}

void GuestView::pointer(QMouseEvent *event, bool pressed) {
    dragging = pressed;
    host->pointer(host->user, uint32_t(screens_), float(event->position().x()), float(event->position().y()), float(width()),
                  float(height()), pressed);
}

void GuestView::mousePressEvent(QMouseEvent *event) {
    showPointer();
    if (!capture.active()) moved(event->position());
    button(event->button(), true);
    if (capture.active()) return;
    if (event->button() == Qt::RightButton) aim_start = event->position();
    else if (event->button() == Qt::LeftButton) pointer(event, true);
}
void GuestView::mouseMoveEvent(QMouseEvent *event) {
    moved(event->position());
    if (aim_start && (event->buttons() & Qt::RightButton)) {
        QPointF delta = event->position() - *aim_start;
        aim_start = event->position();
        host->aim(host->user, float(delta.x()), float(delta.y()));
    }
    if (dragging) pointer(event, event->buttons() & Qt::LeftButton);
}
void GuestView::mouseReleaseEvent(QMouseEvent *event) {
    showPointer();
    if (held_buttons & event->button()) button(event->button(), false);
    if (event->button() == Qt::RightButton) aim_start.reset();
    else if (event->button() == Qt::LeftButton && dragging) pointer(event, false);
}
