#include "remote.h"
#include <QCoreApplication>
#include <QDataStream>
#include <QTimer>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace remote {

std::atomic<int> input_target{-1};

namespace {
constexpr uint32_t kMaxSide = 16384;
}

void Channel::adopt(QLocalSocket *connection) {
    socket = connection;
    buffer.clear();
    connect(connection, &QLocalSocket::readyRead, this, &Channel::read);
    connect(connection, &QLocalSocket::disconnected, this, &Channel::closed);
}

void Channel::send(Message type, const std::function<void(QDataStream &)> &fill) {
    if (!connected()) return;
    QByteArray body;
    QDataStream out(&body, QIODevice::WriteOnly);
    out << quint8(type);
    if (fill) fill(out);
    QByteArray size;
    QDataStream(&size, QIODevice::WriteOnly) << quint32(body.size());
    socket->write(size);
    socket->write(body);
    socket->flush();
}

void Channel::read() {
    buffer += socket->readAll();
    for (;;) {
        quint32 size = 0;
        if (buffer.size() < qsizetype(sizeof size)) return;
        QDataStream(buffer) >> size;
        if (qsizetype(size) > longest()) {
            std::fprintf(stderr, "cafe: dropped a connection for a message of %u bytes\n", size);
            // Nothing after it can be read without it.
            buffer.clear();
            socket->abort();
            refused();
            return;
        }
        if (buffer.size() < qsizetype(sizeof size) + qsizetype(size)) return;
        const QByteArray body = QByteArray::fromRawData(buffer.constData() + sizeof size, size);
        QDataStream in(body);
        quint8 type = 0;
        in >> type;
        handle(Message(type), in);
        buffer.remove(0, sizeof size + size);
    }
}

Link::Link(QObject *parent) : Channel(parent) {
    server.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&server, &QLocalServer::newConnection, this, [this] {
        adopt(server.nextPendingConnection());
        server.close();
        emit ready();
    });
    connect(this, &Channel::closed, this, [this] {
        reset();
        if (socket) socket->deleteLater();
        emit pictureArrived();
    });
}

QString Link::open() {
    close();
    stop_requested = false;
    static int count = 0;
    const QString name = QStringLiteral("cafe-%1-%2").arg(QCoreApplication::applicationPid()).arg(++count);
    QLocalServer::removeServer(name);
    return server.listen(name) ? server.fullServerName() : QString();
}

void Link::close() {
    server.close();
    if (socket) socket->disconnectFromServer();
    reset();
}

void Link::reset() {
    pictures = {};
    title_id = 0;
    statistics = wants_mouse = false;
    if (std::exchange(text_form, 0)) emit textFormChanged();
    latest = {};
    largest_picture = 0;
}

// A message is its type and its fields, a picture's being its view, its size and its pixels.
qsizetype Link::longest() const {
    return 1 + std::max<qsizetype>(sizeof(CafeUiPerformance), 3 * sizeof(quint32) + largest_picture);
}

// A title that sends such a message is not left running.
void Link::refused() {
    if (running()) process->kill();
}

void Link::stop() {
    if (!running()) return;
    stop_requested = true;
    if (!connected()) return terminate();
    const qint64 pid = process->processId();
    send(Message::Stop);
    // A title that does not stop by itself is ended.
    QTimer::singleShot(5000, this, [this, pid] {
        if (running() && process->processId() == pid) process->kill();
    });
}

void Link::terminate() {
    if (!running()) return;
    process->kill();
    process->waitForFinished(3000);
}

void Link::start() { send(Message::Start); }

void Link::setting(const char *key, double value) {
    send(Message::Setting, [&](QDataStream &out) { out << QString::fromUtf8(key) << value; });
}

void Link::text(const char *key, const char *value) {
    send(Message::Text, [&](QDataStream &out) { out << QByteArray(key) << QByteArray(value); });
}

void Link::key(int qt_key, int latin, uint32_t position, bool down) {
    send(Message::Key, [&](QDataStream &out) { out << qint32(qt_key) << qint32(latin) << quint32(position) << down; });
}

