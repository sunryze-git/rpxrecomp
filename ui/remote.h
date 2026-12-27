// The window stays open while titles come and go, so it lives in the library's process and each title
// runs in a process of its own. The title's process composes the picture the window asks for, sends it
// as pixels, and takes the window's input and settings over a local socket.
#pragma once
#include "cafe_ui.h"
#include <QImage>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QProcess>
#include <QTimer>
#include <array>
#include <atomic>
#include <functional>
#include <limits>

namespace remote {

enum class Message : quint8 {
    // Window to title.
    Setting, Key, Aim, Pointer, Stop, Input, Want, Statistics, Start, Compiled, Mouse, Text, Character,
    // Title to window.
    Frame, Title, Performance, Missing, Compile, WantsMouse, TextForm,
};

// What cafe_ui_input_target reports in a title's process, where the window says who has the keyboard.
// Negative in any other process.
extern std::atomic<int> input_target;

// Length-prefixed messages over one connection.
class Channel : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    bool connected() const { return socket && socket->state() == QLocalSocket::ConnectedState; }

signals:
    void closed();

protected:
    void adopt(QLocalSocket *connection);
    void send(Message type, const std::function<void(QDataStream &)> &fill = {});
    // The longest message the other side has a reason to send. A longer one ends the connection.
    virtual qsizetype longest() const { return std::numeric_limits<quint32>::max(); }
    virtual void refused() {}
    virtual void handle(Message type, QDataStream &in) = 0;
    QPointer<QLocalSocket> socket;

private:
    void read();
    QByteArray buffer;
};

// The window's side. Stands in for the host's callbacks while a title runs in another process.
class Link : public Channel {
    Q_OBJECT
public:
    explicit Link(QObject *parent = nullptr);
    // Starts listening and returns the name for the title's process to connect to.
    QString open();
    void close();
    void follow(QProcess *started) { process = started; }
    bool running() const { return process && process->state() != QProcess::NotRunning; }
    // Asks the title to stop, and ends it if it does not.
    void stop();
    void terminate();
    // Whether the user asked the title to stop since it started, so that ending it is no failure.
    bool stopped() const { return stop_requested; }
    // Whether this process reads the title's controllers for it, while a title runs.
    void ownControllers(bool own) { controllers = own; }
    bool ownsControllers() const { return controllers; }
    // The title may boot: it has the window's settings.
    void start();

    void setting(const char *key, double value);
    void text(const char *key, const char *value);
    void key(int qt_key, int latin, uint32_t position, bool down);
    void character(quint64 form, quint32 key);
    quint64 textForm() const { return text_form; }
    void aim(float dx, float dy);
    void pointer(uint32_t screens, float x, float y, float width, float height, bool pressed);
    void input(bool guest);
    void mouse(const CafeUiMouse &mouse);
    bool wantsMouse() const { return wants_mouse; }
    // Asks for the picture of that view at that size, or a newer one.
    void want(uint32_t screens, uint32_t width, uint32_t height);
    const QImage &frame(uint32_t screens) const { return pictures[screens & 3].image; }
    // Another for each picture that arrives, whatever its view or title. Never 0.
    quint64 serial(uint32_t screens) const { return pictures[screens & 3].serial; }
    uint64_t title() const { return title_id; }
    void performance(bool show, CafeUiPerformance *out);
    void compiled(uint64_t id, CafeUiCompiled outcome);

    static Link *current() { return window; }
    static void setCurrent(Link *link) { window = link; }

signals:
    void ready();
    void pictureArrived();
    // The title asks for the mouse, or no longer does.
    void mouseWanted();
    void textFormChanged();
    // The runtime reported the title it now shows, as when HOME Menu starts a game.
    void titleArrived();
    // cafe_ui_missing_title in the title's process.
    void titleMissing(quint64 id, bool home_pressed);
    // cafe_ui_compile_title there.
    void titleWanted(quint64 id);

protected:
    qsizetype longest() const override;
    void refused() override;
    void handle(Message type, QDataStream &in) override;

private:
    struct Picture {
        QImage image;
        quint64 serial = 0;
        uint32_t width = 0, height = 0;
        bool outstanding = false;
    };
    void reset();
    QLocalServer server;
    QPointer<QProcess> process;
    std::array<Picture, 4> pictures;
    quint64 arrivals = 0;
    // Of the sizes asked for on this connection, in bytes. One asked for earlier can still be on its way.
    qsizetype largest_picture = 0;
    uint64_t title_id = 0;
    quint64 text_form = 0;
    bool statistics = false, stop_requested = false, wants_mouse = false, controllers = false;
    CafeUiPerformance latest{};
    static inline Link *window = nullptr;
};

// The host's table for a window that may show a title in another process: each call goes to the
// title while one is connected, and to the library's own host otherwise.
CafeUiHost through(const CafeUiHost &real, Link &link);

// The title's side.
class Client : public Channel {
    Q_OBJECT
public:
    explicit Client(const CafeUiHost *host);
    // Whether the window has sent anything yet.
    bool heard() const { return heard_window; }
    // Boots this title once the window has sent its settings.
    void connectTo(const QString &name, uint64_t title);
    // The same through a connection that was made before.
    void take(qintptr connected, uint64_t title);
    // Any thread.
    void frameReady();
    void missingTitle(uint64_t id, bool home_pressed);
    void compileTitle(uint64_t id);

protected:
    void handle(Message type, QDataStream &in) override;

private:
    struct View {
        uint32_t width = 0, height = 0;
        bool wanted = false, stale = false;
    };
    void pump();
    void begin();
    void poll();
    void syncInputRequests();
    const CafeUiHost *host;
    uint64_t title = 0;
    std::array<View, 4> views;
    std::atomic<bool> queued{false};
    uint64_t sent_title = 0;
    quint64 text_form = 0;
    bool heard_window = false;
    bool statistics = false, wants_mouse = false;
    QLocalSocket connection;
    QTimer timer;
};

} // namespace remote
