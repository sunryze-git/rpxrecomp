// /dev/crypto, the CRYPTO process's IOSC service, for the IOSU processes. It has the commands the
// recompiled processes send, in the formats of CRYPTO's handlers (dispatched at 0x040059b4 and
// 0x0400627c), with OpenSSL for the algorithms. Command names are this file's.
//
// Keys are stand-ins: CRYPTO derives its built-in keys from console data as it starts (0x04004db0).
// The only one in use is key 0x19, with which ACP generates random numbers.
#include "arm.h"
#include "ios.h"
#include "iosu.h"
#include "runtime.h"
#include <cstdlib>
#include <cstring>
#include <map>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <set>
#include <vector>

namespace {

enum Command : uint32_t {
    kCreateObject = 0x01,
    kDeleteObject = 0x02,
    kGetData = 0x09,
    kGenerateHash = 0x0C,
    kVerifySignature = 0x0F,
    kImportCertificate = 0x11,
    kGetKeyClass = 0x1C,
    kEncrypt = 0x20,
};

// IOSC errors, in the order of the MCP_IOSC_ERROR_* names in ACP (0xe0117dd0) from -2000.
constexpr int32_t kInvalid = -2002, kNoExists = -2004, kInvalidObjectType = -2005, kInvalidFormat = -2008,
                  kFailCheckValue = -2011, kFailInternal = -2012, kFailAlloc = -2013, kInvalidSize = -2014;
constexpr uint32_t kBlockSize = 16;

// The console's key class as CRYPTO reads it from OTP word 0x20 (0x040064f4): 0 unprogrammed,
// 1 development, 2 production. This runtime is a retail console.
constexpr uint32_t kProduction = 2;

struct Key {
    uint32_t handle;
    uint8_t bytes[16];
};
const Key kKeys[] = {
    {0x19, {'r', 'e', 'c', 'o', 'm', 'p', ' ', 's', 't', 'a', 'n', 'd', '-', 'i', 'n', 0}},
};

const Key *find_key(uint32_t handle) {
    for (const Key &key : kKeys)
        if (key.handle == handle) return &key;
    static std::set<uint32_t> reported;
    if (reported.insert(handle).second) log_line("crypto: key %#x is not implemented", handle);
    return nullptr;
}

// ioctlv 0x20, 3 in and 1 out: in {key handle, mode} (16 bytes), the IV (16 bytes), the input; out
// the output. Modes are ECB (0), CBC (1) and CTR (2) with a 128-bit big-endian counter (0x040009cc,
// 0x0400084c). The IV vector gets the state that continues the stream: the last block for CBC, the
// next counter for CTR (0x040039c0).
int32_t encrypt(const ios::Ioctlv &request) {
    if (request.in.size() != 3 || request.out.size() != 1) return kFailInternal;
    const ios::Buffer &block = request.in[0], &iv = request.in[1], &input = request.in[2], &output = request.out[0];
    if (!block.addr || block.len != 0x10 || !iv.addr || iv.len != kBlockSize || !input.addr || !output.addr)
        return kFailInternal;
    uint32_t mode = ld32(block.addr + 4);
    if (mode > 2 || input.len % kBlockSize || output.len < input.len) return kFailInternal;
    const Key *key = find_key(ld32(block.addr));
    if (!key) return kNoExists;
    if (input.len == 0) return ios::kOk;

    uint8_t state[kBlockSize];
    memcpy(state, MEM(iv.addr), kBlockSize);
    static EVP_CIPHER_CTX *cipher = EVP_CIPHER_CTX_new();
    const EVP_CIPHER *algo = mode == 0 ? EVP_aes_128_ecb() : mode == 1 ? EVP_aes_128_cbc() : EVP_aes_128_ctr();
    EVP_EncryptInit_ex(cipher, algo, nullptr, key->bytes, mode == 0 ? nullptr : state);
    EVP_CIPHER_CTX_set_padding(cipher, 0);

    const uint8_t *in_ptr = MEM(input.addr);
    uint8_t *out_ptr = MEM(output.addr);
    std::vector<uint8_t> scratch;
    // Exact in-place (in == out) and disjoint buffers are directly supported by OpenSSL.
    if (input.addr != output.addr &&
        (uint64_t)input.addr < (uint64_t)output.addr + input.len &&
        (uint64_t)output.addr < (uint64_t)input.addr + input.len) {
        scratch.resize(input.len);
        out_ptr = scratch.data();
    }

    uint32_t offset = 0;
    while (offset < input.len) {
        int chunk = (int)std::min<uint32_t>(input.len - offset, 1u << 30);
        int out_len = 0;
        EVP_EncryptUpdate(cipher, out_ptr + offset, &out_len, in_ptr + offset, chunk);
        offset += (uint32_t)chunk;
    }
    if (!scratch.empty()) memcpy(MEM(output.addr), scratch.data(), input.len);

    if (mode == 1) {
        memcpy(MEM(iv.addr), MEM(output.addr + input.len - kBlockSize), kBlockSize);
    } else if (mode == 2) {
        uint64_t hi = 0, lo = 0;
        for (int i = 0; i < 8; i++) hi = (hi << 8) | state[i];
        for (int i = 8; i < 16; i++) lo = (lo << 8) | state[i];
        uint64_t blocks = input.len / kBlockSize;
        uint64_t new_lo = lo + blocks;
        if (new_lo < lo) hi++;
        for (int i = 7; i >= 0; i--) {
            state[i] = (uint8_t)hi;
            hi >>= 8;
        }
        for (int i = 15; i >= 8; i--) {
            state[i] = (uint8_t)new_lo;
            new_lo >>= 8;
        }
        memcpy(MEM(iv.addr), state, kBlockSize);
    }
    return ios::kOk;
}

// Hashes in progress, by the address of the context buffer the client keeps for each.
std::map<uint32_t, EVP_MD_CTX *> g_hashes;

// ioctlv 0xc, 3 in and 1 out: in {.., flags at +0xc} (16 bytes), the context, the data; out the
// hash. The flags' low byte is the part (0 first, 2 last, else a middle one) and the next byte the
// algorithm (0 SHA-1, 1 SHA-256) (0x04009d34). The last part writes the hash.
int32_t generate_hash(const ios::Ioctlv &request) {
    if (request.in.size() != 3 || request.out.size() != 1 || request.in[0].len != 0x10) return kFailInternal;
    const ios::Buffer &context = request.in[1], &data = request.in[2], &hash = request.out[0];
    uint32_t flags = ld32(request.in[0].addr + 0xC), part = flags & 0xFF;
    const EVP_MD *algorithm = (flags & 0xFF00) == 0 ? EVP_sha1() : (flags & 0xFF00) == 0x100 ? EVP_sha256() : nullptr;
    if (context.len != 0x70) return kInvalidSize;
    if (!algorithm || (part == 2 && !hash.addr)) return kInvalid;
    // A later part finishes the hash the first part began, whatever algorithm its own flags name.
    auto running = g_hashes.find(context.addr);
    const EVP_MD *finishing = part != 0 && running != g_hashes.end() ? EVP_MD_CTX_get0_md(running->second) : algorithm;
    if (part == 2 && hash.len < (uint32_t)EVP_MD_get_size(finishing)) return kInvalidSize;

    EVP_MD_CTX *&state = g_hashes[context.addr];
    if (part == 0 || !state) {
        if (!state) state = EVP_MD_CTX_new();
        EVP_DigestInit_ex(state, algorithm, nullptr);
    }
    if (data.len) EVP_DigestUpdate(state, MEM(data.addr), data.len);
    if (part == 2) {
        EVP_DigestFinal_ex(state, MEM(hash.addr), nullptr);
        EVP_MD_CTX_free(state);
        g_hashes.erase(context.addr);
    }
    return ios::kOk;
}

// The answer for a command CRYPTO does not take in that form (0x04005b2c).
constexpr int32_t kUnknownCommand = -29;

int32_t not_implemented(const char *kind, uint32_t cmd) {
    static std::set<uint32_t> reported;
    if (reported.insert(cmd).second) log_line("crypto: %s 0x%x is not implemented", kind, cmd);
    return kUnknownCommand;
}

// Object types, and the subtypes of keys.
enum : uint32_t { kSecretKey = 0, kPublicKey = 1 };
enum : uint32_t { kRsa2048 = 2, kRsa4096 = 3, kEcc233 = 4 };

struct PkeyPtr {
    EVP_PKEY *ptr = nullptr;
    PkeyPtr() = default;
    ~PkeyPtr() { EVP_PKEY_free(ptr); }
    PkeyPtr(const PkeyPtr &) = delete;
    PkeyPtr &operator=(const PkeyPtr &) = delete;
    PkeyPtr(PkeyPtr &&other) noexcept : ptr(other.ptr) { other.ptr = nullptr; }
    PkeyPtr &operator=(PkeyPtr &&other) noexcept {
        if (this != &other) {
            EVP_PKEY_free(ptr);
            ptr = other.ptr;
            other.ptr = nullptr;
        }
        return *this;
    }
    void reset(EVP_PKEY *next = nullptr) {
        EVP_PKEY_free(ptr);
        ptr = next;
    }
};

// An RSA key's exponent is up to four bytes, its length without the zero bytes that end them (0x040099bc).
struct Object {
    uint32_t type = 0, subtype = 0;
    std::vector<uint8_t> key, exponent;
    mutable PkeyPtr pkey;
    bool title_signer = false;
};

// Objects clients create, with the handles CRYPTO gives them, from 0x41 (0x0400bfd8).
std::map<uint32_t, Object> g_objects;
constexpr uint32_t kFirstObject = 0x41, kObjectEnd = 0x80;

// The root key, an RSA-4096 public key with a handle of its own (0x04009a3c). CRYPTO keeps the one for
// its key class in its read-only data (0x0400f94c, 0x0400f974), which the IOSU bundle carries; these are
// the production ones.
constexpr uint32_t kRootHandle = 0x0FFFFFFF, kRootModulus = 0x04020F2B, kRootExponent = 0x04020F23;
constexpr uint32_t kRsa4096Size = 0x200, kExponentSize = 4;

const Object *find_object(uint32_t handle) {
    if (handle == kRootHandle) {
        static const Object root{kPublicKey, kRsa4096,
                                 std::vector<uint8_t>(IMEM(kRootModulus), IMEM(kRootModulus) + kRsa4096Size),
                                 std::vector<uint8_t>(IMEM(kRootExponent), IMEM(kRootExponent) + kExponentSize)};
        return &root;
    }
    auto it = g_objects.find(handle);
    return it == g_objects.end() ? nullptr : &it->second;
}

// The size of an object of each type and subtype (0x04009828): secret keys (type 0), public keys (1),
// key pairs (2) and data (3).
int32_t object_size(uint32_t type, uint32_t subtype) {
    switch (type << 4 | subtype) {
    case 0x00: return 0x10; // AES-128
    case 0x01: return 0x14; // HMAC
    case 0x04: return 0x1E; // ECC-233 private key
    case 0x07: return 0x40;
    case 0x12: return 0x100; // RSA-2048
    case 0x13: return 0x200; // RSA-4096
    case 0x14: return 0x3C;  // ECC-233 public key
    case 0x24: return 0x5A;
    case 0x35:
    case 0x36: return 0;
    }
    return -1;
}

// ioctl 1: in {type, subtype} (16 bytes), out the handle (0x04007d1c).
int32_t create_object(const ios::Ioctl &request) {
    if (!request.in.addr || request.in.len != 0x10 || !request.out.addr || request.out.len != 4)
        return kFailInternal;
    uint32_t type = ld32(request.in.addr) & 0xFF, subtype = ld32(request.in.addr + 4) & 0xFF;
    int32_t size = object_size(type, subtype);
    if (size < 0) return kInvalidObjectType;
    uint32_t handle = kFirstObject;
    while (handle < kObjectEnd && g_objects.count(handle)) handle++;
    if (handle == kObjectEnd) return kFailAlloc;
    g_objects[handle] = {type, subtype, std::vector<uint8_t>(size)};
    st32(request.out.addr, handle);
    return ios::kOk;
}

// ioctl 2: in the handle (0x04007c44).
int32_t delete_object(const ios::Ioctl &request) {
    if (!request.in.addr || request.in.len != 4 || request.out.addr || request.out.len) return kFailInternal;
    return g_objects.erase(ld32(request.in.addr)) ? ios::kOk : kNoExists;
}

// The device ID, the data object CRYPTO has at handle 1 from console data.
constexpr uint32_t kDeviceIdHandle = 1;

// ioctlv 9, 1 in and 1 out: a data object's handle in, its four bytes out (0x04006c64, 0x0400a058).
int32_t get_data(const ios::Ioctlv &request) {
    if (request.in.size() != 1 || request.out.size() != 1 || !request.in[0].addr || request.in[0].len != 4 ||
        !request.out[0].addr || request.out[0].len != 4)
        return kFailInternal;
    if (ld32(request.in[0].addr) != kDeviceIdHandle) return kInvalidObjectType;
    st32(request.out[0].addr, ios::device_id());
    return ios::kOk;
}

// PKCS #1 v1.5 with the hash's DigestInfo, as CRYPTO checks it (0x0400c55c).
EVP_PKEY *rsa_pkey(const Object &key) {
    if (key.pkey.ptr) return key.pkey.ptr;
    size_t exponent_size = key.exponent.size();
    while (exponent_size && !key.exponent[exponent_size - 1]) exponent_size--;
    BIGNUM *modulus = BN_bin2bn(key.key.data(), (int)key.key.size(), nullptr),
           *exponent = BN_bin2bn(key.exponent.data(), (int)exponent_size, nullptr);
    OSSL_PARAM_BLD *build = OSSL_PARAM_BLD_new();
    OSSL_PARAM_BLD_push_BN(build, OSSL_PKEY_PARAM_RSA_N, modulus);
    OSSL_PARAM_BLD_push_BN(build, OSSL_PKEY_PARAM_RSA_E, exponent);
    OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(build);
    EVP_PKEY_CTX *context = EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr);
    EVP_PKEY *public_key = nullptr;
    if (EVP_PKEY_fromdata_init(context) == 1 &&
        EVP_PKEY_fromdata(context, &public_key, EVP_PKEY_PUBLIC_KEY, params) == 1) {
        key.pkey.reset(public_key);
    } else {
        EVP_PKEY_free(public_key);
    }
    EVP_PKEY_CTX_free(context);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(build);
    BN_free(exponent);
    BN_free(modulus);
    return key.pkey.ptr;
}

