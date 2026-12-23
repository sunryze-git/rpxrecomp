// Holds the mouse pointer in a window and reports how far the mouse moves.
#pragma once
#include <QPointF>
#include <QPointer>
#include <QQuickWindow>
#include <functional>
#include <memory>

class MouseCapture {
public:
    MouseCapture();
    ~MouseCapture();
    // Main thread, for all of these. The pointer is at home, in the window's coordinates, when it is let go.
    void start(QQuickWindow *window, QPointF home);
    void stop();
    bool wanted() const { return window; }
    // Whether the pointer is held. On Wayland the compositor decides when, and one without the protocols never does.
    bool active() const { return held; }
    void setHome(QPointF position) { home = position; }
    // Where Qt saw the pointer while active.
    void pointerAt(QPointF position);
    std::function<void(float dx, float dy)> moved;
    std::function<void(bool captured)> changed;

private:
    void setHeld(bool value);
    void warp();
    QPointer<QQuickWindow> window;
    QPointF home, last;
    bool held = false, warping = false;
    // The compositor's hold on Wayland, where a program cannot move the pointer.
    struct Wayland;
    std::unique_ptr<Wayland> wayland;
};
