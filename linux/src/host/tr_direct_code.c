#include "tr_direct_code.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <string.h>

/* 分享凭据只能包含固定长度的十六进制字符，配置中还必须有对应的派生值。 */
bool tr_direct_share_token_valid(const char *token) {
    return token && strlen(token) == 32 && strspn(token, "0123456789abcdef") == 32;
}

bool tr_direct_stored_code_valid(const char *token, const char *hash) {
    return tr_direct_share_token_valid(token) && hash && strlen(hash) == 64 &&
           strspn(hash, "0123456789abcdef") == 64;
}

bool tr_direct_code_valid(const char *code) {
    return code && code[strspn(code, " \t\v\f")] && !strpbrk(code, "\r\n");
}

static void to_hex(const unsigned char *bytes, size_t len, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[len * 2] = '\0';
}

/* 每次改码都更换分享凭据，以其为盐进行派生，授权码本身不写入配置或 Cookie。 */
static bool derive_code(const char *code, const char *token, char hash[65]) {
    unsigned char bytes[32];
    if (!tr_direct_code_valid(code) || !token[0] ||
        PKCS5_PBKDF2_HMAC(code, -1, (const unsigned char *)token, (int)strlen(token),
                          600000, EVP_sha256(), sizeof(bytes), bytes) != 1) return false;
    to_hex(bytes, sizeof(bytes), hash);
    return true;
}

bool tr_direct_code_create(const char *code, char token[65], char hash[65]) {
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return false;
    to_hex(bytes, sizeof(bytes), token);
    return derive_code(code, token, hash);
}

bool tr_direct_code_matches(const char *code, const char *token, const char *hash) {
    char actual[65];
    return strlen(hash) == 64 && derive_code(code, token, actual) && CRYPTO_memcmp(hash, actual, 64) == 0;
}
