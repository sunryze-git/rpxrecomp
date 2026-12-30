#include "mousecapture.h"
#include <QCursor>
#include <QGuiApplication>
#include <cmath>
#include <utility>

#ifdef CAFE_WAYLAND
#include "pointer-constraints.h"
#include "relative-pointer.h"
#include <cstring>

namespace {
struct Globals {
    zwp_pointer_constraints_v1 *constraints = nullptr;
    zwp_relative_pointer_manager_v1 *relative = nullptr;
};

// Bound once per connection to the compositor, which Qt can replace.
const Globals &globals(wl_display *display) {
    static wl_display *bound = nullptr;
    static Globals found;
    if (display == bound) return found;
    bound = display;
    found = {};
    // A queue of its own, so that waiting for the list runs none of Qt's handlers.
    wl_event_queue *queue = wl_display_create_queue(display);
    auto *wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue);
    wl_registry *registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    static const wl_registry_listener listener{
        [](void *, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
            if (!std::strcmp(interface, zwp_pointer_constraints_v1_interface.name))
                found.constraints = static_cast<zwp_pointer_constraints_v1 *>(
                    wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, 1));
            else if (!std::strcmp(interface, zwp_relative_pointer_manager_v1_interface.name))
                found.relative = static_cast<zwp_relative_pointer_manager_v1 *>(
                    wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, 1));
        },
        [](void *, wl_registry *, uint32_t) {}};
    wl_registry_add_listener(registry, &listener, nullptr);
    wl_display_roundtrip_queue(display, queue);
    wl_registry_destroy(registry);
    // What they create reports on Qt's queue, which runs on the main thread.
    for (void *proxy : {static_cast<void *>(found.constraints), static_cast<void *>(found.relative)})
        if (proxy) wl_proxy_set_queue(static_cast<wl_proxy *>(proxy), nullptr);
    wl_event_queue_destroy(queue);
    return found;
}
} // namespace

struct MouseCapture::Wayland {
    zwp_locked_pointer_v1 *lock = nullptr;
    zwp_relative_pointer_v1 *relative = nullptr;
    ~Wayland() {
        if (relative) zwp_relative_pointer_v1_destroy(relative);
        if (lock) zwp_locked_pointer_v1_destroy(lock);
    }
    bool start(MouseCapture *owner, QWindow *window, QPointF home) {
        auto *app = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        if (!app || !app->pointer()) return false;
        const Globals &found = globals(app->display());
        auto *surface = reinterpret_cast<wl_surface *>(window->winId());
        if (!found.constraints || !found.relative || !surface) return false;
        // Persistent: the compositor takes hold again by itself whenever the window is active.
        lock = zwp_pointer_constraints_v1_lock_pointer(found.constraints, surface, app->pointer(), nullptr,
                                                       ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        static const zwp_locked_pointer_v1_listener lock_listener{
            [](void *data, zwp_locked_pointer_v1 *) { static_cast<MouseCapture *>(data)->setHeld(true); },
            [](void *data, zwp_locked_pointer_v1 *) { static_cast<MouseCapture *>(data)->setHeld(false); }};
        zwp_locked_pointer_v1_add_listener(lock, &lock_listener, owner);
        zwp_locked_pointer_v1_set_cursor_position_hint(lock, wl_fixed_from_double(home.x()),
                                                       wl_fixed_from_double(home.y()));
        relative = zwp_relative_pointer_manager_v1_get_relative_pointer(found.relative, app->pointer());
        static const zwp_relative_pointer_v1_listener relative_listener{[](void *data, zwp_relative_pointer_v1 *,
                                                                           uint32_t, uint32_t, wl_fixed_t, wl_fixed_t,
                                                                           wl_fixed_t dx, wl_fixed_t dy) {
            auto *owner = static_cast<MouseCapture *>(data);
            if (owner->held) owner->moved(float(wl_fixed_to_double(dx)), float(wl_fixed_to_double(dy)));
        }};
        zwp_relative_pointer_v1_add_listener(relative, &relative_listener, owner);
        return true;
    }
};
#else
struct MouseCapture::Wayland {
    bool start(MouseCapture *, QWindow *, QPointF) { return false; }
};
#endif

MouseCapture::MouseCapture() = default;
MouseCapture::~MouseCapture() = default;

void MouseCapture::setHeld(bool value) {
    if (std::exchange(held, value) != value) changed(value);
}

void MouseCapture::start(QQuickWindow *target, QPointF center) {
    window = target;
    home = center;
    if (QGuiApplication::platformName().startsWith("wayland")) {
        wayland = std::make_unique<Wayland>();
        if (!wayland->start(this, target, center)) wayland.reset();
        return;
    }
    // Elsewhere, moving the pointer back to the middle keeps it in the window.
    last = target->mapFromGlobal(QCursor::pos());
    warp();
    setHeld(true);
}

void MouseCapture::stop() {
    if (!window) return;
    wayland.reset();
    window = nullptr;
    warping = false;
    setHeld(false);
}

void MouseCapture::warp() {
    warping = true;
    QCursor::setPos(window->mapToGlobal(home).toPoint());
}

void MouseCapture::pointerAt(QPointF position) {
    if (wayland || !held || !window) return;
    const QPointF middle = window->mapFromGlobal(window->mapToGlobal(home).toPoint());
    const auto near = [&](QPointF point) {
        const QPointF distance = point - middle;
        return std::abs(distance.x()) < window->width() / 8.0 && std::abs(distance.y()) < window->height() / 8.0;
    };
    // Moves from before the pointer went back can still arrive after it was sent there.
    if (warping && near(position)) {
        warping = false;
        last = middle;
    }
    const QPointF delta = position - std::exchange(last, position);
    if (!delta.isNull()) moved(float(delta.x()), float(delta.y()));
    if (!warping && !near(position)) warp();
}