int rsa_verify(const Object &key, const uint8_t *hash, uint32_t hash_size, const uint8_t *signature) {
    EVP_PKEY *public_key = rsa_pkey(key);
    if (!public_key) return -1;
    EVP_PKEY_CTX *verify = EVP_PKEY_CTX_new(public_key, nullptr);
    int result = -1;
    const EVP_MD *md = hash_size == SHA_DIGEST_LENGTH ? EVP_sha1() : EVP_sha256();
    if (verify && EVP_PKEY_verify_init(verify) == 1 && EVP_PKEY_CTX_set_rsa_padding(verify, RSA_PKCS1_PADDING) == 1 &&
        EVP_PKEY_CTX_set_signature_md(verify, md) == 1)
        result = EVP_PKEY_verify(verify, signature, key.key.size(), hash, hash_size);
    EVP_PKEY_CTX_free(verify);
    return result;
}

// Checks a signature over a SHA-1 or SHA-256 hash with a public key (0x0400a0c8).
int32_t verify(const uint8_t *hash, uint32_t hash_size, uint32_t handle, const uint8_t *signature,
               uint32_t signature_size, bool mcp_signature = false) {
    if (hash_size != SHA_DIGEST_LENGTH && hash_size != SHA256_DIGEST_LENGTH) return kInvalidSize;
    const Object *key = find_object(handle);
    if (!key || key->type != kPublicKey) return kInvalidObjectType;
    if (signature_size != key->key.size()) return kInvalidSize;
    if (key->subtype != kRsa2048 && key->subtype != kRsa4096) {
        static bool reported;
        if (!reported) log_line("crypto: ECC signatures are not implemented");
        reported = true;
        return kFailInternal;
    }
    int result = rsa_verify(*key, hash, hash_size, signature);
    if (result == 1) return ios::kOk;
    // Mocha overrides MCP's IOSC_VerifyPubkeySign (0x05052c44). Limit it to ES title signers.
    if (result == 0 && mcp_signature && key->title_signer) {
        const char *setting = getenv("RECOMP_ALLOW_FAKESIGNED");
        if (!setting || strcmp(setting, "0") != 0) return ios::kOk;
    }
    return kFailCheckValue;
}

