// Shows the guest's composed frame as a texture in the scene and forwards input to the host.
#pragma once
#include "cafe_ui.h"
#include <QQuickItem>

class GuestView : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool live READ live NOTIFY liveChanged)

public:
    explicit GuestView(QQuickItem *parent = nullptr);
    ~GuestView() override;
    // Ends the hold on the host's queue. A grabbed frame never reaches afterFrameEnd.
    void releaseQueue();
    bool live() const { return has_frame; }
    // The host has a new frame. Any thread.
    static void frameReady();
    static void setHost(const CafeUiHost *host);
    // Whether a view of the guest has the keyboard focus, so keys reach the guest.
    static bool hasInput();

signals:
    void liveChanged();

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private:
    void compose();
    void pointer(QMouseEvent *event, bool pressed);
    CafeUiFrame frame{};
    bool has_frame = false, holding = false, focused = false;
};
