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
#include "net_host.h"
#include "runtime.h"
#include <csignal>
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
    kExportServerCert = 22,
    kExportClientCert = 23,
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
    kCertReadError = -0x280022,
    kPrivateKeyReadError = -0x280026,
    kInvalidPrivateKey = -0x280027,
    kCertNotExportable = -0x28002f,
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

// An entry of the console's certificate store.
struct StoredCert {
    uint32_t type = 0, properties = 0, groups = 0;
    // The certificate's host path. A client certificate's encrypted key follows it in the metadata.
    std::string path;
};
constexpr uint32_t kServerCa = 1, kClientCert = 2;
// The entries the store lets titles export. Client certificate 8 is the WOOD one that "is not
// exported" by the metadata's comment, and differs from the exportable 6 only in this bit.
constexpr uint32_t kExportable = 0x2;

// The store's entries by id, from certstore_metadata.txt: one line per entry,
// "id = 100; type = 1; ...; properties = 0x2; ...; paths = scerts/X.der; pid= -4; groups= 1;". Type 1 is
// a server CA and type 2 a client certificate with its key; groups is the mask
// NSSLAddServerPKIGroups selects with.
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
            if (fields["id"].empty() || fields["paths"].empty()) continue;
            StoredCert entry{(uint32_t)strtoul(fields["type"].c_str(), nullptr, 0),
                             (uint32_t)strtoul(fields["properties"].c_str(), nullptr, 0),
                             (uint32_t)strtoul(fields["groups"].c_str(), nullptr, 0)};
            std::string first = fields["paths"].substr(0, fields["paths"].find(','));
            NandPath resolved = nand().resolve(view, content + first, NandIntent::Read);
            if (resolved.status != NandStatus::Ok) continue;
            entry.path = resolved.host;
            found[strtoul(fields["id"].c_str(), nullptr, 10)] = std::move(entry);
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

// A certificate or key that a title passes, copied so that it cannot change while OpenSSL parses it.
// Empty when it is larger than any real one.
std::vector<uint8_t> copy_der(const ios::Buffer &buffer) {
    constexpr uint32_t kMaxSize = 0x100000;
    if (buffer.len > kMaxSize) return {};
    const uint8_t *data = host(buffer.addr);
    return {data, data + buffer.len};
}

const StoredCert *stored_cert(uint32_t id, uint32_t type) {
    auto found = stored_certs().find(id);
    return found == stored_certs().end() || found->second.type != type ? nullptr : &found->second;
}

