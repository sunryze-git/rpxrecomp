// Exercises the in-process GuestView lifecycle and input with synthetic host frames.
#include "guestview.h"
#include "latinkey.h"
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QQuickWindow>
#include <QShortcut>
#include <QTest>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
constexpr int kTv = CAFE_UI_SCREEN_TV | CAFE_UI_SCREEN_GAMEPAD;
constexpr uint32_t kWidth = 160, kHeight = 120;
bool guest_visible;
bool wants_mouse;
uint64_t form;
unsigned frames;
uint32_t last_screens;
QList<uint32_t> positions;
QList<int> keys;
QList<QString> settings;
std::vector<CafeUiMouse> mice;
std::u32string typed;

bool frame(void *, uint32_t screens, uint32_t width, uint32_t height, CafeUiFrame *out) {
    ++frames;
    last_screens = screens;
    if (!guest_visible || !width || !height) return false;
    // The test view intentionally does not import/render this synthetic Vulkan handle.
    *out = {VkImage(1), width, height};
    return true;
}
void lock_queue(void *) {}
void unlock_queue(void *) {}
void setting(void *, const char *name, double value) { settings << QString("%1=%2").arg(name).arg(value); }
void pointer(void *, uint32_t, float, float, float, float, bool) {}
void key(void *, int key, int latin, uint32_t position, bool down) {
    if (down) positions << position;
    for (const int code : {key, latin}) keys << (down ? code : -code);
}
void mouse(void *, const CafeUiMouse *event) { mice.push_back(*event); }
bool wantsMouse(void *) { return wants_mouse; }
uint64_t textForm(void *) { return form; }
void character(void *, uint64_t id, uint32_t key) {
    if (id == form) typed.push_back(key);
}

// Avoid native Vulkan texture import in software Qt while retaining GuestView's live lifecycle.
class View : public GuestView {
public:
    using GuestView::GuestView;

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override {
        delete old;
        return live() ? new QSGNode : nullptr;
    }
};