void Link::character(quint64 form, quint32 key) {
    send(Message::Character, [&](QDataStream &out) { out << form << key; });
}

void Link::aim(float dx, float dy) {
    send(Message::Aim, [&](QDataStream &out) { out << dx << dy; });
}

void Link::pointer(uint32_t screens, float x, float y, float width, float height, bool pressed) {
    send(Message::Pointer, [&](QDataStream &out) { out << quint32(screens) << x << y << width << height << pressed; });
}

void Link::input(bool guest) {
    send(Message::Input, [&](QDataStream &out) { out << guest; });
}

void Link::mouse(const CafeUiMouse &mouse) {
    send(Message::Mouse, [&](QDataStream &out) { out.writeRawData(reinterpret_cast<const char *>(&mouse), sizeof mouse); });
}

void Link::want(uint32_t screens, uint32_t width, uint32_t height) {
    auto &slot = pictures[screens & 3];
    if (!connected() || (slot.outstanding && slot.width == width && slot.height == height)) return;
    slot.width = width;
    slot.height = height;
    slot.outstanding = true;
    largest_picture = std::max(largest_picture, qsizetype(width) * height * 4);
    send(Message::Want, [&](QDataStream &out) { out << quint32(screens & 3) << quint32(width) << quint32(height); });
}

void Link::performance(bool show, CafeUiPerformance *out) {
    if (show != statistics) {
        statistics = show;
        send(Message::Statistics, [&](QDataStream &stream) { stream << show; });
    }
    *out = latest;
}

void Link::compiled(uint64_t id, CafeUiCompiled outcome) {
    send(Message::Compiled, [&](QDataStream &out) { out << quint64(id) << quint8(outcome); });
}

void Link::handle(Message type, QDataStream &in) {
    switch (type) {
    case Message::Frame: {
        quint32 view = 0, width = 0, height = 0;
        in >> view >> width >> height;
        if (view > 3 || !width || !height || width > kMaxSide || height > kMaxSide) return;
        auto &slot = pictures[view];
        const qint64 bytes = qint64(width) * height * 4;
        // A picture whose pixels did not come gets no memory.
        QImage image = in.device()->bytesAvailable() < bytes ? QImage() : QImage(int(width), int(height), QImage::Format_RGBX8888);
        if (image.isNull() || in.readRawData(reinterpret_cast<char *>(image.bits()), int(bytes)) != bytes) {
            slot.outstanding = false;
            return;
        }
        slot.image = std::move(image);
        slot.serial = ++arrivals;
        slot.outstanding = false;
        emit pictureArrived();
        break;
    }
    case Message::Title: {
        quint64 id = 0;
        in >> id;
        title_id = id;
        emit titleArrived();
        break;
    }
    case Message::Performance: {
        CafeUiPerformance stats;
        if (in.readRawData(reinterpret_cast<char *>(&stats), sizeof stats) != sizeof stats) break;
        // It says how many of the intervals to read.
        stats.count = std::min(stats.count, CafeUiPerformance::capacity);
        latest = stats;
        break;
    }
    case Message::Missing: {
        quint64 id = 0;
        bool home_pressed = false;
        in >> id >> home_pressed;
        emit titleMissing(id, home_pressed);
        break;
    }
    case Message::Compile: {
        quint64 id = 0;
        in >> id;
        emit titleWanted(id);
        break;
    }
    case Message::TextForm:
        in >> text_form;
        emit textFormChanged();
        break;
    case Message::WantsMouse:
        in >> wants_mouse;
        emit mouseWanted();
        break;
    default: break;
    }
}

