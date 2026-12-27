// Shows the guest's composed frame as a texture in the scene and forwards input to the host. The main
// window and the GamePad's window each have one.
#pragma once
#include "cafe_ui.h"
#include "mousecapture.h"
#include <QHash>
#include <QImage>
#include <QQuickItem>
#include <QTimer>
#include <atomic>
#include <optional>

class GuestView : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool live READ live NOTIFY liveChanged)
    // What the view shows: CAFE_UI_SCREEN_TV | CAFE_UI_SCREEN_GAMEPAD, or the GamePad alone.
    Q_PROPERTY(int screens READ screens WRITE setScreens NOTIFY screensChanged)

public:
    // What a view shows, as CafeUiScreens: both together, or the GamePad alone.
    enum Screens { Tv = CAFE_UI_SCREEN_TV, Gamepad = CAFE_UI_SCREEN_GAMEPAD };
    Q_ENUM(Screens)
    explicit GuestView(QQuickItem *parent = nullptr);
    ~GuestView() override;
    // Qt waits on and submits to the host's graphics queue, which the host's threads share: around
    // swapchain changes, frames and teardown it holds the queue, until releaseQueue or the event loop's
    // next turn. Main thread.
    static void holdQueue();
    static void releaseQueue();
    bool live() const { return has_frame; }
    int screens() const { return screens_; }
    void setScreens(int value);
    Q_INVOKABLE QVariantMap performance(bool show);
    // The host has a new frame. Any thread.
    static void frameReady();
    static void setHost(const CafeUiHost *host);
    // Whether a view of the guest has the keyboard focus, so keys reach the guest.
    static bool hasInput();
    // Tells a title in another process whether the guest has the keyboard. Main thread.
    static void syncInput();
    // Captures the mouse or lets it go, as the title now wants. Main thread.
    static void syncMouse();

signals:
    void liveChanged();
    void screensChanged();

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void hoverEnterEvent(QHoverEvent *event) override;
    void hoverMoveEvent(QHoverEvent *event) override;
    bool event(QEvent *event) override;
    void inputMethodEvent(QInputMethodEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseUngrabEvent() override;
    void wheelEvent(QWheelEvent *event) override;

private:
    void compose();
    void releaseInput();
    void releaseKeys();
    void updateTextForm();
    void type(const QString &text);
    void cancelPointer();
    void updateCapture();
    void mouse(CafeUiMouse event);
    void button(Qt::MouseButton button, bool down);
    void moved(QPointF position);
    void showPointer();
    static void showPointers();
    void pointer(QMouseEvent *event, bool pressed);
    struct HeldKey {
        int key, latin;
        quint32 position;
    };
    // By scan code, as the layout can change before the release: what the press sent.
    QHash<quint64, HeldKey> held_keys;
    uint64_t text_form = 0;
    Qt::MouseButtons held_buttons;
    MouseCapture capture;
    bool dragging = false;
    std::optional<QPointF> aim_start;
    QTimer pointer_rest;
    QPointF hovered;
    CafeUiFrame frame{};
    QImage picture; // the title's picture when it runs in another process
    quint64 picture_serial = 0, texture_serial = 0;
    int screens_ = CAFE_UI_SCREEN_TV | CAFE_UI_SCREEN_GAMEPAD;
    std::atomic<bool> has_frame{false}, focused{false};
};
