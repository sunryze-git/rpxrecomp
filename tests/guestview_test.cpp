// Drives the view of a title in another process: every picture of a title reaches the screen, also when the
// title before it, or the other view, showed as many. The window, the connection and both its ends are real.
#include "guestview.h"
#include "latinkey.h"
#include "remote.h"
#include <QFile>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QQuickWindow>
#include <QShortcut>
#include <QSGSimpleTextureNode>
#include <QTest>
#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

namespace {
constexpr int kTv = CAFE_UI_SCREEN_TV | CAFE_UI_SCREEN_GAMEPAD, kGamepad = CAFE_UI_SCREEN_GAMEPAD;
constexpr int kWidth = 64, kHeight = 48;
QColor shown[4]; // what the title draws in each view, invalid for nothing
QStringList settings, received; // what the window's host and the title's are set to
QList<uint32_t> positions; // of the keys pressed
std::vector<CafeUiMouse> mice; // what the title's mods hear of the mouse
bool wants_mouse = false;
uint64_t form = 0;
std::u32string typed;
QList<int> keys; // what the guest hears, each key and its Latin meaning, a release as the negative keys
int failures;
std::vector<std::pair<uint64_t, CafeUiCompiled>> answers; // what the title heard about the games it waits for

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

void check(bool condition, const char *what) {
    if (condition) return;
    std::fprintf(stderr, "guestview_test: %s\n", what);
    ++failures;
}

// The most address space the process has had, in KiB.
long address_space_peak() {
    QFile status("/proc/self/status");
    if (!status.open(QIODevice::ReadOnly)) return 0;
    for (const QByteArray &line : status.readAll().split('\n'))
        if (line.startsWith("VmPeak:")) return line.mid(7).trimmed().split(' ').first().toLong();
    return 0;
}

// The title's process runs the guest, so the window trusts nothing it sends.
void hostile_title(remote::Link &link) {
    QLocalSocket title;
    int fences = 0;
    const auto counting = QObject::connect(&link, &remote::Link::titleArrived, [&] { ++fences; });
    const auto connect = [&] {
        title.abort();
        link.close();
        require(QTest::qWaitFor([&] { return !link.connected(); }), "the title stays connected");
        title.connectToServer(link.open());
        require(QTest::qWaitFor([&] { return link.connected(); }), "a hostile title does not connect");
    };
    // A message that claims `length` bytes and brings these.
    const auto send = [&](quint32 length, remote::Message type, const QByteArray &body) {
        QByteArray header;
        QDataStream(&header, QIODevice::WriteOnly) << length << quint8(type);
        title.write(header + body);
        title.flush();
    };
    const auto message = [&](remote::Message type, const QByteArray &body) { send(quint32(body.size() + 1), type, body); };
    // Waits until the window has handled everything sent so far.
    const auto handled = [&] {
        const int before = fences;
        message(remote::Message::Title, QByteArray(8, '\0'));
        require(QTest::qWaitFor([&] { return fences > before; }), "the window stops listening");
    };
    const auto statistics = [](const CafeUiPerformance &stats, qsizetype size = sizeof(CafeUiPerformance)) {
        return QByteArray(reinterpret_cast<const char *>(&stats), size);
    };
    const auto frame = [](quint32 width, quint32 height, const QByteArray &pixels) {
        QByteArray body;
        QDataStream(&body, QIODevice::WriteOnly) << quint32(CAFE_UI_SCREEN_GAMEPAD) << width << height;
        return body + pixels;
    };

    connect();
    CafeUiPerformance stats, shown_stats;
    stats.frames = 7;
    stats.count = 3;
    message(remote::Message::Performance, statistics(stats));
    handled();
    CafeUiPerformance cut;
    cut.frames = 9;
    message(remote::Message::Performance, statistics(cut, 8));
    handled();
    link.performance(true, &shown_stats);
    check(shown_stats.frames == 7 && shown_stats.count == 3, "statistics that were cut short are taken");
    for (const uint32_t count : {CafeUiPerformance::capacity + 80, UINT32_MAX}) {
        stats.count = count;
        message(remote::Message::Performance, statistics(stats));
        handled();
        link.performance(true, &shown_stats);
        check(shown_stats.count == CafeUiPerformance::capacity, "more intervals are counted than there are");
    }

    // A picture that is not there takes no room.
    const long before = address_space_peak();
    message(remote::Message::Frame, frame(16384, 16384, {}));
    handled();
    check(address_space_peak() - before < 512 * 1024, "a picture that did not arrive got memory");
    check(link.frame(CAFE_UI_SCREEN_GAMEPAD).isNull(), "a picture that did not arrive is shown");

    // A picture of a size the window asked for earlier can still be on its way.
    link.want(CAFE_UI_SCREEN_GAMEPAD, kWidth, kHeight);
    link.want(CAFE_UI_SCREEN_GAMEPAD, kWidth / 2, kHeight / 2);
    message(remote::Message::Frame, frame(kWidth, kHeight, QByteArray(kWidth * kHeight * 4, '\x40')));
    handled();
    check(link.frame(CAFE_UI_SCREEN_GAMEPAD).size() == QSize(kWidth, kHeight), "a late picture is lost");

    // Nothing longer than the largest picture asked for is waited for.
    for (const quint32 length : {quint32(14 + kWidth * kHeight * 4), quint32(UINT32_MAX)}) {
        connect();
        link.want(CAFE_UI_SCREEN_GAMEPAD, kWidth, kHeight);
        QProcess process; // the title's, which does not stop by itself
        process.start("sleep", {"30"});
        require(process.waitForStarted(), "no process");
        link.follow(&process);
        send(length, remote::Message::Frame, {});
        check(QTest::qWaitFor([&] { return !link.connected(); }, 1000), "the window waits for a message that is too long");
        check(QTest::qWaitFor([&] { return !link.running(); }, 3000), "the title that sent it goes on");
        link.follow(nullptr);
    }
    QObject::disconnect(counting);
    title.abort();
    link.close();
}
} // namespace

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    CafeUiHost host{};
    host.title_id = [](void *) -> uint64_t { return 0; };
    host.lock_queue = host.unlock_queue = [](void *) {};
    host.frame = [](void *, uint32_t, uint32_t, uint32_t, CafeUiFrame *) { return false; };
    host.capture = capture;
    host.pointer = [](void *, uint32_t, float, float, float, float, bool) {};
    host.key = [](void *, int key, int latin, uint32_t position, bool down) {
        if (down) positions << position;
        for (const int code : {key, latin}) keys << (down ? code : -code);
    };
    host.mouse = [](void *, const CafeUiMouse *mouse) { mice.push_back(*mouse); };
    host.wants_mouse = [](void *) { return wants_mouse; };
    host.text_form = [](void *) { return form; };
    host.character = [](void *, uint64_t id, uint32_t key) {
        require(id && id == form, "text was sent to the wrong form");
        typed.push_back(key);
    };
    host.setting = [](void *, const char *key, double value) { received << QString("%1=%2").arg(key).arg(value); };
    static QStringList texts;
    host.text = [](void *, const char *key, const char *value) { texts << QString("title %1=%2").arg(key, value); };
    host.compiled = [](void *, uint64_t id, CafeUiCompiled outcome) { answers.push_back({id, outcome}); };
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

    // A title that never reaches its window can tell.
    remote::Client lost(&host);
    bool closed = false;
    QObject::connect(&lost, &remote::Channel::closed, [&] { closed = true; });
    lost.connectTo("cafe-no-such-window", 1);
    require(QTest::qWaitFor([&] { return closed; }) && !lost.heard(), "a lost title does not notice");

    start(Qt::red);
    arrived(kTv);
    require(title->heard(), "a title does not know that it has its window");
    expect(Qt::red, "the first title");

    // What the title opened without a compiled program reaches the window.
    std::vector<std::pair<quint64, bool>> missing;
    QObject::connect(&link, &remote::Link::titleMissing, [&](quint64 id, bool home_pressed) { missing.push_back({id, home_pressed}); });
    title->missingTitle(0x000500301001010A, true);
    title->missingTitle(0x000500301001010A, false);
    require(QTest::qWaitFor([&] { return missing.size() == 2; }), "a missing title is not reported");
    require(missing == std::vector<std::pair<quint64, bool>>{{0x000500301001010A, true}, {0x000500301001010A, false}},
            "a missing title loses its ID or who asked for it");

    // So does a game it starts without one, and the answer goes back through the window's host.
    quint64 wanted = 0;
    QObject::connect(&link, &remote::Link::titleWanted, [&](quint64 id) { wanted = id; });
    const CafeUiHost window_host = remote::through(host, link);
    for (const CafeUiCompiled outcome : {CAFE_UI_COMPILED, CAFE_UI_NOT_COMPILED, CAFE_UI_NOT_OFFERED}) {
        wanted = 0;
        title->compileTitle(0x0005000010000007);
        require(QTest::qWaitFor([&] { return wanted == 0x0005000010000007; }), "a wanted title is not reported");
        require(answers.empty(), "an answer nobody gave");
        window_host.compiled(window_host.user, wanted, outcome);
        require(QTest::qWaitFor([&] { return !answers.empty(); }), "the answer does not arrive");
        require(answers.size() == 1 && answers[0] == std::pair(uint64_t(0x0005000010000007), outcome), "another answer arrives");
        answers.clear();
    }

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

    // A letter of another alphabet comes with the Latin one on its key. Its release is the same in another layout.
    const auto key = [&](QEvent::Type type, int code, quint32 scan) {
        QKeyEvent event(type, code, Qt::NoModifier, scan + kScanOffset, 0, 0);
        QCoreApplication::sendEvent(&view, &event);
    };
    key(QEvent::KeyPress, 0x42f, 44); // Russian, on Z
    key(QEvent::KeyPress, Qt::Key_Left, 105);
    key(QEvent::KeyRelease, Qt::Key_Z, 44);
    key(QEvent::KeyRelease, Qt::Key_Left, 105);
    key(QEvent::KeyRelease, Qt::Key_Left, 105);
    key(QEvent::KeyPress, Qt::Key_Z, 21); // German, on Y
    key(QEvent::KeyRelease, Qt::Key_Z, 21);
    require(keys == QList<int>({0x42f, Qt::Key_Z, Qt::Key_Left, Qt::Key_Left, -0x42f, -Qt::Key_Z, -Qt::Key_Left, -Qt::Key_Left,
                                Qt::Key_Z, Qt::Key_Z, -Qt::Key_Z, -Qt::Key_Z}), "the wrong keys reach the guest");
    require(positions == QList<uint32_t>({44, 105, 21}), "a key has the wrong place");

    // How the controller is read changes for the title and for the menu, the rest for the title alone.
    CafeUiHost here = host;
    here.setting = [](void *, const char *key, double value) { settings << QString("%1=%2").arg(key).arg(value); };
    const CafeUiHost both = remote::through(here, link);
    both.setting(nullptr, "pad.faces", 1);
    both.setting(nullptr, "volume", 0.5);
    require(settings == QStringList{"pad.faces=1"}, "the menu misses a controller setting");
    require(QTest::qWaitFor([] { return received.size() == 2; }), "the title misses a setting");
    require(received == QStringList({"pad.faces=1", "volume=0.5"}), "the title gets the wrong settings");

    here.text = [](void *, const char *key, const char *value) { texts << QString("menu %1=%2").arg(key, value); };
    remote::through(here, link).text(nullptr, "pad.profile.1-2", "a=1;b=0");
    require(QTest::qWaitFor([] { return texts.size() == 2; }), "a text setting misses the title or the menu");
    require(texts.contains("menu pad.profile.1-2=a=1;b=0") && texts.contains("title pad.profile.1-2=a=1;b=0"),
            "a text setting changes on its way");

    // Where this process reads the title's controllers, only it hears how.
    link.ownControllers(true);
    settings.clear();
    received.clear();
    texts.clear();
    static int dragged = 0;
    here.aim = [](void *, float dx, float) { dragged += int(dx); };
    const CafeUiHost owner = remote::through(here, link);
    owner.setting(nullptr, "pad.faces", 0);
    owner.text(nullptr, "pad.profile.1-2", "a=2");
    owner.aim(nullptr, 3, 0);
    owner.setting(nullptr, "volume", 1);
    require(QTest::qWaitFor([] { return !received.empty(); }), "the title misses its own setting");
    require(received == QStringList{"volume=1"} && settings == QStringList{"pad.faces=0"} &&
            texts == QStringList{"menu pad.profile.1-2=a=2"} && dragged == 3, "a controller setting goes to the wrong process");
    link.ownControllers(false);

    // The pointer hides while it rests over a game that has the focus, and is there again when it is of use.
    const auto hidden = [&] { return window.cursor().shape() == Qt::BlankCursor; };
    window.requestActivate();
    view.forceActiveFocus();
    require(QTest::qWaitFor([&] { return GuestView::hasInput(); }), "the view has no focus");
    QTest::mouseMove(&window, {10, 10});
    QTest::qWait(1000);
    require(!hidden(), "the pointer hides at once");
    require(QTest::qWaitFor(hidden, 3000), "the pointer stays over the game");
    GuestView::frameReady();
    QTest::qWait(100);
    require(hidden(), "a frame brings the pointer back");
    QTest::mouseMove(&window, {12, 10});
    require(QTest::qWaitFor([&] { return !hidden(); }), "a move does not bring the pointer back");
    require(QTest::qWaitFor(hidden, 3000), "the pointer stays after a move");
    QTest::mousePress(&window, Qt::LeftButton, {}, {12, 10});
    require(!hidden(), "a touch does not bring the pointer back");
    QTest::qWait(2500);
    require(!hidden(), "the pointer hides during a touch");
    QTest::mouseRelease(&window, Qt::LeftButton, {}, {12, 10});
    require(QTest::qWaitFor(hidden, 3000), "the pointer stays after a touch");
    view.setFocus(false);
    require(!hidden(), "the menu has no pointer");
    QTest::qWait(2500);
    require(!hidden(), "the pointer hides over the menu");

    // The title takes the mouse while it has the keyboard, and hears its moves instead of its place.
    title.reset();
    link.close();
    const auto heard = [&](CafeUiMouseKind kind, auto matches) {
        return std::ranges::any_of(mice, [&](const CafeUiMouse &m) { return m.kind == uint32_t(kind) && matches(m); });
    };
    const auto any = [](const CafeUiMouse &) { return true; };
    const CafeUiHost linked = remote::through(host, link);
    GuestView::setHost(&linked);
    window.resize(400, 400);
    view.setSize(QSizeF(400, 400));
    start(Qt::red);
    arrived(kTv);
    view.forceActiveFocus();
    require(QTest::qWaitFor([&] { return GuestView::hasInput(); }), "the view has no focus again");
    // The input form takes keys from the GamePad and the menu, even across the title connection.
    keys.clear();
    key(QEvent::KeyPress, Qt::Key_Z, 44);
    require(QTest::qWaitFor([] { return keys.size() == 2; }), "gameplay key is lost");
    form = 17;
    title->frameReady();
    require(QTest::qWaitFor([&] { return keys.size() == 4 && view.flags().testFlag(QQuickItem::ItemAcceptsInputMethod); }),
            "opening a form leaves a button held");
    require(keys == QList<int>({Qt::Key_Z, Qt::Key_Z, -Qt::Key_Z, -Qt::Key_Z}), "a different key was released");
    keys.clear();
    key(QEvent::KeyRelease, Qt::Key_Z, 44);
    QKeyEvent letter(QEvent::KeyPress, Qt::Key_Z, Qt::NoModifier, QStringLiteral("я"));
    QCoreApplication::sendEvent(&view, &letter);
    QInputMethodEvent composing(QStringLiteral("ka"), {});
    QCoreApplication::sendEvent(&view, &composing);
    QInputMethodEvent commit;
    commit.setCommitString(QStringLiteral("か😀"));
    QCoreApplication::sendEvent(&view, &commit);
    QTest::keyClick(&window, Qt::Key_Backspace);
    QTest::keyClick(&window, Qt::Key_Enter);
    QShortcut escape(QKeySequence(Qt::Key_Escape), &window);
    bool menu = false;
    QObject::connect(&escape, &QShortcut::activated, [&] { menu = true; });
    QTest::keyClick(&window, Qt::Key_Escape);
    require(QTest::qWaitFor([] { return typed.size() >= 6; }), "the form missed a character");
    require(!menu && keys.empty() && typed == U"яか😀\b\r\x1b", "form input reached a shortcut or GamePad binding");
    form = 0;
    title->frameReady();
    require(QTest::qWaitFor([&] { return !view.flags().testFlag(QQuickItem::ItemAcceptsInputMethod); }),
            "the closed form still takes text");
    QTest::keyClick(&window, Qt::Key_Escape);
    QTest::keyClick(&window, Qt::Key_Z);
    require(QTest::qWaitFor([&] { return menu && keys.size() == 4; }), "closing the form lost the menu or game controls");
    require(keys == QList<int>({Qt::Key_Z, Qt::Key_Z, -Qt::Key_Z, -Qt::Key_Z}), "a binding changed after typing");

    mice.clear();
    QTest::mouseMove(&window, {100, 300});
    require(QTest::qWaitFor([&] { return heard(CAFE_UI_MOUSE_POSITION, [](auto &m) { return m.x == 100 && m.y == 300 && m.width == 400; }); }),
            "the title does not hear where the pointer is");
    wants_mouse = true;
    title->frameReady();
    require(QTest::qWaitFor([&] { return heard(CAFE_UI_MOUSE_CAPTURED, [](auto &m) { return m.down; }); }), "the mouse is not captured");
    require(hidden(), "a captured mouse has a pointer");
    QTest::mouseMove(&window, {200, 200});
    mice.clear();
    QTest::mouseMove(&window, {207, 195});
    require(QTest::qWaitFor([&] { return heard(CAFE_UI_MOUSE_MOVE, [](auto &m) { return m.x == 7 && m.y == -5; }); }), "a move is wrong");
    require(!heard(CAFE_UI_MOUSE_POSITION, any), "a captured mouse has a place");
    QTest::mousePress(&window, Qt::RightButton, {}, {207, 195});
    require(QTest::qWaitFor([&] { return heard(CAFE_UI_MOUSE_BUTTON, [](auto &m) { return m.button == 2 && m.down; }); }), "a click is lost");
    // The menu takes the focus: the button goes up and the pointer is back.
    view.setFocus(false);
    require(!hidden(), "the menu has no pointer after a capture");
    require(QTest::qWaitFor([&] { return heard(CAFE_UI_MOUSE_CAPTURED, [](auto &m) { return !m.down; }); }), "the mouse stays captured");
    require(heard(CAFE_UI_MOUSE_BUTTON, [](auto &m) { return m.button == 2 && !m.down; }), "a button stays held");
    // Without the focus, the mouse is the menu's.
    mice.clear();
    QTest::mouseMove(&window, {120, 280});
    QTest::mousePress(&window, Qt::MiddleButton, {}, {120, 280});
    QTest::mouseRelease(&window, Qt::MiddleButton, {}, {120, 280});
    QTest::wheelEvent(&window, {120, 280}, {0, 120});
    QTest::qWait(100);
    require(mice.empty(), "the title hears the mouse without the focus");
    view.forceActiveFocus();
    require(QTest::qWaitFor([&] { return heard(CAFE_UI_MOUSE_CAPTURED, [](auto &m) { return m.down; }); }), "the capture does not come back");
    // A title that ends has nobody to let the mouse go.
    end();
    require(QTest::qWaitFor([&] { return !hidden(); }), "the pointer stays hidden without a title");

    hostile_title(link);
    remote::Link::setCurrent(nullptr);
    if (failures) return 1;
    std::printf("guestview: ok\n");
    return 0;
}