// ioctlv 0xf, 3 in: the key's handle, the hash and the signature (0x04008618).
int32_t verify_signature(const ios::Ioctlv &request) {
    if (request.in.size() != 3 || !request.out.empty() || !request.in[0].addr || request.in[0].len != 4) return kFailInternal;
    const ios::Buffer &hash = request.in[1], &signature = request.in[2];
    if (!hash.addr || !hash.len || !signature.addr || !signature.len) return kFailInternal;
    return verify(MEM(hash.addr), hash.len, ld32(request.in[0].addr), MEM(signature.addr), signature.len,
                  request.iosu_pid == iosu::kMcpPid);
}

// A certificate is a signature block, then the signed part: issuer[0x40], key type, name[0x40], an ID
// and the key. The signature type (from 0x10000) sets the block, and CRYPTO takes some key types under
// each (0x0400b200).
struct Signature {
    uint32_t subtype, size, block;
    uint32_t keys; // the key types it signs, by bit
};
const Signature kSignatures[] = {
    {kRsa4096, 0x200, 0x240, 1 << 1},
    {kRsa2048, 0x100, 0x140, 1 << 1 | 1 << 2},
    {kEcc233, 0x3C, 0x80, 1 << 2},
};
// Key types 0, 1 and 2, with the subtype of the object that takes them, their size, and the size of the
// signed part.
struct CertificateKey {
    uint32_t subtype, size, body;
};
const CertificateKey kCertificateKeys[] = {
    {kRsa4096, 0x200, 0x2C0},
    {kRsa2048, 0x100, 0x1C0},
    {kEcc233, 0x3C, 0x100},
};
constexpr uint32_t kCertificateKey = 0x88, kMaxCertificate = 0x400;

