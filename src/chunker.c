#include "dedupfs.h"
#include <openssl/evp.h>
#include <stdlib.h>

static uint64_t g_gear_table[256];

#define MASK_S 0x0003590703530000ULL
#define MASK_L 0x0000d90003530000ULL

void chunker_init(void) {
    uint64_t seed = 0x243F6A8885A308D3ULL;
    for (int i = 0; i < 256; i++) {
        seed += 0x9E3779B97F4A7C15ULL;
        uint64_t z = seed;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        g_gear_table[i] = z ^ (z >> 31);
    }
}

size_t fastcdc_cut(const uint8_t *src, size_t len) {
    if (len <= CHUNK_MIN_SIZE) {
        return len;
    }

    size_t max_len = (len < CHUNK_MAX_SIZE) ? len : CHUNK_MAX_SIZE;
    size_t mid = (max_len < CHUNK_AVG_SIZE) ? max_len : CHUNK_AVG_SIZE;
    uint64_t fp = 0;
    size_t i = CHUNK_MIN_SIZE;

    for (; i < mid; i++) {
        fp = (fp << 1) + g_gear_table[src[i]];
        if ((fp & MASK_S) == 0) {
            return i;
        }
    }

    for (; i < max_len; i++) {
        fp = (fp << 1) + g_gear_table[src[i]];
        if ((fp & MASK_L) == 0) {
            return i;
        }
    }

    return max_len;
}

void compute_sha256(const uint8_t *data, size_t len, fingerprint_t *out_fp) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned int md_len = HASH_LEN;
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, data, len);
    EVP_DigestFinal_ex(ctx, out_fp->sha256, &md_len);
    EVP_MD_CTX_free(ctx);
}