CafeUiHost through(const CafeUiHost &real, Link &link) {
    static const CafeUiHost *base;
    static Link *window;
    base = &real;
    window = &link;
    CafeUiHost host = real;
    host.performance = [](bool show, CafeUiPerformance *out) {
        if (window->connected()) window->performance(show, out);
        else base->performance(show, out);
    };
    host.title_id = [](void *user) -> uint64_t { return window->connected() ? window->title() : base->title_id(user); };
    host.setting = [](void *user, const char *key, double value) {
        // The menu's controller is read here, and the title's too where this process owns them.
        const bool controller = std::strncmp(key, "pad.", 4) == 0;
        if (window->connected() && !(controller && window->ownsControllers())) window->setting(key, value);
        if (!window->connected() || controller) base->setting(user, key, value);
    };
    host.text = [](void *user, const char *key, const char *value) {
        if (!window->ownsControllers()) window->text(key, value);
        if (base->text) base->text(user, key, value);
    };
    host.stop = [](void *user) {
        if (window->running()) window->stop();
        else base->stop(user);
    };
    host.compiled = [](void *user, uint64_t id, CafeUiCompiled outcome) {
        if (window->connected()) window->compiled(id, outcome);
        else base->compiled(user, id, outcome);
    };
    host.restart = [](void *user) {
        window->terminate();
        base->restart(user);
    };
    host.key = [](void *user, int key, int latin, uint32_t position, bool down) {
        if (window->connected()) window->key(key, latin, position, down);
        else base->key(user, key, latin, position, down);
    };
    host.text_form = [](void *user) -> uint64_t {
        if (window->connected()) return window->textForm();
        return base->text_form ? base->text_form(user) : 0;
    };
    host.character = [](void *user, uint64_t form, uint32_t key) {
        if (window->connected()) window->character(form, key);
        else if (base->character) base->character(user, form, key);
    };
    host.mouse = [](void *user, const CafeUiMouse *mouse) {
        if (window->connected()) window->mouse(*mouse);
        else base->mouse(user, mouse);
    };
    host.wants_mouse = [](void *user) { return window->connected() ? window->wantsMouse() : base->wants_mouse(user); };
    host.aim = [](void *user, float dx, float dy) {
        if (window->connected() && !window->ownsControllers()) window->aim(dx, dy);
        else base->aim(user, dx, dy);
    };
    host.pointer = [](void *user, uint32_t screens, float x, float y, float width, float height, bool pressed) {
        if (window->connected()) window->pointer(screens, x, y, width, height, pressed);
        else base->pointer(user, screens, x, y, width, height, pressed);
    };
    return host;
}

Client::Client(const CafeUiHost *host) : host(host) {
    connect(&timer, &QTimer::timeout, this, &Client::poll);
    connect(&connection, &QLocalSocket::connected, this, &Client::begin);
    connect(&connection, &QLocalSocket::errorOccurred, this, &Channel::closed);
}

void Client::connectTo(const QString &name, uint64_t id) {
    title = id;
    adopt(&connection);
    connection.connectToServer(name);
}

void Client::take(qintptr connected, uint64_t id) {
    title = id;
    adopt(&connection);
    if (connection.setSocketDescriptor(connected)) begin();
    else emit closed();
}

void Client::begin() {
    poll();
    timer.start(250);
}

void Client::frameReady() {
    if (queued.exchange(true)) return;
    QMetaObject::invokeMethod(this, [this] {
        queued = false;
        for (auto &view : views) view.stale = true;
        syncInputRequests();
        pump();
    }, Qt::QueuedConnection);
}

void Client::missingTitle(uint64_t id, bool home_pressed) {
    QMetaObject::invokeMethod(this, [this, id, home_pressed] {
        send(Message::Missing, [&](QDataStream &out) { out << quint64(id) << home_pressed; });
    }, Qt::QueuedConnection);
}

void Client::compileTitle(uint64_t id) {
    QMetaObject::invokeMethod(this, [this, id] {
        send(Message::Compile, [id](QDataStream &out) { out << quint64(id); });
    }, Qt::QueuedConnection);
}