void require(bool condition, const char *message) {
    if (condition) return;
    std::fprintf(stderr, "guestview_test: %s\n", message);
    std::exit(1);
}
}

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    CafeUiHost host{};
    host.frame = frame;
    host.lock_queue = lock_queue;
    host.unlock_queue = unlock_queue;
    host.setting = setting;
    host.pointer = pointer;
    host.key = key;
    host.mouse = mouse;
    host.wants_mouse = wantsMouse;
    host.text_form = textForm;
    host.character = character;
    GuestView::setHost(&host);

    QQuickWindow window;
    window.resize(kWidth, kHeight);
    View view;
    view.setParentItem(window.contentItem());
    view.setSize(QSizeF(kWidth, kHeight));
    window.show();
    require(QTest::qWaitForWindowExposed(&window), "no window");
    const auto original = window.winId();
    require(QTest::qWaitFor([&] { return frames > 0; }, 3000), "no direct host frame request");
    require(!view.live() && last_screens == kTv, "empty frame became live or used wrong screen mask");

    guest_visible = true;
    GuestView::frameReady();
    require(QTest::qWaitFor([&] { return view.live(); }, 3000), "a live guest frame does not reach the view");
    view.forceActiveFocus();
    require(QTest::qWaitFor([] { return GuestView::hasInput(); }), "the view has no focus");

    // Keys retain the original press values for release and include the Latin key on other layouts.
    auto sendKey = [&](QEvent::Type type, int code, quint32 scan) {
        QKeyEvent event(type, code, Qt::NoModifier, scan + kScanOffset, 0, 0);
        QCoreApplication::sendEvent(&view, &event);
    };
    sendKey(QEvent::KeyPress, 0x42f, 44);
    sendKey(QEvent::KeyPress, Qt::Key_Left, 105);
    sendKey(QEvent::KeyRelease, Qt::Key_Z, 44);
    sendKey(QEvent::KeyRelease, Qt::Key_Left, 105);
    sendKey(QEvent::KeyRelease, Qt::Key_Left, 105);
    sendKey(QEvent::KeyPress, Qt::Key_Z, 21);
    sendKey(QEvent::KeyRelease, Qt::Key_Z, 21);
    require(keys == QList<int>({0x42f, Qt::Key_Z, Qt::Key_Left, Qt::Key_Left, -0x42f, -Qt::Key_Z, -Qt::Key_Left,
                                -Qt::Key_Left, Qt::Key_Z, Qt::Key_Z, -Qt::Key_Z, -Qt::Key_Z}),
            "wrong keys reached guest");
    require(positions == QList<uint32_t>({44, 105, 21}), "key positions were wrong");

    // Software keyboard text consumes key shortcuts and releases buttons held when the form opens.
    keys.clear();
    sendKey(QEvent::KeyPress, Qt::Key_Z, 44);
    require(keys.size() == 2, "gameplay key was lost");
    form = 17;
    GuestView::frameReady();
    require(
        QTest::qWaitFor([&] { return keys.size() == 4 && view.flags().testFlag(QQuickItem::ItemAcceptsInputMethod); }),
        "opening a form left a button held");
    require(keys == QList<int>({Qt::Key_Z, Qt::Key_Z, -Qt::Key_Z, -Qt::Key_Z}), "wrong key released for form");
    keys.clear();
    sendKey(QEvent::KeyRelease, Qt::Key_Z, 44);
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
    require(QTest::qWaitFor([] { return typed.size() >= 6; }), "form missed a character");
    require(!menu && keys.empty() && typed == U"яか😀\b\r\x1b", "form input reached a shortcut or game binding");
    form = 0;
    GuestView::frameReady();
    require(QTest::qWaitFor([&] { return !view.flags().testFlag(QQuickItem::ItemAcceptsInputMethod); }),
            "closed form still takes text");
    QTest::keyClick(&window, Qt::Key_Escape);
    QTest::keyClick(&window, Qt::Key_Z);
    require(QTest::qWaitFor([&] { return menu && keys.size() == 4; }), "closing form lost menu or game controls");

    // Mouse location, capture, movement and buttons are delivered directly to the host.
    QTest::mouseMove(&window, {100, 80});
    require(QTest::qWaitFor([&] {
                return std::ranges::any_of(
                    mice, [](auto &m) { return m.kind == CAFE_UI_MOUSE_POSITION && m.x == 100 && m.y == 80; });
            }),
            "guest did not hear pointer position");
    wants_mouse = true;
    GuestView::frameReady();
    require(QTest::qWaitFor([&] {
                return std::ranges::any_of(mice, [](auto &m) { return m.kind == CAFE_UI_MOUSE_CAPTURED && m.down; });
            }),
            "mouse was not captured");
    const QPoint center(window.width() / 2, window.height() / 2);
    QTest::mouseMove(&window, center);
    mice.clear();
    QTest::mouseMove(&window, center + QPoint(7, -5));
    require(QTest::qWaitFor([&] {
                return std::ranges::any_of(
                    mice, [](auto &m) { return m.kind == CAFE_UI_MOUSE_MOVE && m.x == 7 && m.y == -5; });
            }),
            "captured mouse movement was wrong");
    QTest::mousePress(&window, Qt::RightButton, {}, center + QPoint(7, -5));
    require(QTest::qWaitFor([&] {
                return std::ranges::any_of(
                    mice, [](auto &m) { return m.kind == CAFE_UI_MOUSE_BUTTON && m.button == 2 && m.down; });
            }),
            "mouse button press was lost");
    view.setFocus(false);
    require(QTest::qWaitFor([&] {
                return std::ranges::any_of(mice, [](auto &m) { return m.kind == CAFE_UI_MOUSE_CAPTURED && !m.down; });
            }),
            "mouse remained captured after focus left");

    require(
        std::ranges::any_of(mice, [](auto &m) { return m.kind == CAFE_UI_MOUSE_BUTTON && m.button == 2 && !m.down; }),
        "focus loss left a button held");
    QTest::mouseRelease(&window, Qt::RightButton, {}, center);
    mice.clear();
    QTest::mouseMove(&window, {120, 90});
    QTest::wheelEvent(&window, {120, 90}, {0, 120});
    QCoreApplication::processEvents();
    require(mice.empty(), "the menu sent mouse input to the guest");
    view.forceActiveFocus();
    require(QTest::qWaitFor([&] {
                return std::ranges::any_of(mice, [](auto &m) { return m.kind == CAFE_UI_MOUSE_CAPTURED && m.down; });
            }),
            "the guest did not regain mouse capture");

    // Stop and a different game transition through the same window and view.
    guest_visible = false;
    GuestView::endSession();
    require(!view.live(), "return to library did not clear the old frame synchronously");
    require(window.isVisible() && window.winId() == original, "Stop closed the window");
    require(view.cursor().shape() != Qt::BlankCursor, "Stop left the pointer hidden");
    wants_mouse = false;
    guest_visible = true;
    GuestView::frameReady();
    require(QTest::qWaitFor([&] { return view.live(); }), "new guest did not reuse the window");

    require(window.isVisible() && window.winId() == original, "launch replaced the window");
    window.close();
    GuestView::setHost(nullptr);
    std::puts("guestview_test: ok");
    return 0;
}
