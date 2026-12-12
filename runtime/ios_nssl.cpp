// /dev/nsec/nssl, NSEC's TLS resource manager, on OpenSSL. A context holds the server certificates a
// connection trusts; a connection runs TLS over a socket of the caller's /dev/socket session.
//
// Requests are those nsysnet.rpl builds (OS title 5.5, 0x0210B020 on): an ioctl with a small block for
// most commands, an ioctlv where data moves. The host socket is non-blocking, so a command that needs
// the network answers WantRead or WantWrite; for a blocking connection nsysnet itself waits with
// select and asks again (NSSLDoHandshake, 0x0210B990).
//
// Server certificates come from the console's certificate store title (0005001B-10054000) on the
// NAND. Client certificates there have encrypted keys, so a server that asks for one fails the
// handshake. RECOMP_NSSL_VERIFY=0 accepts any server certificate.
#include "fs.h"
#include "ios.h"
#include "nand.h"
#include "net.h"
#include "runtime.h"
#include <arpa/inet.h>
#include <cstring>
#include <fstream>
#include <map>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <set>
#include <sstream>
#include <vector>

namespace {

enum Command : uint32_t {
    kCreateContext = 1,
    kDestroyContext = 2,
    kSetClientPki = 3,
    kSetClientPkiExternal = 4,
    kAddServerPki = 5,
    kAddServerPkiGroups = 6,
    kAddServerPkiExternal = 7,
    kCreateConnection = 8,
    kDestroyConnection = 9,
    kDoHandshake = 10,
    kRead = 11,
    kWrite = 12,
    kGetSession = 13,
    kSetSession = 14,
    kFreeSession = 15,
    kGetPending = 16,
    kGetPeerCertSize = 17,
    kGetPeerCert = 18,
    kGetCipherInfo = 19,
    kRemoveSession = 20,
};

// NSSLError, wut nsysnet/nssl.h.
enum Error : int32_t {
    kOk = 0,
    kGeneric = -1,
    kInvalidContext = -0x280001,
    kInvalidCertId = -0x280002,
    kInvalidConnection = -0x280004,
    kInvalidCert = -0x280005,
    kZeroReturn = -0x280006,
    kWantRead = -0x280007,
    kWantWrite = -0x280008,
    kIoError = -0x280009,
    kLibError = -0x28000a,
    kOutOfMemory = -0x28000c,
    kHandshakeError = -0x28000e,
    kInvalidFd = -0x280010,
    kNoPeerCert = -0x280018,
    kInsufficientSize = -0x280019,
    kNoCipher = -0x28001a,
    kInvalidArg = -0x28001b,
    kInvalidSession = -0x28001c,
    kNoSession = -0x28001d,
};

// CreateConnection's block: {context, options, socket, block}.
constexpr uint32_t kConnectionBlockSize = 0x10;
constexpr size_t kMaxHostName = 0x100;

const bool g_log = getenv("RECOMP_NET_LOG") != nullptr;

bool verify_servers() {
    static const bool value = [] {
        const char *setting = getenv("RECOMP_NSSL_VERIFY");
        return !setting || strcmp(setting, "0") != 0;
    }();
    return value;
}

// A server certificate of the console's store.
struct StoredCert {
    uint32_t groups = 0;
    std::string path;
};

// The store's server certificates by id, from certstore_metadata.txt: one line per certificate,
// "id = 100; type = 1; ...; paths = scerts/X.der; pid= -4; groups= 1;". Type 1 is a server CA, and
// groups the mask NSSLAddServerPKIGroups selects with.
const std::map<uint32_t, StoredCert> &stored_certs() {
    static const std::map<uint32_t, StoredCert> certs = [] {
        std::map<uint32_t, StoredCert> found;
        NandView view;
        view.iosu = true;
        const std::string content = "/vol/storage_mlc01/sys/title/0005001b/10054000/content/";
        NandPath metadata = nand().resolve(view, content + "certstore_metadata.txt", NandIntent::Read);
        std::ifstream file(metadata.host);
        if (metadata.status != NandStatus::Ok || !file) {
            log_line("nssl: no certificate store on the NAND, so no server is trusted");
            return found;
        }
        std::string line;
        while (std::getline(file, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::map<std::string, std::string> fields;
            std::istringstream parts(line);
            std::string part;
            while (std::getline(parts, part, ';')) {
                size_t equals = part.find('=');
                if (equals == std::string::npos) continue;
                auto trim = [](std::string text) {
                    size_t first = text.find_first_not_of(" \t\r"), last = text.find_last_not_of(" \t\r");
                    return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
                };
                fields[trim(part.substr(0, equals))] = trim(part.substr(equals + 1));
            }
            if (fields["type"] != "1" || fields["id"].empty() || fields["paths"].empty()) continue;
            std::string path = fields["paths"].substr(0, fields["paths"].find(','));
            NandPath cert = nand().resolve(view, content + path, NandIntent::Read);
            if (cert.status != NandStatus::Ok) continue;
            found[strtoul(fields["id"].c_str(), nullptr, 10)] = {
                (uint32_t)strtoul(fields["groups"].c_str(), nullptr, 0), cert.host};
        }
        return found;
    }();
    return certs;
}

// A certificate in DER or PEM.
X509 *parse_cert(const uint8_t *data, size_t size) {
    const uint8_t *cursor = data;
    if (X509 *cert = d2i_X509(nullptr, &cursor, (long)size)) return cert;
    BIO *bio = BIO_new_mem_buf(data, (int)size);
    X509 *cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
    BIO_free(bio);
    ERR_clear_error();
    return cert;
}

X509 *load_stored(const StoredCert &stored) {
    std::ifstream file(stored.path, std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return data.empty() ? nullptr : parse_cert(data.data(), data.size());
}

bool add_cert(SSL_CTX *context, X509 *cert) {
    if (!cert) return false;
    X509_STORE_add_cert(SSL_CTX_get_cert_store(context), cert);
    X509_free(cert);
    ERR_clear_error();
    return true;
}

struct Connection {
    SSL *ssl = nullptr;
    std::shared_ptr<net::HostSocket> socket;
    std::string host;
    bool reported = false;
};

// What one open holds. Handles count from 1 in each.
struct Session {
    std::map<int32_t, SSL_CTX *> contexts;
    std::map<int32_t, Connection> connections;
    std::map<int32_t, SSL_SESSION *> sessions;
    int32_t next = 1;

    ~Session() {
        for (auto &[handle, connection] : connections) SSL_free(connection.ssl);
        for (auto &[handle, context] : contexts) SSL_CTX_free(context);
        for (auto &[handle, session] : sessions) SSL_SESSION_free(session);
    }
};

class Nssl : public ios::Device {
    std::map<int32_t, Session> sessions;
    int32_t next_session = 0;
    std::set<uint32_t> reported;

    void report(const char *what, uint32_t value) {
        if (reported.insert(value).second) log_line("nssl: %s 0x%x is not implemented", what, value);
    }

    SSL_CTX *context(Session &session, uint32_t handle) {
        auto found = session.contexts.find((int32_t)handle);
        return found == session.contexts.end() ? nullptr : found->second;
    }

    Connection *connection(Session &session, uint32_t handle) {
        auto found = session.connections.find((int32_t)handle);
        return found == session.connections.end() ? nullptr : &found->second;
    }

    // What an SSL call that returned `result` answers.
    int32_t ssl_error(Connection &connection, int result, int32_t failure) {
        int error = SSL_get_error(connection.ssl, result);
        switch (error) {
        case SSL_ERROR_WANT_READ: return kWantRead;
        case SSL_ERROR_WANT_WRITE: return kWantWrite;
        case SSL_ERROR_ZERO_RETURN: return kZeroReturn;
        }
        if (!connection.reported) {
            connection.reported = true;
            long verify = SSL_get_verify_result(connection.ssl);
            unsigned long code = ERR_peek_error();
            log_line("nssl: %s: %s%s%s", connection.host.empty() ? "connection" : connection.host.c_str(),
                     error == SSL_ERROR_SYSCALL ? "I/O error" : code ? ERR_reason_error_string(code) : "TLS error",
                     verify != X509_V_OK ? ", certificate: " : "",
                     verify != X509_V_OK ? X509_verify_cert_error_string(verify) : "");
        }
        ERR_clear_error();
        return error == SSL_ERROR_SYSCALL ? kIoError : failure;
    }

    int32_t create_context(Session &session) {
        SSL_CTX *context = SSL_CTX_new(TLS_client_method());
        if (!context) return kOutOfMemory;
        SSL_CTX_set_verify(context, verify_servers() ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, nullptr);
        SSL_CTX_set_mode(context, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        // A server that closes without close_notify, as many HTTP servers do, ends the stream.
        SSL_CTX_set_options(context, SSL_OP_IGNORE_UNEXPECTED_EOF);
        int32_t handle = session.next++;
        session.contexts[handle] = context;
        return handle;
    }

    int32_t add_server_pki(Session &session, uint32_t handle, uint32_t id) {
        SSL_CTX *found = context(session, handle);
        if (!found) return kInvalidContext;
        auto stored = stored_certs().find(id);
        if (stored == stored_certs().end()) return kInvalidCertId;
        return add_cert(found, load_stored(stored->second)) ? kOk : kInvalidCert;
    }

    // Adds the store's certificates of the groups ({context, groups}); the answer gets the counts of
    // those that loaded and those that did not at 8 and 0xC.
    int32_t add_server_pki_groups(Session &session, uint32_t in, uint32_t out) {
        SSL_CTX *found = context(session, ld32(in));
        if (!found) return kInvalidContext;
        uint32_t groups = ld32(in + 4), valid = 0, invalid = 0;
        for (const auto &[id, stored] : stored_certs()) {
            if (!(stored.groups & groups)) continue;
            add_cert(found, load_stored(stored)) ? valid++ : invalid++;
        }
        st32(out + 8, valid);
        st32(out + 0xC, invalid);
        return kOk;
    }

    int32_t create_connection(Session &session, const ios::Ioctlv &request) {
        if (request.in.size() < 2 || request.in[1].len < kConnectionBlockSize) return kInvalidArg;
        uint32_t block = request.in[1].addr;
        SSL_CTX *found = context(session, ld32(block));
        if (!found) return kInvalidContext;
        uint32_t options = ld32(block + 4);
        auto socket = net::process_socket((int32_t)ld32(block + 8));
        if (!socket) return kInvalidFd;
        const char *name = (const char *)host(request.in[0].addr);
        std::string host_name(name, strnlen(name, std::min<size_t>(request.in[0].len, kMaxHostName)));
        SSL *ssl = SSL_new(found);
        if (!ssl || !SSL_set_fd(ssl, socket->fd)) {
            SSL_free(ssl);
            return kOutOfMemory;
        }
        SSL_set_connect_state(ssl);
        if (!host_name.empty()) {
            in_addr address;
            bool literal = inet_pton(AF_INET, host_name.c_str(), &address) == 1;
            if (!literal) SSL_set_tlsext_host_name(ssl, host_name.c_str());
            if (verify_servers()) {
                X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
                literal ? X509_VERIFY_PARAM_set1_ip_asc(param, host_name.c_str())
                        : X509_VERIFY_PARAM_set1_host(param, host_name.c_str(), 0);
            }
        }
        if (g_log) log_line("nssl: connection to %s, options 0x%x", host_name.c_str(), options);
        int32_t handle = session.next++;
        session.connections[handle] = {ssl, std::move(socket), host_name};
        return handle;
    }

    int32_t read(Session &session, const ios::Ioctlv &request) {
        if (request.in.empty() || request.in[0].len < 4 || request.out.size() < 2 || request.out[1].len < 4)
            return kInvalidArg;
        Connection *found = connection(session, ld32(request.in[0].addr));
        if (!found) return kInvalidConnection;
        const ios::Buffer &buffer = request.out[0];
        if (!buffer.len) {
            st32(request.out[1].addr, 0);
            return kOk;
        }
        // SSL_get_error reads the thread's error queue, which must hold only this call's errors.
        ERR_clear_error();
        int result = SSL_read(found->ssl, host(buffer.addr), (int)buffer.len);
        if (result <= 0) return ssl_error(*found, result, kLibError);
        st32(request.out[1].addr, result);
        return kOk;
    }

    int32_t write(Session &session, const ios::Ioctlv &request) {
        if (request.in.size() < 2 || request.in[0].len < 4 || request.out.empty() || request.out[0].len < 4)
            return kInvalidArg;
        Connection *found = connection(session, ld32(request.in[0].addr));
        if (!found) return kInvalidConnection;
        const ios::Buffer &buffer = request.in[1];
        if (!buffer.len) {
            st32(request.out[0].addr, 0);
            return kOk;
        }
        ERR_clear_error();
        int result = SSL_write(found->ssl, host(buffer.addr), (int)buffer.len);
        if (result <= 0) return ssl_error(*found, result, kLibError);
        st32(request.out[0].addr, result);
        return kOk;
    }

    // The peer's certificate in DER, or null.
    static std::vector<uint8_t> peer_cert(Connection &connection) {
        std::vector<uint8_t> der;
        X509 *cert = SSL_get1_peer_certificate(connection.ssl);
        if (!cert) return der;
        int size = i2d_X509(cert, nullptr);
        if (size > 0) {
            der.resize(size);
            uint8_t *cursor = der.data();
            i2d_X509(cert, &cursor);
        }
        X509_free(cert);
        return der;
    }

    int32_t command(Session &session, const ios::Ioctl &request) {
        uint32_t in = request.in.addr, out = request.out.len ? request.out.addr : in;
        auto needs = [&](uint32_t size) { return request.in.len >= size; };
        switch (request.cmd) {
        case kCreateContext: return create_context(session);
        case kDestroyContext: {
            if (!needs(4)) return kInvalidArg;
            auto found = session.contexts.find((int32_t)ld32(in));
            if (found == session.contexts.end()) return kInvalidContext;
            // Connections hold a reference of their own.
            SSL_CTX_free(found->second);
            session.contexts.erase(found);
            return kOk;
        }
        case kSetClientPki:
            if (!needs(8)) return kInvalidArg;
            if (!context(session, ld32(in))) return kInvalidContext;
            report("client certificate", ld32(in + 4));
            return kOk;
        case kAddServerPki: return needs(8) ? add_server_pki(session, ld32(in), ld32(in + 4)) : kInvalidArg;
        case kAddServerPkiGroups:
            return needs(8) && (request.out.len ? request.out.len : request.in.len) >= 0x10
                       ? add_server_pki_groups(session, in, out)
                       : kInvalidArg;
        case kDestroyConnection: {
            if (!needs(4)) return kInvalidArg;
            auto found = session.connections.find((int32_t)ld32(in));
            if (found == session.connections.end()) return kInvalidConnection;
            if (SSL_is_init_finished(found->second.ssl)) SSL_shutdown(found->second.ssl);
            SSL_free(found->second.ssl);
            ERR_clear_error();
            session.connections.erase(found);
            return kOk;
        }
        case kDoHandshake: {
            if (!needs(4)) return kInvalidArg;
            Connection *found = connection(session, ld32(in));
            if (!found) return kInvalidConnection;
            ERR_clear_error();
            int result = SSL_do_handshake(found->ssl);
            if (result == 1) {
                if (g_log) log_line("nssl: %s: %s", found->host.c_str(), SSL_get_version(found->ssl));
                return kOk;
            }
            return ssl_error(*found, result, kHandshakeError);
        }
        case kGetPending: {
            if (!needs(8)) return kInvalidArg;
            Connection *found = connection(session, ld32(in));
            if (!found) return kInvalidConnection;
            st32(out + 4, SSL_pending(found->ssl));
            return kOk;
        }
        case kGetPeerCertSize: {
            if (!needs(8)) return kInvalidArg;
            Connection *found = connection(session, ld32(in));
            if (!found) return kInvalidConnection;
            std::vector<uint8_t> der = peer_cert(*found);
            if (der.empty()) return kNoPeerCert;
            st32(out + 4, der.size());
            return kOk;
        }
        case kGetSession: {
            if (!needs(4)) return kInvalidArg;
            Connection *found = connection(session, ld32(in));
            if (!found) return kInvalidConnection;
            SSL_SESSION *saved = SSL_get1_session(found->ssl);
            if (!saved) return kNoSession;
            int32_t handle = session.next++;
            session.sessions[handle] = saved;
            return handle;
        }
        case kSetSession: {
            if (!needs(8)) return kInvalidArg;
            Connection *found = connection(session, ld32(in));
            if (!found) return kInvalidConnection;
            auto saved = session.sessions.find((int32_t)ld32(in + 4));
            if (saved == session.sessions.end()) return kInvalidSession;
            SSL_set_session(found->ssl, saved->second);
            return kOk;
        }
        case kFreeSession:
        case kRemoveSession: {
            if (!needs(4)) return kInvalidArg;
            auto saved = session.sessions.find((int32_t)ld32(in));
            if (saved == session.sessions.end()) return kInvalidSession;
            SSL_SESSION_free(saved->second);
            session.sessions.erase(saved);
            return kOk;
        }
        }
        report("command", request.cmd);
        return kGeneric;
    }

    int32_t vector_command(Session &session, const ios::Ioctlv &request) {
        switch (request.cmd) {
        case kCreateConnection: return create_connection(session, request);
        case kRead: return read(session, request);
        case kWrite: return write(session, request);
        case kAddServerPkiExternal: {
            if (request.in.size() < 2 || request.in[1].len < 8) return kInvalidArg;
            SSL_CTX *found = context(session, ld32(request.in[1].addr));
            if (!found) return kInvalidContext;
            return add_cert(found, parse_cert(host(request.in[0].addr), request.in[0].len)) ? kOk : kInvalidCert;
        }
        case kGetPeerCert: {
            if (request.in.empty() || request.in[0].len < 4 || request.out.size() < 2 || request.out[1].len < 4)
                return kInvalidArg;
            Connection *found = connection(session, ld32(request.in[0].addr));
            if (!found) return kInvalidConnection;
            std::vector<uint8_t> der = peer_cert(*found);
            if (der.empty()) return kNoPeerCert;
            if (der.size() > request.out[0].len) return kInsufficientSize;
            memcpy(host(request.out[0].addr), der.data(), der.size());
            st32(request.out[1].addr, der.size());
            return kOk;
        }
        case kSetClientPkiExternal: report("command", request.cmd); return kOk;
        case kGetCipherInfo: report("command", request.cmd); return kNoCipher;
        }
        report("command", request.cmd);
        return kGeneric;
    }

    int32_t offline(uint32_t command) {
        if (reported.insert(command | 0x80000000u).second) log_line("nssl: command 0x%x fails, as offline", command);
        return kGeneric;
    }

public:
    int32_t open(const char *, uint32_t) override {
        int32_t fd = next_session++;
        sessions[fd];
        return fd;
    }

    int32_t close(int32_t fd) override { return sessions.erase(fd) ? ios::kOk : ios::kInvalid; }

    int32_t ioctl(int32_t fd, const ios::Ioctl &request) override {
        auto found = sessions.find(fd);
        if (found == sessions.end()) return ios::kInvalid;
        if (!net::online()) return offline(request.cmd);
        return command(found->second, request);
    }

    int32_t ioctlv(int32_t fd, const ios::Ioctlv &request) override {
        auto found = sessions.find(fd);
        if (found == sessions.end()) return ios::kInvalid;
        if (!net::online()) return offline(request.cmd);
        return vector_command(found->second, request);
    }
};

const ios::Registration g_nssl("/dev/nsec/nssl", std::make_unique<Nssl>());

} // namespace
