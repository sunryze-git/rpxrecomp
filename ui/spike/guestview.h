// Shows the newest image the fake guest renderer produced, as a texture in the scene.
#pragma once
#include <QQuickItem>
#include <QTimer>
#include <atomic>

class GuestView : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(double producerFps READ producerFps NOTIFY statsChanged)
    Q_PROPERTY(double shownFps READ shownFps NOTIFY statsChanged)
    Q_PROPERTY(double windowFps READ windowFps NOTIFY statsChanged)

public:
    explicit GuestView(QQuickItem *parent = nullptr);
    double producerFps() const { return producer_fps; }
    double shownFps() const { return shown_fps; }
    double windowFps() const { return window_fps; }

signals:
    void statsChanged();

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;

private:
    void sample();
    QTimer timer;
    std::atomic<uint64_t> shown{0}, swapped{0};
    uint64_t last_produced = 0, last_shown = 0, last_swapped = 0;
    uint32_t last_image = UINT32_MAX;
    double producer_fps = 0, shown_fps = 0, window_fps = 0;
};
