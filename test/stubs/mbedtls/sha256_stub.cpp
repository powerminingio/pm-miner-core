// SPDX-License-Identifier: GPL-3.0-only
#include "mbedtls/sha256.h"

#include <string.h>

static const uint32_t kSha256K[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
    0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
    0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
    0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
    0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
    0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffau, 0xa4506cebU, 0xbef9a3f7U,
    0xc67178f2U};

static const uint32_t kSha256H0[8] = {
    0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
    0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

static const uint32_t kSha224H0[8] = {
    0xc1059ed8U, 0x367cd507U, 0x3070dd17U, 0xf70e5939U,
    0xffc00b31U, 0x68581511U, 0x64f98fa7U, 0xbefa4fa4U};

static uint32_t rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32U - n));
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24U) | ((uint32_t)p[1] << 16U) | ((uint32_t)p[2] << 8U) | (uint32_t)p[3];
}

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24U) & 0xFFU);
    p[1] = (uint8_t)((v >> 16U) & 0xFFU);
    p[2] = (uint8_t)((v >> 8U) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static void sha256_transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    uint32_t a;
    uint32_t b;
    uint32_t c;
    uint32_t d;
    uint32_t e;
    uint32_t f;
    uint32_t g;
    uint32_t h;
    uint32_t t1;
    uint32_t t2;
    int i;

    for (i = 0; i < 16; ++i)
    {
        w[i] = read_be32(block + (size_t)i * 4U);
    }
    for (i = 16; i < 64; ++i)
    {
        const uint32_t s0 = rotr32(w[i - 15], 7U) ^ rotr32(w[i - 15], 18U) ^ (w[i - 15] >> 3U);
        const uint32_t s1 = rotr32(w[i - 2], 17U) ^ rotr32(w[i - 2], 19U) ^ (w[i - 2] >> 10U);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = state[0];
    b = state[1];
    c = state[2];
    d = state[3];
    e = state[4];
    f = state[5];
    g = state[6];
    h = state[7];

    for (i = 0; i < 64; ++i)
    {
        const uint32_t s1 = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        const uint32_t ch = (e & f) ^ (~e & g);
        t1 = h + s1 + ch + kSha256K[i] + w[i];
        const uint32_t s0 = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        t2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

void mbedtls_sha256_init(mbedtls_sha256_context *ctx)
{
    if (ctx != NULL)
    {
        (void)memset(ctx, 0, sizeof(*ctx));
    }
}

void mbedtls_sha256_free(mbedtls_sha256_context *ctx)
{
    if (ctx != NULL)
    {
        (void)memset(ctx, 0, sizeof(*ctx));
    }
}

void mbedtls_sha256_clone(mbedtls_sha256_context *dst, const mbedtls_sha256_context *src)
{
    if (dst != NULL && src != NULL)
    {
        *dst = *src;
    }
}

int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224)
{
    if (ctx == NULL)
    {
        return -1;
    }

    if (is224 != 0)
    {
        (void)memcpy(ctx->state, kSha224H0, sizeof(kSha224H0));
        ctx->is224 = 1;
    }
    else
    {
        (void)memcpy(ctx->state, kSha256H0, sizeof(kSha256H0));
        ctx->is224 = 0;
    }

    ctx->total_len = 0U;
    ctx->buffer_len = 0U;
    return 0;
}

int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const unsigned char *input, size_t ilen)
{
    size_t offset = 0U;

    if (ctx == NULL)
    {
        return -1;
    }
    if (ilen > 0U && input == NULL)
    {
        return -1;
    }

    ctx->total_len += (uint64_t)ilen;

    while (offset < ilen)
    {
        const size_t space = 64U - ctx->buffer_len;
        size_t chunk = ilen - offset;
        if (chunk > space)
        {
            chunk = space;
        }

        (void)memcpy(ctx->buffer + ctx->buffer_len, input + offset, chunk);
        ctx->buffer_len += chunk;
        offset += chunk;

        if (ctx->buffer_len == 64U)
        {
            sha256_transform(ctx->state, ctx->buffer);
            ctx->buffer_len = 0U;
        }
    }

    return 0;
}

int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, unsigned char output[32])
{
    uint64_t bit_len;
    size_t i;
    size_t out_words;

    if (ctx == NULL || output == NULL)
    {
        return -1;
    }

    bit_len = ctx->total_len * 8U;

    ctx->buffer[ctx->buffer_len++] = 0x80U;

    if (ctx->buffer_len > 56U)
    {
        while (ctx->buffer_len < 64U)
        {
            ctx->buffer[ctx->buffer_len++] = 0U;
        }
        sha256_transform(ctx->state, ctx->buffer);
        ctx->buffer_len = 0U;
    }

    while (ctx->buffer_len < 56U)
    {
        ctx->buffer[ctx->buffer_len++] = 0U;
    }

    for (i = 0U; i < 8U; ++i)
    {
        ctx->buffer[56U + i] = (uint8_t)((bit_len >> ((7U - i) * 8U)) & 0xFFU);
    }
    sha256_transform(ctx->state, ctx->buffer);
    ctx->buffer_len = 0U;

    out_words = (ctx->is224 != 0) ? 7U : 8U;
    for (i = 0U; i < out_words; ++i)
    {
        write_be32(output + i * 4U, ctx->state[i]);
    }
    if (ctx->is224 != 0)
    {
        (void)memset(output + 28U, 0, 4U);
    }

    return 0;
}

int mbedtls_sha256(const unsigned char *input, size_t ilen, unsigned char output[32], int is224)
{
    mbedtls_sha256_context ctx;
    int ret;

    mbedtls_sha256_init(&ctx);
    ret = mbedtls_sha256_starts(&ctx, is224);
    if (ret == 0)
    {
        ret = mbedtls_sha256_update(&ctx, input, ilen);
    }
    if (ret == 0)
    {
        ret = mbedtls_sha256_finish(&ctx, output);
    }
    mbedtls_sha256_free(&ctx);

    return ret;
}