void Client::handle(Message type, QDataStream &in) {
    heard_window = true;
    switch (type) {
    case Message::Setting: {
        QString key;
        double value = 0;
        in >> key >> value;
        host->setting(host->user, key.toUtf8().constData(), value);
        break;
    }
    case Message::Text: {
        QByteArray key, value;
        in >> key >> value;
        if (host->text) host->text(host->user, key.constData(), value.constData());
        break;
    }
    case Message::Key: {
        qint32 key = 0, latin = 0;
        quint32 position = 0;
        bool down = false;
        in >> key >> latin >> position >> down;
        host->key(host->user, key, latin, position, down);
        break;
    }
    case Message::Character: {
        quint64 form = 0;
        quint32 key = 0;
        in >> form >> key;
        if (host->character) host->character(host->user, form, key);
        break;
    }
    case Message::Mouse: {
        CafeUiMouse mouse{};
        if (in.readRawData(reinterpret_cast<char *>(&mouse), sizeof mouse) == sizeof mouse) host->mouse(host->user, &mouse);
        break;
    }
    case Message::Aim: {
        float dx = 0, dy = 0;
        in >> dx >> dy;
        host->aim(host->user, dx, dy);
        break;
    }
    case Message::Pointer: {
        quint32 screens = 0;
        float x = 0, y = 0, width = 0, height = 0;
        bool pressed = false;
        in >> screens >> x >> y >> width >> height >> pressed;
        host->pointer(host->user, screens, x, y, width, height, pressed);
        break;
    }
    case Message::Stop: host->stop(host->user); break;
    case Message::Input: {
        bool guest = false;
        in >> guest;
        input_target = guest ? CAFE_UI_INPUT_GUEST : CAFE_UI_INPUT_NONE;
        break;
    }
    case Message::Want: {
        quint32 index = 0, width = 0, height = 0;
        in >> index >> width >> height;
        if (index > 3 || !width || !height || width > kMaxSide || height > kMaxSide) return;
        auto &view = views[index];
        view.stale |= view.width != width || view.height != height;
        view.width = width;
        view.height = height;
        view.wanted = true;
        pump();
        break;
    }
    case Message::Statistics: in >> statistics; break;
    case Message::Start: host->launch(host->user, title); break;
    case Message::Compiled: {
        quint64 id = 0;
        quint8 outcome = CAFE_UI_NOT_COMPILED;
        in >> id >> outcome;
        host->compiled(host->user, id, CafeUiCompiled(outcome));
        break;
    }
    default: break;
    }
}

// Sends each wanted view whose picture changed since it last went out. A view with no guest frame yet
// waits for the next one.
void Client::pump() {
    for (uint32_t index = 0; index < views.size(); ++index) {
        auto &view = views[index];
        const uint8_t *pixels = nullptr;
        if (!view.wanted || !view.stale || !host->capture(host->user, index, view.width, view.height, &pixels)) continue;
        view.wanted = view.stale = false;
        send(Message::Frame, [&](QDataStream &out) {
            out << quint32(index) << quint32(view.width) << quint32(view.height);
            out.writeRawData(reinterpret_cast<const char *>(pixels), int(size_t(view.width) * view.height * 4));
        });
    }
}

void Client::syncInputRequests() {
    const quint64 form = host->text_form ? host->text_form(host->user) : 0;
    if (std::exchange(text_form, form) != form)
        send(Message::TextForm, [form](QDataStream &out) { out << form; });
    const bool wanted = host->wants_mouse(host->user);
    if (wanted == wants_mouse) return;
    wants_mouse = wanted;
    send(Message::WantsMouse, [wanted](QDataStream &out) { out << wanted; });
}

void Client::poll() {
    syncInputRequests();
    if (const uint64_t id = host->title_id(host->user); id != sent_title) {
        sent_title = id;
        send(Message::Title, [&](QDataStream &out) { out << quint64(id); });
    }
    if (statistics) {
        CafeUiPerformance stats;
        host->performance(true, &stats);
        send(Message::Performance, [&](QDataStream &out) {
            out.writeRawData(reinterpret_cast<const char *>(&stats), sizeof stats);
        });
    }
}

} // namespace remote
