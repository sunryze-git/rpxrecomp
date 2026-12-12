// The host's sockets as ios_socket.cpp and ios_nssl.cpp use them: POSIX on Linux, Winsock on Windows,
// where a SOCKET is kept in an int (its handle values are small) and errors are read as errno values.
#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <mswsock.h>
#include <ws2tcpip.h>
#include <cerrno>
#define ESHUTDOWN WSAESHUTDOWN
#define EHOSTDOWN WSAEHOSTDOWN
// Windows raises no SIGPIPE, and host sockets are always non-blocking.
#define MSG_NOSIGNAL 0
#define MSG_DONTWAIT 0
#else
#include <arpa/inet.h>
#include <cerrno>
#include <linux/sockios.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace net {

#ifdef _WIN32
// A Winsock error (WSAGetLastError, SO_ERROR) as errno names it.
inline int errno_of(int error) {
    switch (error) {
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINPROGRESS: return EINPROGRESS;
    case WSAEALREADY: return EALREADY;
    case WSAENOTSOCK: return ENOTSOCK;
    case WSAEDESTADDRREQ: return EDESTADDRREQ;
    case WSAEMSGSIZE: return EMSGSIZE;
    case WSAEPROTOTYPE: return EPROTOTYPE;
    case WSAENOPROTOOPT: return ENOPROTOOPT;
    case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
    case WSAEOPNOTSUPP: return EOPNOTSUPP;
    case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAENETDOWN: return ENETDOWN;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAECONNRESET: return ECONNRESET;
    case WSAENOBUFS: return ENOBUFS;
    case WSAEISCONN: return EISCONN;
    case WSAENOTCONN: return ENOTCONN;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAEMFILE: return EMFILE;
    case WSAEINVAL: return EINVAL;
    case WSAEFAULT: return EFAULT;
    case WSAEBADF: return EBADF;
    case WSAEINTR: return EINTR;
    default: return error;
    }
}

// The error of the last socket call.
inline int socket_errno() { return errno_of(WSAGetLastError()); }

// A non-blocking socket of `type`, which processes Cafe starts do not inherit.
inline int open_socket(int type) {
    SOCKET handle = WSASocketW(AF_INET, type, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (handle == INVALID_SOCKET) return -1;
    u_long nonblocking = 1;
    ioctlsocket(handle, FIONBIO, &nonblocking);
    if (type == SOCK_DGRAM) {
        // As on Linux, a port unreachable answer to a datagram is no error on an unconnected socket.
        BOOL report = FALSE;
        DWORD bytes;
        WSAIoctl(handle, SIO_UDP_CONNRESET, &report, sizeof report, nullptr, 0, &bytes, nullptr, nullptr);
    }
    return (int)handle;
}

// Winsock says WSAEWOULDBLOCK for a connection under way, where POSIX says EINPROGRESS.
inline int connect(int fd, const sockaddr *address, socklen_t length) {
    if (::connect((SOCKET)fd, address, length) == 0) return 0;
    if (WSAGetLastError() == WSAEWOULDBLOCK) WSASetLastError(WSAEINPROGRESS);
    return -1;
}

inline int accept_socket(int fd, sockaddr *address, socklen_t *length) {
    SOCKET handle = ::accept((SOCKET)fd, address, length);
    if (handle == INVALID_SOCKET) return -1;
    u_long nonblocking = 1;
    ioctlsocket(handle, FIONBIO, &nonblocking);
    return (int)handle;
}

inline void close_socket(int fd) { closesocket((SOCKET)fd); }

// The bytes waiting to be read, or to be sent, which Windows does not count.
inline int queued_bytes(int fd, bool received) {
    u_long bytes = 0;
    if (received) ioctlsocket((SOCKET)fd, FIONREAD, &bytes);
    return (int)bytes;
}

// WSAPoll takes no POLLPRI (out-of-band data stays unreported) and no empty set.
inline int poll(pollfd *fds, size_t count, int timeout_ms) {
    if (!count) {
        Sleep(timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
        return 0;
    }
    for (size_t i = 0; i < count; i++) fds[i].events &= ~POLLPRI;
    return WSAPoll(fds, (ULONG)count, timeout_ms);
}
#else
inline int errno_of(int error) { return error; }

inline int socket_errno() { return errno; }

inline int open_socket(int type) { return ::socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0); }

inline int accept_socket(int fd, sockaddr *address, socklen_t *length) {
    return accept4(fd, address, length, SOCK_NONBLOCK | SOCK_CLOEXEC);
}

inline void close_socket(int fd) { ::close(fd); }

using ::connect;

inline int queued_bytes(int fd, bool received) {
    int bytes = 0;
    ::ioctl(fd, received ? FIONREAD : SIOCOUTQ, &bytes);
    return bytes;
}

using ::poll;
#endif

} // namespace net
