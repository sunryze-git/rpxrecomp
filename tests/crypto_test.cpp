// Host test of /dev/crypto (ios_crypto.cpp): the key class, AES chaining across calls, hashes in
// parts, objects, the device ID and certificates under a root key of the test's own, on guest and
// IOSU memory of its own.
#include "arm.h"
#include "ios.h"
#include "iosu.h"
#include "runtime.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <sys/mman.h>

// The parts of the runtime that ios_crypto.cpp uses.
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *caller) {
    fprintf(stderr, "%s has no guest process\n", caller);
    abort();
}
void log_line(const char *, ...) {}
namespace {
std::unique_ptr<ios::Device> g_crypto;
}
void ios::register_device(const char *, std::unique_ptr<Device> device) { g_crypto = std::move(device); }
uint32_t ios::device_id() { return 0x41234567; }

namespace {

int g_failures;
#define CHECK(condition)                                                                                         \
    do {                                                                                                         \
        if (!(condition)) {                                                                                      \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                     \
            g_failures++;                                                                                        \
        }                                                                                                        \
    } while (0)

constexpr uint32_t kBlock = 0x1000, kIv = 0x1100, kInput = 0x1200, kOutput = 0x1400, kContext = 0x1600,
                   kHash = 0x1700, kSignature = 0x1800, kCertificate = 0x2000;
constexpr uint32_t kKey = 0x19;

void fill(uint32_t address, const void *bytes, uint32_t size) { memcpy(MEM(address), bytes, size); }
bool equal(uint32_t address, const void *bytes, uint32_t size) { return memcmp(MEM(address), bytes, size) == 0; }

int32_t encrypt(uint32_t key, uint32_t mode, uint32_t input, uint32_t output, uint32_t size) {
    st32(kBlock, key);
    st32(kBlock + 4, mode);
    return g_crypto->ioctlv(0, {0x20, {{kBlock, 0x10}, {kIv, 16}, {input, size}}, {{output, size}}});
}

int32_t hash(uint32_t flags, const char *data, uint32_t hash_size) {
    st32(kBlock + 0xC, flags);
    uint32_t size = (uint32_t)strlen(data);
    fill(kInput, data, size);
    return g_crypto->ioctlv(0, {0xC, {{kBlock, 0x10}, {kContext, 0x70}, {kInput, size}}, {{kHash, hash_size}}});
}

void test_key_class() {
    CHECK(g_crypto->ioctl(0, {0x1C, {}, {kOutput, 4}}) == 0);
    CHECK(ld32(kOutput) == 2);
    CHECK(g_crypto->ioctl(0, {0x1C, {}, {kOutput, 8}}) == -2012);
}

void test_cbc() {
    uint8_t plain[32], iv[16], first[16], second[16], both[32];
    for (int i = 0; i < 32; i++) plain[i] = (uint8_t)(i * 7);
    for (int i = 0; i < 16; i++) iv[i] = (uint8_t)(0xA0 + i);

    // CBC by hand from ECB blocks: C1 = E(P1 ^ IV), C2 = E(P2 ^ C1).
    uint8_t block[16];
    for (int i = 0; i < 16; i++) block[i] = plain[i] ^ iv[i];
    fill(kInput, block, 16);
    CHECK(encrypt(kKey, 0, kInput, kOutput, 16) == 0);
    memcpy(first, MEM(kOutput), 16);
    for (int i = 0; i < 16; i++) block[i] = plain[16 + i] ^ first[i];
    fill(kInput, block, 16);
    CHECK(encrypt(kKey, 0, kInput, kOutput, 16) == 0);
    memcpy(second, MEM(kOutput), 16);

    fill(kIv, iv, 16);
    fill(kInput, plain, 32);
    CHECK(encrypt(kKey, 1, kInput, kOutput, 32) == 0);
    memcpy(both, MEM(kOutput), 32);
    CHECK(memcmp(both, first, 16) == 0 && memcmp(both + 16, second, 16) == 0);
    CHECK(equal(kIv, second, 16));

    // Two calls continue the chain through the IV vector.
    fill(kIv, iv, 16);
    CHECK(encrypt(kKey, 1, kInput, kOutput, 16) == 0);
    CHECK(encrypt(kKey, 1, kInput + 16, kOutput + 16, 16) == 0);
    CHECK(equal(kOutput, both, 32));
}

void test_ctr() {
    // The counter carries across all 128 bits, big-endian.
    const uint8_t start[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t next[16] = {0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t plain[32], keystream[16];
    for (int i = 0; i < 32; i++) plain[i] = (uint8_t)(0x30 + i);

    fill(kInput, start, 16);
    CHECK(encrypt(kKey, 0, kInput, kOutput, 16) == 0);
    memcpy(keystream, MEM(kOutput), 16);

    fill(kIv, start, 16);
    fill(kInput, plain, 32);
    CHECK(encrypt(kKey, 2, kInput, kOutput, 16) == 0);
    for (int i = 0; i < 16; i++) CHECK(*MEM(kOutput + i) == (plain[i] ^ keystream[i]));
    CHECK(equal(kIv, next, 16));

    // Encrypting again from the same counter gives the input back.
    fill(kIv, start, 16);
    CHECK(encrypt(kKey, 2, kInput, kOutput, 32) == 0);
    fill(kIv, start, 16);
    CHECK(encrypt(kKey, 2, kOutput, kOutput, 32) == 0);
    CHECK(equal(kOutput, plain, 32));

    CHECK(encrypt(0x7F, 2, kInput, kOutput, 16) == -2004);
    CHECK(encrypt(kKey, 2, kInput, kOutput, 15) == -2012);
}

void test_hash() {
    const uint8_t sha1[20] = {0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
                              0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
    const uint8_t sha256[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    // "abc" in a first, a middle and a last part.
    CHECK(hash(0x000, "a", 0) == 0);
    CHECK(hash(0x001, "b", 0) == 0);
    CHECK(hash(0x002, "c", 20) == 0);
    CHECK(equal(kHash, sha1, 20));

    CHECK(hash(0x100, "ab", 0) == 0);
    CHECK(hash(0x102, "c", 32) == 0);
    CHECK(equal(kHash, sha256, 32));

    CHECK(hash(0x102, "abc", 20) == -2014);
    CHECK(hash(0x202, "abc", 32) == -2002);

    // A last part that names SHA-1 cannot finish a SHA-256 hash into 20 bytes.
    memset(MEM(kHash), 0xAA, 0x20);
    CHECK(hash(0x100, "ab", 0) == 0);
    CHECK(hash(0x002, "c", 20) == -2014);
    for (uint32_t i = 0; i < 0x20; i++) CHECK(*MEM(kHash + i) == 0xAA);
}

int32_t create(uint32_t type, uint32_t subtype) {
    st32(kBlock, type);
    st32(kBlock + 4, subtype);
    return g_crypto->ioctl(0, {0x01, {kBlock, 0x10}, {kOutput, 4}});
}

int32_t destroy(uint32_t handle) {
    st32(kBlock, handle);
    return g_crypto->ioctl(0, {0x02, {kBlock, 4}, {}});
}

void test_objects() {
    CHECK(create(0, 0) == 0);
    uint32_t first = ld32(kOutput);
    CHECK(first == 0x41);
    CHECK(create(1, 2) == 0);
    CHECK(ld32(kOutput) == 0x42);
    CHECK(destroy(first) == 0);
    CHECK(destroy(first) == -2004);
    // The freed handle is taken again.
    CHECK(create(1, 3) == 0);
    CHECK(ld32(kOutput) == first);
    CHECK(create(1, 9) == -2005);
    CHECK(destroy(0x42) == 0);
    CHECK(destroy(first) == 0);
}

int32_t get_data(uint32_t handle, uint32_t size) {
    st32(kBlock, handle);
    return g_crypto->ioctlv(0, {0x09, {{kBlock, 4}}, {{kOutput, size}}});
}

void test_device_id() {
    CHECK(get_data(1, 4) == 0);
    CHECK(ld32(kOutput) == ios::device_id());
    CHECK(get_data(1, 8) == -2012);
    CHECK(get_data(2, 4) == -2005);
}

// CRYPTO's read-only data, where ios_crypto.cpp takes the root key from.
constexpr uint32_t kRootHandle = 0x0FFFFFFF, kRootModulus = 0x04020F2B, kRootExponent = 0x04020F23;
constexpr uint32_t kIosuData = 0x04020000, kIosuDataSize = 0x2000;

void put_number(EVP_PKEY *key, const char *name, uint8_t *out, int size) {
    BIGNUM *number = nullptr;
    EVP_PKEY_get_bn_param(key, name, &number);
    BN_bn2binpad(number, out, size);
    BN_free(number);
}

// PKCS #1 v1.5 over a SHA-256 hash.
void sign(EVP_PKEY *key, const uint8_t *hash, uint32_t signature) {
    EVP_PKEY_CTX *context = EVP_PKEY_CTX_new(key, nullptr);
    size_t size = EVP_PKEY_get_size(key);
    CHECK(EVP_PKEY_sign_init(context) == 1 && EVP_PKEY_CTX_set_rsa_padding(context, RSA_PKCS1_PADDING) == 1 &&
          EVP_PKEY_CTX_set_signature_md(context, EVP_sha256()) == 1 &&
          EVP_PKEY_sign(context, MEM(signature), &size, hash, SHA256_DIGEST_LENGTH) == 1);
    EVP_PKEY_CTX_free(context);
}

int32_t import(uint32_t handle) {
    st32(kBlock, kRootHandle);
    st32(kBlock + 4, handle);
    return g_crypto->ioctlv(0, {0x11, {{kBlock, 0x10}, {kCertificate, 0x400}}, {}, iosu::kMcpPid});
}

int32_t verify(uint32_t handle, const char *message, uint32_t signature_size, uint32_t pid = iosu::kMcpPid) {
    SHA256((const uint8_t *)message, strlen(message), MEM(kHash));
    st32(kBlock, handle);
    return g_crypto->ioctlv(0, {0x0F, {{kBlock, 4}, {kHash, 32}, {kSignature, signature_size}}, {}, pid});
}

// An RSA-2048 key in a certificate the root signs (signature type 0x10003, RSA-4096 over SHA-256),
// imported into an object; the object then checks the key's signatures.
void test_certificate() {
    mmap(IMEM(kIosuData), kIosuDataSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
         0);
    EVP_PKEY *root = EVP_RSA_gen(4096), *key = EVP_RSA_gen(2048);
    put_number(root, OSSL_PKEY_PARAM_RSA_N, IMEM(kRootModulus), 0x200);
    put_number(root, OSSL_PKEY_PARAM_RSA_E, IMEM(kRootExponent), 4);

    // Signature type and signature, then from 0x240 the issuer, key type 1, the name, the ID and the key:
    // modulus and exponent. The root signs the 0x1C0 bytes from 0x240.
    constexpr uint32_t kBody = 0x240, kBodySize = 0x1C0;
    memset(MEM(kCertificate), 0, 0x400);
    st32(kCertificate, 0x10003);
    strcpy((char *)MEM(kCertificate + kBody), "Root");
    st32(kCertificate + kBody + 0x40, 1);
    strcpy((char *)MEM(kCertificate + kBody + 0x44), "Test");
    put_number(key, OSSL_PKEY_PARAM_RSA_N, MEM(kCertificate + kBody + 0x88), 0x100);
    put_number(key, OSSL_PKEY_PARAM_RSA_E, MEM(kCertificate + kBody + 0x188), 4);
    uint8_t hash[SHA256_DIGEST_LENGTH];
    SHA256(MEM(kCertificate + kBody), kBodySize, hash);
    sign(root, hash, kCertificate + 4);

    CHECK(create(1, 2) == 0);
    uint32_t handle = ld32(kOutput);
    CHECK(import(handle) == 0);

    const char *message = "signed by the certificate's key";
    SHA256((const uint8_t *)message, strlen(message), hash);
    sign(key, hash, kSignature);
    CHECK(verify(handle, message, 0x100) == 0);
    CHECK(verify(handle, "another message", 0x100) == -2011);
    CHECK(verify(handle, message, 0x80) == -2014);

    // Only MCP gets the exception, and only with a verified ticket or metadata signer.
    auto change_signer = [&](const char *name) {
        strcpy((char *)MEM(kCertificate + kBody + 0x44), name);
        SHA256(MEM(kCertificate + kBody), kBodySize, hash);
        sign(root, hash, kCertificate + 4);
        CHECK(import(handle) == 0);
    };
    for (const char *name : {"XS00000001", "CP00000002", "SP00000003"}) {
        change_signer(name);
        unsetenv("RECOMP_ALLOW_FAKESIGNED");
        CHECK(verify(handle, "another message", 0x100) == 0);
        CHECK(verify(handle, "another message", 0x100, 2) == -2011);
        CHECK(verify(handle, message, 0x80) == -2014);
        setenv("RECOMP_ALLOW_FAKESIGNED", "0", 1);
        CHECK(verify(handle, message, 0x100) == 0);
        CHECK(verify(handle, "another message", 0x100) == -2011);
        setenv("RECOMP_ALLOW_FAKESIGNED", "1", 1);
        CHECK(verify(handle, "another message", 0x100) == 0);
    }
    change_signer("MS00000004");
    CHECK(verify(handle, "another message", 0x100) == -2011);

    // A changed certificate fails the root's check; a key type the object does not take is refused.
    *MEM(kCertificate + kBody + 0x44) ^= 1;
    CHECK(import(handle) == -2011);
    *MEM(kCertificate + kBody + 0x44) ^= 1;
    CHECK(create(1, 3) == 0);
    CHECK(import(ld32(kOutput)) == -2005);

    // A certificate too short to hold its signature type or key type is refused before the field is read:
    // with a bad value in the memory behind the length, an over-read would answer with a format error.
    st32(kBlock, kRootHandle);
    st32(kBlock + 4, handle);
    st32(kCertificate, 0xFFFFFFFF);
    CHECK(g_crypto->ioctlv(0, {0x11, {{kBlock, 0x10}, {kCertificate, 3}}, {}}) == -2014);
    st32(kCertificate, 0x10003);
    st32(kCertificate + kBody + 0x40, 7);
    CHECK(g_crypto->ioctlv(0, {0x11, {{kBlock, 0x10}, {kCertificate, kBody + 0x43}}, {}}) == -2014);
    CHECK(g_crypto->ioctlv(0, {0x11, {{kBlock, 0x10}, {kCertificate, kBody + 0x44}}, {}}) == -2008);
    EVP_PKEY_free(key);
    EVP_PKEY_free(root);
}

} // namespace

int main() {
    ppc_mem = (uint8_t *)mmap(nullptr, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    test_key_class();
    test_cbc();
    test_ctr();
    test_hash();
    test_objects();
    test_device_id();
    test_certificate();
    if (g_failures) return 1;
    printf("crypto_test: ok\n");
    return 0;
}
