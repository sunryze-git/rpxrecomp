// Drives the view of a title in another process: every picture of a title reaches the screen, also when the
// title before it, or the other view, showed as many. The window, the connection and both its ends are real.
#include "guestview.h"
#include "remote.h"
#include <QGuiApplication>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QTest>
#include <cstdio>
#include <memory>

namespace {
constexpr int kTv = CAFE_UI_SCREEN_TV | CAFE_UI_SCREEN_GAMEPAD, kGamepad = CAFE_UI_SCREEN_GAMEPAD;
constexpr int kWidth = 64, kHeight = 48;
QColor shown[4]; // what the title draws in each view, invalid for nothing
int failures;

// Drops a node without a texture, which the scene graph must never get.
class View : public GuestView {
public:
    int created = 0;
    bool missing = false;

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *data) override {
        QSGNode *node = GuestView::updatePaintNode(old, data);
        created += node && !old;
        missing = node && !static_cast<QSGSimpleTextureNode *>(node)->texture();
        if (!missing) return node;
        delete node;
        return nullptr;
    }
};

bool capture(void *, uint32_t screens, uint32_t width, uint32_t height, const uint8_t **pixels) {
    static QImage image;
    if (!shown[screens].isValid()) return false;
    image = QImage(int(width), int(height), QImage::Format_RGBX8888);
    image.fill(shown[screens]);
    *pixels = image.constBits();
    return true;
}

void require(bool condition, const char *what) {
    if (condition) return;
    std::fprintf(stderr, "guestview_test: %s\n", what);
    std::exit(1);
}
} // namespace

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    CafeUiHost host{};
    host.title_id = [](void *) -> uint64_t { return 0; };
    host.lock_queue = host.unlock_queue = [](void *) {};
    host.frame = [](void *, uint32_t, uint32_t, uint32_t, CafeUiFrame *) { return false; };
    host.capture = capture;
    GuestView::setHost(&host);

    remote::Link link;
    remote::Link::setCurrent(&link);
    bool updates = true; // whether what the title sends redraws the window
    const auto redraw = [&] { if (updates) GuestView::frameReady(); };
    QObject::connect(&link, &remote::Link::ready, redraw);
    QObject::connect(&link, &remote::Link::pictureArrived, redraw);

    QQuickWindow window;
    window.resize(kWidth, kHeight);
    View view;
    view.setSize(QSizeF(kWidth, kHeight));
    view.setParentItem(window.contentItem());
    window.show();
    require(QTest::qWaitForWindowExposed(&window), "no window");

    std::unique_ptr<remote::Client> title;
    const auto start = [&](QColor tv, QColor gamepad = {}) {
        shown[kTv] = tv;
        shown[kGamepad] = gamepad;
        const QString name = link.open();
        title = std::make_unique<remote::Client>(&host);
        title->connectTo(name, 1);
        require(QTest::qWaitFor([&] { return link.connected(); }), "the title does not connect");
    };
    const auto end = [&] {
        link.close();
        require(QTest::qWaitFor([&] { return !link.connected() && !(updates && view.live()); }), "the title does not end");
        title.reset();
    };
    // The one picture a title sends for that view has arrived.
    const auto arrived = [&](int screens) {
        require(QTest::qWaitFor([&] { return !link.frame(uint32_t(screens)).isNull(); }), "no picture arrives");
    };
    const auto expect = [&](QColor color, const char *what) {
        QColor pixel;
        const auto drawn = [&] {
            pixel = window.grabWindow().pixelColor(kWidth / 2, kHeight / 2);
            return !view.missing && pixel == color;
        };
        if (QTest::qWaitFor(drawn, 1000)) return;
        std::fprintf(stderr, "guestview_test: %s: %s, not %s\n", what,
                     view.missing ? "a node without a texture" : qPrintable(pixel.name()), qPrintable(color.name()));
        ++failures;
    };

    start(Qt::red);
    arrived(kTv);
    expect(Qt::red, "the first title");

    // The window draws nothing between two titles, so the node still holds the first one's picture.
    updates = false;
    end();
    int created = view.created;
    start(Qt::blue);
    link.want(kTv, kWidth, kHeight);
    arrived(kTv);
    updates = true;
    GuestView::frameReady();
    expect(Qt::blue, "a title in the last one's node");
    require(view.created == created, "the node is new");

    // The window draws the library between them, so the next one gets a new node.
    end();
    require(!view.live(), "the view outlives its title");
    created = view.created;
    start(Qt::green);
    arrived(kTv);
    expect(Qt::green, "a title after another");
    require(view.created > created, "the node outlives its title");

    // Each view has a picture of its own. Going back finds the first one still there.
    end();
    start(Qt::red, Qt::green);
    arrived(kTv);
    view.setScreens(kGamepad);
    arrived(kGamepad);
    expect(Qt::green, "the GamePad's view");
    view.setScreens(kTv);
    expect(Qt::red, "back in the TV's view");

    // The scene drops the node while the picture stays the same.
    created = view.created;
    view.setParentItem(nullptr);
    view.setParentItem(window.contentItem());
    view.update();
    expect(Qt::red, "a new node for the same picture");
    require(view.created > created, "the node outlives its place in the scene");

    end();
    remote::Link::setCurrent(nullptr);
    if (failures) return 1;
    std::printf("guestview: ok\n");
    return 0;
}
