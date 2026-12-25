#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include "password.h"

#if defined(__has_include)
# if __has_include(<argon2.h>)
#  include <argon2.h>
#  define HAVE_ARGON2_HEADER
# endif
#endif
#ifndef HAVE_ARGON2_HEADER
/* 兼容仅预装 libargon2.so.1 运行库的部署机。 */
extern int argon2id_hash_encoded(uint32_t, uint32_t, uint32_t, const void *, size_t,
                                 const void *, size_t, size_t, char *, size_t);
extern int argon2id_verify(const char *, const void *, size_t);
#define ARGON2_VERIFY_MISMATCH (-35)
#endif

/* 每进程最多四个计算并行，工作区合计约 76 MiB。锁只保护配额，
 * 等待期间没有事务、游标或全局业务锁。 */
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t available = PTHREAD_COND_INITIALIZER;
static unsigned busy;

static void acquire(void) {
    pthread_mutex_lock(&mutex);
    while (busy >= 4) pthread_cond_wait(&available, &mutex);
    ++busy;
    pthread_mutex_unlock(&mutex);
}

static void release(void) {
    pthread_mutex_lock(&mutex);
    --busy;
    pthread_cond_signal(&available);
    pthread_mutex_unlock(&mutex);
}

int password_encode(const char *password, char out[PASSWORD_HASH_CAP]) {
    unsigned char salt[16];
    if (!password || !out || RAND_bytes(salt, sizeof(salt)) != 1) return -1;
    acquire();
    int rc = argon2id_hash_encoded(2, 19456, 1, password, strlen(password),
                                   salt, sizeof(salt), 32, out, PASSWORD_HASH_CAP);
    release();
    return rc == 0 ? 0 : -1;
}

int password_verify(const char *password, const char *encoded, int *legacy) {
    if (!password || !encoded || !legacy) return -1;
    *legacy = 0;
    if (strncmp(encoded, "$argon2id$", 10) == 0) {
        acquire();
        int rc = argon2id_verify(encoded, password, strlen(password));
        release();
        return rc == 0 ? 1 : rc == ARGON2_VERIFY_MISMATCH ? 0 : -1;
    }

#ifdef AQB_RELEASE
    return -1;
#else
    static const char salt[] = "ai-question-bank-demo-salt-2026";
    static const char hex[] = "0123456789abcdef";
    unsigned char digest[SHA256_DIGEST_LENGTH];
    char expected[2 * SHA256_DIGEST_LENGTH];
    if (strlen(encoded) != sizeof(expected)) return -1;
    size_t n = strlen(password) + sizeof(salt) - 1;
    unsigned char *input = OPENSSL_malloc(n);
    if (!input) return -1;
    memcpy(input, salt, sizeof(salt) - 1);
    memcpy(input + sizeof(salt) - 1, password, strlen(password));
    int ok = SHA256(input, n, digest) != NULL;
    OPENSSL_clear_free(input, n);
    if (!ok) return -1;
    for (size_t i = 0; i < sizeof(digest); ++i) {
        expected[2*i] = hex[digest[i] >> 4];
        expected[2*i+1] = hex[digest[i] & 15];
    }
    *legacy = 1;
    return CRYPTO_memcmp(expected, encoded, sizeof(expected)) == 0;
#endif
}