X509 *load_stored(const StoredCert &stored) {
    std::ifstream file(stored.path, std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return data.empty() ? nullptr : parse_cert(data.data(), data.size());
}

// Takes the certificate; empty for none.
std::vector<uint8_t> der_of(X509 *cert) {
    std::vector<uint8_t> der;
    int size = cert ? i2d_X509(cert, nullptr) : 0;
    if (size > 0) {
        der.resize(size);
        uint8_t *cursor = der.data();
        i2d_X509(cert, &cursor);
    }
    X509_free(cert);
    return der;
}

// The key a client certificate export answers. The store's keys are encrypted with a key of NSEC's,
// so the export pairs the store's certificate with an RSA key made for the run. A server that asks
// for that certificate refuses the connection, as with NSSLSetClientPKI.
EVP_PKEY *stand_in_key() {
    static EVP_PKEY *key = EVP_RSA_gen(2048);
    return key;
}

// The stand-in key in PKCS #1 DER, the key type 0 nsysnet accepts.
const std::vector<uint8_t> &stand_in_key_der() {
    static const std::vector<uint8_t> der = [] {
        std::vector<uint8_t> bytes;
        if (!stand_in_key()) return bytes;
        int size = i2d_PrivateKey(stand_in_key(), nullptr);
        if (size > 0) {
            bytes.resize(size);
            uint8_t *cursor = bytes.data();
            i2d_PrivateKey(stand_in_key(), &cursor);
        }
        return bytes;
    }();
    return der;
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
    bool stand_in_reported = false;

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
                     error == SSL_ERROR_SYSCALL ? "I/O error"
                     : code                     ? ERR_reason_error_string(code)
                                                : "TLS error",
                     verify != X509_V_OK ? ", certificate: " : "",
                     verify != X509_V_OK ? X509_verify_cert_error_string(verify) : "");
        }
        ERR_clear_error();
        return error == SSL_ERROR_SYSCALL ? kIoError : failure;
    }

    int32_t create_context(Session &session) {
#ifndef _WIN32
        // OpenSSL writes with write(), which would end the process on a connection the server closed.
        std::signal(SIGPIPE, SIG_IGN);
#endif
        SSL_CTX *context = SSL_CTX_new(TLS_client_method());
        if (!context) return kOutOfMemory;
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
        const StoredCert *stored = stored_cert(id, kServerCa);
        if (!stored) return kInvalidCertId;
        return add_cert(found, load_stored(*stored)) ? kOk : kInvalidCert;
    }

    // Adds the store's certificates of the groups ({context, groups}); the answer gets the counts of
    // those that loaded and those that did not at 8 and 0xC.
    int32_t add_server_pki_groups(Session &session, uint32_t in, uint32_t out) {
        SSL_CTX *found = context(session, ld32(in));
        if (!found) return kInvalidContext;
        uint32_t groups = ld32(in + 4), valid = 0, invalid = 0;
        for (const auto &[id, stored] : stored_certs()) {
            if (stored.type != kServerCa || !(stored.groups & groups)) continue;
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
        std::string host_name =
            guest_text(host<char>(request.in[0].addr), std::min<size_t>(request.in[0].len, kMaxHostName));
        SSL *ssl = SSL_new(found);
        if (!ssl || !SSL_set_fd(ssl, socket->fd)) {
            SSL_free(ssl);
            return kOutOfMemory;
        }
        SSL_set_connect_state(ssl);
        const bool verify = options && verify_servers();
        SSL_set_verify(ssl, verify ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, nullptr);
        X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
        if (verify && !(options & 4)) X509_VERIFY_PARAM_set_flags(param, X509_V_FLAG_NO_CHECK_TIME);
        if (verify && (options & 2) && host_name.empty())
            log_line("nssl: a connection without a server name cannot check the certificate name");
        if (!host_name.empty()) {
            in_addr address;
            bool literal = inet_pton(AF_INET, host_name.c_str(), &address) == 1;
            if (!literal) SSL_set_tlsext_host_name(ssl, host_name.c_str());
            if (verify && (options & 2)) {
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
        const uint32_t chunk = std::min<uint32_t>(buffer.len, 256u << 10);
        uint8_t *stage = platform::staged_read_buffer(chunk);
        int result = SSL_read(found->ssl, stage, (int)chunk);
        if (result <= 0) {
            if (result < 0 && errno == EFAULT) platform::note_staged_read_efault();
            return ssl_error(*found, result, kLibError);
        }
        std::memcpy(host(buffer.addr), stage, (size_t)result);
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

    // The peer's certificate in DER, or empty.
    static std::vector<uint8_t> peer_cert(Connection &connection) {
        return der_of(SSL_get1_peer_certificate(connection.ssl));
    }

    // NSSLSetClientPKIExternal (nsysnet 0x0200B3FC): the certificate and its key in DER, then {context,
    // certificate type, key type}; nsysnet itself refuses types other than 0.
    int32_t set_client_pki_external(Session &session, const ios::Ioctlv &request) {
        if (request.in.size() < 3 || request.in[2].len < 0xC) return kInvalidArg;
        SSL_CTX *found = context(session, ld32(request.in[2].addr));
        if (!found) return kInvalidContext;
        const std::vector<uint8_t> cert_data = copy_der(request.in[0]), key_data = copy_der(request.in[1]);
        if (key_data == stand_in_key_der()) {
            if (!stand_in_reported)
                log_line("nssl: a client certificate with the exported stand-in key is not sent to servers");
            stand_in_reported = true;
            return kOk;
        }
        X509 *cert = parse_cert(cert_data.data(), cert_data.size());
        if (!cert) return kInvalidCert;
        const uint8_t *cursor = key_data.data();
        EVP_PKEY *key = d2i_AutoPrivateKey(nullptr, &cursor, (long)key_data.size());
        int32_t result = !key                                        ? kInvalidPrivateKey
                         : SSL_CTX_use_certificate(found, cert) != 1 ? kInvalidCert
                         : SSL_CTX_use_PrivateKey(found, key) != 1   ? kInvalidPrivateKey
                                                                     : kOk;
        X509_free(cert);
        EVP_PKEY_free(key);
        ERR_clear_error();
        return result;
    }

    // NSSLExportInternalServerCertificate and NSSLExportInternalClientCertificate (nsysnet 0x0200C814,
    // 0x0200C988): {id}, then a buffer for the certificate, for a client certificate one for its key, and
    // the answer {type, size} for each. A buffer of size 0 asks for the sizes. Type 0 is DER, the only
    // one nsysnet accepts back.
    int32_t export_cert(const ios::Ioctlv &request, uint32_t type) {
        size_t buffers = type == kClientCert ? 2 : 1;
        if (request.in.empty() || request.in[0].len < 4 || request.out.size() < buffers + 1 ||
            request.out[buffers].len < 8 * buffers)
            return kInvalidArg;
        const StoredCert *stored = stored_cert(ld32(request.in[0].addr), type);
        if (!stored) return kInvalidCertId;
        if (!(stored->properties & kExportable)) return kCertNotExportable;
        std::vector<uint8_t> cert = der_of(load_stored(*stored));
        if (cert.empty()) return kCertReadError;
        std::vector<const std::vector<uint8_t> *> parts{&cert};
        if (type == kClientCert) {
            if (stand_in_key_der().empty()) return kPrivateKeyReadError;
            parts.push_back(&stand_in_key_der());
        }
        for (size_t i = 0; i < parts.size(); i++) {
            const ios::Buffer &buffer = request.out[i];
            if (buffer.len && buffer.len < parts[i]->size()) return kInsufficientSize;
        }
        uint32_t answer = request.out[buffers].addr;
        for (size_t i = 0; i < parts.size(); i++) {
            const ios::Buffer &buffer = request.out[i];
            if (buffer.len) memcpy(host(buffer.addr), parts[i]->data(), parts[i]->size());
            st32(answer + i * 8, 0);
            st32(answer + i * 8 + 4, parts[i]->size());
        }
        return kOk;
    }

    int32_t command(Session &session, const ios::Ioctl &request) {
        uint32_t in = request.in.addr, out = request.out.len ? request.out.addr : in;
        auto needs = [&](uint32_t size) { return request.in.len >= size; };
        // Whether the block the answer goes to holds `size` bytes of it.
        auto answers = [&](uint32_t size) { return !request.out.len || request.out.len >= size; };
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
            if (!needs(8) || !answers(8)) return kInvalidArg;
            Connection *found = connection(session, ld32(in));
            if (!found) return kInvalidConnection;
            st32(out + 4, SSL_pending(found->ssl));
            return kOk;
        }
        case kGetPeerCertSize: {
            if (!needs(8) || !answers(8)) return kInvalidArg;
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
            const std::vector<uint8_t> cert = copy_der(request.in[0]);
            return add_cert(found, parse_cert(cert.data(), cert.size())) ? kOk : kInvalidCert;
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
        case kSetClientPkiExternal: return set_client_pki_external(session, request);
        case kExportServerCert: return export_cert(request, kServerCa);
        case kExportClientCert: return export_cert(request, kClientCert);
        case kGetCipherInfo: report("command", request.cmd); return kNoCipher;
        }
        report("command", request.cmd);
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
        return command(found->second, request);
    }

    int32_t ioctlv(int32_t fd, const ios::Ioctlv &request) override {
        auto found = sessions.find(fd);
        if (found == sessions.end()) return ios::kInvalid;
        return vector_command(found->second, request);
    }
};

const ios::Registration g_nssl("/dev/nsec/nssl", std::make_unique<Nssl>());

} // namespace