// ioctlv 0x11, 2 in: {signer's handle, handle} (16 bytes) and the certificate. The signer's key checks
// the certificate's signature, and the certificate's key goes into the object, whose subtype must be
// the key's (0x04008240, 0x0400b18c).
int32_t import_certificate(const ios::Ioctlv &request) {
    if (request.in.size() != 2 || !request.out.empty()) return kFailInternal;
    const ios::Buffer &handles = request.in[0], &certificate = request.in[1];
    if (!handles.addr || handles.len != 0x10 || !certificate.addr || !certificate.len || certificate.len > kMaxCertificate)
        return kFailInternal;
    uint32_t signer = ld32(handles.addr);
    auto target = g_objects.find(ld32(handles.addr + 4));
    const Object *signer_key = find_object(signer);
    if (!signer_key || signer_key->type != kPublicKey || target == g_objects.end() || target->second.type != kPublicKey)
        return kInvalidObjectType;

    // The signature type, and SHA-256 from 0x10003.
    if (certificate.len < 4) return kInvalidSize;
    uint32_t type = ld32(certificate.addr) - 0x10000;
    if (type > 5) return kInvalidFormat;
    const Signature &signature = kSignatures[type % 3];
    const EVP_MD *algorithm = type < 3 ? EVP_sha1() : EVP_sha256();
    if (certificate.len < signature.block + 0x44) return kInvalidSize;
    uint32_t key_type = ld32(certificate.addr + signature.block + 0x40);
    if (key_type > 2 || !(signature.keys >> key_type & 1)) return kInvalidFormat;
    const CertificateKey &key = kCertificateKeys[key_type];
    if (signature.block + key.body > certificate.len) return kInvalidSize;

    const uint8_t *bytes = MEM(certificate.addr);
    uint8_t hash[SHA256_DIGEST_LENGTH];
    unsigned hash_size;
    EVP_Digest(bytes + signature.block, key.body, hash, &hash_size, algorithm, nullptr);
    int32_t result = verify(hash, hash_size, signer, bytes + 4, signature.size);
    if (result != ios::kOk) return result;
    if (target->second.subtype != key.subtype) return kInvalidObjectType;

    const uint8_t *key_bytes = bytes + signature.block + kCertificateKey;
    target->second.key.assign(key_bytes, key_bytes + key.size);
    if (key.subtype == kEcc233) target->second.exponent.clear();
    else target->second.exponent.assign(key_bytes + key.size, key_bytes + key.size + kExponentSize);
    target->second.pkey.reset();
    // ES VerifyContainer (0x0504cc18) checks these two bytes for tickets (type 1, XS)
    // and TMDs (type 0, CP or SP). Type 2 requires MS.
    const uint8_t *name = bytes + signature.block + 0x44;
    target->second.title_signer = !memcmp(name, "XS", 2) || !memcmp(name, "CP", 2) || !memcmp(name, "SP", 2);
    return ios::kOk;
}

class Crypto : public ios::Device {
public:
    int32_t ioctl(int32_t, const ios::Ioctl &request) override {
        if (request.cmd == kCreateObject) return create_object(request);
        if (request.cmd == kDeleteObject) return delete_object(request);
        if (request.cmd != kGetKeyClass) return not_implemented("ioctl", request.cmd);
        // No input and four bytes out (0x0400664c).
        if (request.in.addr || request.in.len || !request.out.addr || request.out.len != 4) return kFailInternal;
        st32(request.out.addr, kProduction);
        return ios::kOk;
    }
    int32_t ioctlv(int32_t, const ios::Ioctlv &request) override {
        switch (request.cmd) {
        case kGetData: return get_data(request);
        case kGenerateHash: return generate_hash(request);
        case kVerifySignature: return verify_signature(request);
        case kImportCertificate: return import_certificate(request);
        case kEncrypt: return encrypt(request);
        }
        return not_implemented("ioctlv", request.cmd);
    }
};

const ios::Registration g_crypto("/dev/crypto", std::make_unique<Crypto>());

} // namespace
