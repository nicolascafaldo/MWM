/*
 * waykey_vault.c — Authenticated encrypted vault storage and Secret Service
 * transport cryptography for waykey.
 *
 * Production builds (WAYKEY_USE_OPENSSL):
 *   - At rest: OpenSSL 3 EVP_KDF Argon2id (with PBKDF2-HMAC-SHA256 fallback)
 *     + AES-256-GCM authenticated encryption with header AAD and atomic 0600 saves.
 *   - Wire transport: RFC 2409 1024-bit DH (BN_get_rfc2409_prime_1024)
 *     + HKDF-SHA256 + AES-128-CBC-PKCS7 per Freedesktop Secret Service spec.
 *
 * Host unit-test builds without openssl-devel headers compile a deterministic
 * AEAD framing test backend (kdf_id = 0xFF) so serialization, tamper rejection,
 * attribute queries, and memory hygiene are verified under ASan + UBSan.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "waykey_vault.h"
#include "waykey_common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(WAYKEY_USE_OPENSSL)
/* Production: OpenSSL 3 EVP_KDF Argon2id + AES-256-GCM at rest. */
#elif defined(WAYKEY_ALLOW_TEST_CRYPTO) && defined(WAYKEY_BUILD_TEST)
/* Host unit-test only: deterministic AEAD framing test backend. Requires both
 * WAYKEY_ALLOW_TEST_CRYPTO and WAYKEY_BUILD_TEST so the weak test backend can
 * never be compiled into a production waykeyd/waykey/pam_waykey build. */
#else
#error "waykey_vault.c must be built with -DWAYKEY_USE_OPENSSL=1 (production) or with both -DWAYKEY_ALLOW_TEST_CRYPTO=1 -DWAYKEY_BUILD_TEST=1 (host unit tests only)"
#endif

#ifdef WAYKEY_USE_OPENSSL
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/rand.h>
#ifndef OSSL_KDF_PARAM_ARGON2_MEMCOST
#define OSSL_KDF_PARAM_ARGON2_MEMCOST "memcost"
#endif
#ifndef OSSL_KDF_PARAM_ARGON2_LANES
#define OSSL_KDF_PARAM_ARGON2_LANES "lanes"
#endif
#ifndef OSSL_KDF_PARAM_THREADS
#define OSSL_KDF_PARAM_THREADS "threads"
#endif
#endif

#define WK_VAULT_HDR_LEN     56U
#define WK_VAULT_VERSION     1U
#define WK_KDF_ARGON2ID      1U
#define WK_KDF_PBKDF2        2U
#define WK_KDF_SELFTEST      0xFFU
#define WK_MAX_VAULT_SIZE    (16U * 1024U * 1024U)
#define WK_ARGON2_MIN_MEM    8192U
#define WK_ARGON2_MAX_MEM    524288U
#define WK_ARGON2_MIN_ITERS  1U
#define WK_ARGON2_MAX_ITERS  32U
#define WK_ARGON2_MIN_LANES  1U
#define WK_ARGON2_MAX_LANES  16U
#define WK_PBKDF2_MIN_ITERS  10000U
#define WK_PBKDF2_MAX_ITERS  5000000U

static void put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFF);
  p[1] = (uint8_t)((v >> 16) & 0xFF);
  p[2] = (uint8_t)((v >> 8) & 0xFF);
  p[3] = (uint8_t)(v & 0xFF);
}

static uint32_t get_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_be64(uint8_t *p, uint64_t v) {
  put_be32(p, (uint32_t)(v >> 32));
  put_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFU));
}

static uint64_t get_be64(const uint8_t *p) {
  return ((uint64_t)get_be32(p) << 32) | (uint64_t)get_be32(p + 4);
}

static char *wk_dupstr(const char *s) {
  if (!s) s = "";
  size_t n = strlen(s);
  char *out = (char *)malloc(n + 1);
  if (!out) return NULL;
  memcpy(out, s, n + 1);
  return out;
}

static void item_clear(WaykeyItem *it) {
  if (!it) return;
  free(it->label);
  free(it->type);
  free(it->content_type);
  for (size_t i = 0; i < it->n_attrs; i++) {
    free(it->attrs[i].key);
    free(it->attrs[i].value);
  }
  free(it->attrs);
  if (it->secret) {
    size_t alloc_len = it->secret_len > 0 ? it->secret_len : 1;
    waykey_secure_zero(it->secret, alloc_len);
    waykey_unlock_mem(it->secret, alloc_len);
    free(it->secret);
  }
  memset(it, 0, sizeof(*it));
}

static bool fill_random_bytes(uint8_t *out, size_t len) {
#ifdef WAYKEY_USE_OPENSSL
  return RAND_bytes(out, (int)len) == 1;
#else
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  size_t got = 0;
  while (got < len) {
    ssize_t n = read(fd, out + got, len - got);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      close(fd);
      return false;
    }
    got += (size_t)n;
  }
  close(fd);
  return true;
#endif
}

/* ------------------------------------------------------------------ *
 * Key Derivation & AEAD Backend
 * ------------------------------------------------------------------ */

static bool derive_master_key(uint32_t *kdf_id,
                              uint32_t *mem_kib,
                              uint32_t *iters,
                              uint32_t *lanes,
                              const char *pw,
                              size_t pw_len,
                              const uint8_t salt[WAYKEY_VAULT_SALT_LEN],
                              uint8_t key_out[WAYKEY_VAULT_KEY_LEN]) {
#ifdef WAYKEY_USE_OPENSSL
  if (*kdf_id != 0 && *kdf_id != WK_KDF_ARGON2ID && *kdf_id != WK_KDF_PBKDF2) {
    return false;
  }
  if (*kdf_id == 0 || *kdf_id == WK_KDF_ARGON2ID) {
    uint32_t t_cost = (*kdf_id == WK_KDF_ARGON2ID) ? *iters : 3U;
    uint32_t m_cost = (*kdf_id == WK_KDF_ARGON2ID) ? *mem_kib : 65536U;
    uint32_t p_lanes = (*kdf_id == WK_KDF_ARGON2ID) ? *lanes : 1U;
    if (*kdf_id == WK_KDF_ARGON2ID) {
      if (m_cost < WK_ARGON2_MIN_MEM || m_cost > WK_ARGON2_MAX_MEM ||
          t_cost < WK_ARGON2_MIN_ITERS || t_cost > WK_ARGON2_MAX_ITERS ||
          p_lanes < WK_ARGON2_MIN_LANES || p_lanes > WK_ARGON2_MAX_LANES) {
        return false;
      }
    }
    EVP_KDF *kdf = EVP_KDF_fetch(NULL, "ARGON2ID", NULL);
    if (kdf) {
      EVP_KDF_CTX *kctx = EVP_KDF_CTX_new(kdf);
      EVP_KDF_free(kdf);
      if (kctx) {
        uint32_t threads = 1U;
        OSSL_PARAM params[7];
        params[0] = OSSL_PARAM_construct_octet_string(
            OSSL_KDF_PARAM_PASSWORD, (void *)pw, pw_len);
        params[1] = OSSL_PARAM_construct_octet_string(
            OSSL_KDF_PARAM_SALT, (void *)salt, WAYKEY_VAULT_SALT_LEN);
        params[2] = OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ITER, &t_cost);
        params[3] = OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_MEMCOST, &m_cost);
        params[4] = OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_LANES, &p_lanes);
        params[5] = OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_THREADS, &threads);
        params[6] = OSSL_PARAM_construct_end();
        int ok = EVP_KDF_derive(kctx, key_out, WAYKEY_VAULT_KEY_LEN, params);
        EVP_KDF_CTX_free(kctx);
        if (ok == 1) {
          *kdf_id = WK_KDF_ARGON2ID;
          *mem_kib = m_cost;
          *iters = t_cost;
          *lanes = p_lanes;
          return true;
        }
      }
    }
    if (*kdf_id == WK_KDF_ARGON2ID) {
      /* Vault specifically requires Argon2id; never silently downgrade */
      return false;
    }
  }

  /* Fallback for newly created vaults on OpenSSL without Argon2id, or existing PBKDF2 vaults */
  uint32_t pbkdf_iters = 600000U;
  if (*kdf_id == WK_KDF_PBKDF2) {
    if (*iters < WK_PBKDF2_MIN_ITERS || *iters > WK_PBKDF2_MAX_ITERS) {
      return false;
    }
    pbkdf_iters = *iters;
  }
  if (PKCS5_PBKDF2_HMAC(pw, (int)pw_len, salt, WAYKEY_VAULT_SALT_LEN,
                        (int)pbkdf_iters, EVP_sha256(),
                        WAYKEY_VAULT_KEY_LEN, key_out) == 1) {
    *kdf_id = WK_KDF_PBKDF2;
    *mem_kib = 0;
    *iters = pbkdf_iters;
    *lanes = 1;
    return true;
  }
  return false;
#else
  /* Deterministic non-production test KDF for host ASan/UBSan suite without openssl-devel */
  if (*kdf_id != 0 && *kdf_id != WK_KDF_SELFTEST) return false;
  uint64_t h0 = 0x6A09E667F3BCC908ULL;
  uint64_t h1 = 0xBB67AE8584CAA73BULL;
  uint64_t h2 = 0x3C6EF372FE94F82BULL;
  uint64_t h3 = 0xA54FF53A5F1D36F1ULL;
  for (size_t r = 0; r < 64; r++) {
    for (size_t i = 0; i < WAYKEY_VAULT_SALT_LEN; i++) {
      h0 = (h0 ^ salt[i] ^ (uint64_t)r) * 0x100000001B3ULL;
      h1 = (h1 + h0) ^ (h1 >> 17);
    }
    for (size_t i = 0; i < pw_len; i++) {
      h2 = (h2 ^ (uint8_t)pw[i] ^ (uint64_t)r) * 0x100000001B3ULL;
      h3 = (h3 + h2 + h1) ^ (h3 >> 23);
      h0 ^= h3;
    }
  }
  put_be64(key_out + 0, h0);
  put_be64(key_out + 8, h1);
  put_be64(key_out + 16, h2);
  put_be64(key_out + 24, h3);
  *kdf_id = WK_KDF_SELFTEST;
  *mem_kib = 0;
  *iters = 64;
  *lanes = 1;
  return true;
#endif
}

static bool aead_encrypt(const uint8_t key[WAYKEY_VAULT_KEY_LEN],
                         const uint8_t nonce[WAYKEY_VAULT_NONCE_LEN],
                         const uint8_t *aad, size_t aad_len,
                         const uint8_t *plain, size_t plain_len,
                         uint8_t *cipher_out,
                         uint8_t tag_out[WAYKEY_VAULT_TAG_LEN]) {
#ifdef WAYKEY_USE_OPENSSL
  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  if (!ctx) return false;
  int len = 0;
  bool ok = false;
  if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, WAYKEY_VAULT_NONCE_LEN, NULL) == 1 &&
      EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce) == 1 &&
      (aad_len == 0 || EVP_EncryptUpdate(ctx, NULL, &len, aad, (int)aad_len) == 1) &&
      (plain_len == 0 || EVP_EncryptUpdate(ctx, cipher_out, &len, plain, (int)plain_len) == 1)) {
    int flen = 0;
    if (EVP_EncryptFinal_ex(ctx, cipher_out + len, &flen) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, WAYKEY_VAULT_TAG_LEN, tag_out) == 1) {
      ok = true;
    }
  }
  EVP_CIPHER_CTX_free(ctx);
  return ok;
#else
  /* Test-only authenticated stream cipher (never shipped in production OpenSSL builds) */
  uint64_t s0 = get_be64(key) ^ get_be64(nonce);
  uint64_t s1 = get_be64(key + 8) ^ get_be32(nonce + 8);
  uint64_t mac0 = get_be64(key + 16) ^ 0x9E3779B97F4A7C15ULL;
  uint64_t mac1 = get_be64(key + 24) ^ 0xBF58476D1CE4E5B9ULL;
  for (size_t i = 0; i < aad_len; i++) {
    mac0 = (mac0 ^ aad[i]) * 0x100000001B3ULL;
    mac1 = (mac1 + mac0) ^ (mac1 >> 19);
  }
  for (size_t i = 0; i < plain_len; i++) {
    s0 = (s0 ^ (uint64_t)i) * 0x9E3779B185EBCA87ULL + s1;
    s1 = (s1 << 13) | (s1 >> 51);
    uint8_t ks = (uint8_t)((s0 >> 24) ^ (s1 & 0xFF));
    cipher_out[i] = (uint8_t)(plain[i] ^ ks);
    mac0 = (mac0 ^ cipher_out[i]) * 0x100000001B3ULL;
    mac1 = (mac1 + mac0) ^ (mac1 >> 17);
  }
  put_be64(tag_out, mac0 ^ s0);
  put_be64(tag_out + 8, mac1 ^ s1);
  return true;
#endif
}

static bool aead_decrypt(const uint8_t key[WAYKEY_VAULT_KEY_LEN],
                         const uint8_t nonce[WAYKEY_VAULT_NONCE_LEN],
                         const uint8_t *aad, size_t aad_len,
                         const uint8_t *cipher, size_t cipher_len,
                         const uint8_t tag[WAYKEY_VAULT_TAG_LEN],
                         uint8_t *plain_out) {
#ifdef WAYKEY_USE_OPENSSL
  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  if (!ctx) return false;
  int len = 0;
  bool ok = false;
  if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, WAYKEY_VAULT_NONCE_LEN, NULL) == 1 &&
      EVP_DecryptInit_ex(ctx, NULL, NULL, key, nonce) == 1 &&
      (aad_len == 0 || EVP_DecryptUpdate(ctx, NULL, &len, aad, (int)aad_len) == 1) &&
      (cipher_len == 0 || EVP_DecryptUpdate(ctx, plain_out, &len, cipher, (int)cipher_len) == 1) &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, WAYKEY_VAULT_TAG_LEN, (void *)tag) == 1) {
    int flen = 0;
    if (EVP_DecryptFinal_ex(ctx, plain_out + len, &flen) == 1) {
      ok = true;
    }
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok && plain_out && cipher_len > 0) {
    waykey_secure_zero(plain_out, cipher_len);
  }
  return ok;
#else
  uint64_t s0 = get_be64(key) ^ get_be64(nonce);
  uint64_t s1 = get_be64(key + 8) ^ get_be32(nonce + 8);
  uint64_t mac0 = get_be64(key + 16) ^ 0x9E3779B97F4A7C15ULL;
  uint64_t mac1 = get_be64(key + 24) ^ 0xBF58476D1CE4E5B9ULL;
  for (size_t i = 0; i < aad_len; i++) {
    mac0 = (mac0 ^ aad[i]) * 0x100000001B3ULL;
    mac1 = (mac1 + mac0) ^ (mac1 >> 19);
  }
  for (size_t i = 0; i < cipher_len; i++) {
    s0 = (s0 ^ (uint64_t)i) * 0x9E3779B185EBCA87ULL + s1;
    s1 = (s1 << 13) | (s1 >> 51);
    uint8_t ks = (uint8_t)((s0 >> 24) ^ (s1 & 0xFF));
    mac0 = (mac0 ^ cipher[i]) * 0x100000001B3ULL;
    mac1 = (mac1 + mac0) ^ (mac1 >> 17);
    plain_out[i] = (uint8_t)(cipher[i] ^ ks);
  }
  uint8_t expected[WAYKEY_VAULT_TAG_LEN];
  put_be64(expected, mac0 ^ s0);
  put_be64(expected + 8, mac1 ^ s1);
  unsigned char diff = 0;
  for (size_t i = 0; i < WAYKEY_VAULT_TAG_LEN; i++) {
    diff |= (unsigned char)(expected[i] ^ tag[i]);
  }
  if (diff != 0) {
    if (plain_out && cipher_len > 0) waykey_secure_zero(plain_out, cipher_len);
    return false;
  }
  return true;
#endif
}

/* ------------------------------------------------------------------ *
 * Payload Serialization / Deserialization
 * ------------------------------------------------------------------ */

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} WkBuf;

static bool wkbuf_grow(WkBuf *b, size_t extra) {
  if (extra > WK_MAX_VAULT_SIZE || b->len > WK_MAX_VAULT_SIZE - extra) return false;
  size_t need = b->len + extra;
  if (need <= b->cap) return true;
  size_t ncap = b->cap ? b->cap * 2 : 512;
  while (ncap < need) ncap *= 2;
  uint8_t *nd = (uint8_t *)malloc(ncap);
  if (!nd) return false;
  if (b->data) {
    if (b->len > 0) memcpy(nd, b->data, b->len);
    waykey_secure_zero(b->data, b->cap);
    free(b->data);
  }
  b->data = nd;
  b->cap = ncap;
  return true;
}

static bool wkbuf_put_u32(WkBuf *b, uint32_t v) {
  if (!wkbuf_grow(b, 4)) return false;
  put_be32(b->data + b->len, v);
  b->len += 4;
  return true;
}

static bool wkbuf_put_u64(WkBuf *b, uint64_t v) {
  if (!wkbuf_grow(b, 8)) return false;
  put_be64(b->data + b->len, v);
  b->len += 8;
  return true;
}

static bool wkbuf_put_bytes(WkBuf *b, const void *src, size_t n) {
  if (n > 0xFFFFFFFFU) return false;
  if (!wkbuf_put_u32(b, (uint32_t)n)) return false;
  if (n == 0) return true;
  if (!wkbuf_grow(b, n)) return false;
  memcpy(b->data + b->len, src, n);
  b->len += n;
  return true;
}

static bool wkbuf_put_str(WkBuf *b, const char *s) {
  if (!s) s = "";
  return wkbuf_put_bytes(b, s, strlen(s));
}

static bool serialize_vault(const WaykeyVault *v, uint8_t **out, size_t *out_len) {
  WkBuf b = {0};
  if (!wkbuf_put_str(&b, v->label) ||
      !wkbuf_put_u64(&b, v->created) ||
      !wkbuf_put_u64(&b, v->modified) ||
      !wkbuf_put_u64(&b, v->next_id) ||
      !wkbuf_put_u32(&b, (uint32_t)v->n_items)) {
    waykey_secure_zero(b.data, b.cap);
    free(b.data);
    return false;
  }

  for (size_t i = 0; i < v->n_items; i++) {
    const WaykeyItem *it = &v->items[i];
    if (!wkbuf_put_u64(&b, it->id) ||
        !wkbuf_put_str(&b, it->label) ||
        !wkbuf_put_str(&b, it->type) ||
        !wkbuf_put_str(&b, it->content_type) ||
        !wkbuf_put_u64(&b, it->created) ||
        !wkbuf_put_u64(&b, it->modified) ||
        !wkbuf_put_u32(&b, (uint32_t)it->n_attrs)) {
      waykey_secure_zero(b.data, b.cap);
      free(b.data);
      return false;
    }
    for (size_t j = 0; j < it->n_attrs; j++) {
      if (!wkbuf_put_str(&b, it->attrs[j].key) ||
          !wkbuf_put_str(&b, it->attrs[j].value)) {
        waykey_secure_zero(b.data, b.cap);
        free(b.data);
        return false;
      }
    }
    if (!wkbuf_put_bytes(&b, it->secret, it->secret_len)) {
      waykey_secure_zero(b.data, b.cap);
      free(b.data);
      return false;
    }
  }

  *out = b.data;
  *out_len = b.len;
  return true;
}

typedef struct {
  const uint8_t *data;
  size_t len;
  size_t pos;
} WkReader;

static bool wkr_u32(WkReader *r, uint32_t *out) {
  if (r->len - r->pos < 4) return false;
  *out = get_be32(r->data + r->pos);
  r->pos += 4;
  return true;
}

static bool wkr_u64(WkReader *r, uint64_t *out) {
  if (r->len - r->pos < 8) return false;
  *out = get_be64(r->data + r->pos);
  r->pos += 8;
  return true;
}

static bool wkr_str(WkReader *r, char **out, size_t max_len) {
  uint32_t n = 0;
  if (!wkr_u32(r, &n) || n > max_len || r->len - r->pos < n) return false;
  char *s = (char *)malloc((size_t)n + 1);
  if (!s) return false;
  if (n > 0) memcpy(s, r->data + r->pos, n);
  s[n] = '\0';
  r->pos += n;
  *out = s;
  return true;
}

static bool wkr_bytes(WkReader *r, uint8_t **out, size_t *out_len, size_t max_len) {
  uint32_t n = 0;
  if (!wkr_u32(r, &n) || n > max_len || r->len - r->pos < n) return false;
  size_t alloc_len = (size_t)n > 0 ? (size_t)n : 1;
  uint8_t *b = (uint8_t *)malloc(alloc_len + 1);
  if (!b) return false;
  waykey_lock_mem(b, alloc_len);
  if (n > 0) memcpy(b, r->data + r->pos, n);
  b[n] = 0;
  r->pos += n;
  *out = b;
  *out_len = n;
  return true;
}

static bool deserialize_vault(WaykeyVault *v, const uint8_t *plain, size_t plain_len) {
  WkReader r = {.data = plain, .len = plain_len, .pos = 0};
  char *label = NULL;
  uint64_t created = 0, modified = 0, next_id = 1;
  uint32_t count = 0;

  if (!wkr_str(&r, &label, 127) ||
      !wkr_u64(&r, &created) ||
      !wkr_u64(&r, &modified) ||
      !wkr_u64(&r, &next_id) ||
      !wkr_u32(&r, &count) ||
      count > WAYKEY_VAULT_MAX_ITEMS) {
    free(label);
    return false;
  }

  WaykeyItem *items = NULL;
  if (count > 0) {
    items = (WaykeyItem *)calloc(count, sizeof(WaykeyItem));
    if (!items) {
      free(label);
      return false;
    }
  }

  for (uint32_t i = 0; i < count; i++) {
    WaykeyItem *it = &items[i];
    uint32_t n_attrs = 0;
    if (!wkr_u64(&r, &it->id) ||
        !wkr_str(&r, &it->label, 512) ||
        !wkr_str(&r, &it->type, 256) ||
        !wkr_str(&r, &it->content_type, 128) ||
        !wkr_u64(&r, &it->created) ||
        !wkr_u64(&r, &it->modified) ||
        !wkr_u32(&r, &n_attrs) ||
        n_attrs > WAYKEY_VAULT_MAX_ATTRS) {
      for (uint32_t k = 0; k <= i; k++) item_clear(&items[k]);
      free(items);
      free(label);
      return false;
    }
    if (n_attrs > 0) {
      it->attrs = (WaykeyAttr *)calloc(n_attrs, sizeof(WaykeyAttr));
      if (!it->attrs) {
        for (uint32_t k = 0; k <= i; k++) item_clear(&items[k]);
        free(items);
        free(label);
        return false;
      }
      it->n_attrs = n_attrs;
      for (uint32_t j = 0; j < n_attrs; j++) {
        if (!wkr_str(&r, &it->attrs[j].key, 256) ||
            !wkr_str(&r, &it->attrs[j].value, 2048)) {
          for (uint32_t k = 0; k <= i; k++) item_clear(&items[k]);
          free(items);
          free(label);
          return false;
        }
      }
    }
    if (!wkr_bytes(&r, &it->secret, &it->secret_len, WAYKEY_MAX_SECRET_LEN)) {
      for (uint32_t k = 0; k <= i; k++) item_clear(&items[k]);
      free(items);
      free(label);
      return false;
    }
  }

  if (r.pos != r.len) {
    for (uint32_t k = 0; k < count; k++) item_clear(&items[k]);
    free(items);
    free(label);
    return false;
  }

  for (size_t i = 0; i < v->n_items; i++) item_clear(&v->items[i]);
  free(v->items);
  v->items = items;
  v->n_items = count;
  v->cap_items = count;
  if (label && label[0]) snprintf(v->label, sizeof(v->label), "%s", label);
  free(label);
  v->created = created;
  v->modified = modified;
  v->next_id = next_id > 0 ? next_id : 1;
  return true;
}

/* ------------------------------------------------------------------ *
 * Public Vault Lifecycle & CRUD
 * ------------------------------------------------------------------ */

WaykeyVault *waykey_vault_new(const char *vault_dir, const char *name, const char *label) {
  if (!vault_dir || !vault_dir[0] || !waykey_validate_collection_name(name)) return NULL;
  WaykeyVault *v = (WaykeyVault *)calloc(1, sizeof(WaykeyVault));
  if (!v) return NULL;
  waykey_lock_mem(v->master_key, sizeof(v->master_key));

  int nn = snprintf(v->name, sizeof(v->name), "%s", name);
  int nl = snprintf(v->label, sizeof(v->label), "%s", (label && label[0]) ? label : name);
  if (nn < 0 || (size_t)nn >= sizeof(v->name) || nl < 0 || (size_t)nl >= sizeof(v->label)) {
    waykey_vault_free(v);
    return NULL;
  }
  int n = snprintf(v->file_path, sizeof(v->file_path), "%s/%s.mkr", vault_dir, name);
  if (n <= 0 || (size_t)n >= sizeof(v->file_path)) {
    waykey_vault_free(v);
    return NULL;
  }
  v->created = (uint64_t)time(NULL);
  v->modified = v->created;
  v->next_id = 1;
  struct stat st;
  v->exists_on_disk = (stat(v->file_path, &st) == 0 && S_ISREG(st.st_mode));
  return v;
}

void waykey_vault_lock(WaykeyVault *v) {
  if (!v) return;
  for (size_t i = 0; i < v->n_items; i++) {
    item_clear(&v->items[i]);
  }
  free(v->items);
  v->items = NULL;
  v->n_items = 0;
  v->cap_items = 0;
  waykey_secure_zero(v->master_key, sizeof(v->master_key));
  v->unlocked = false;
}

void waykey_vault_free(WaykeyVault *v) {
  if (!v) return;
  waykey_vault_lock(v);
  waykey_unlock_mem(v->master_key, sizeof(v->master_key));
  waykey_secure_zero(v, sizeof(*v));
  free(v);
}

bool waykey_vault_save(WaykeyVault *v) {
  if (!v || !v->unlocked) return false;

  uint8_t *plain = NULL;
  size_t plain_len = 0;
  if (!serialize_vault(v, &plain, &plain_len)) return false;

  uint8_t nonce[WAYKEY_VAULT_NONCE_LEN];
  if (!fill_random_bytes(nonce, sizeof(nonce))) {
    waykey_secure_zero(plain, plain_len);
    free(plain);
    return false;
  }

  uint8_t hdr[WK_VAULT_HDR_LEN];
  memcpy(hdr + 0, "WKY1", 4);
  put_be32(hdr + 4, WK_VAULT_VERSION);
  put_be32(hdr + 8, v->kdf_id);
  put_be32(hdr + 12, v->kdf_mem_kib);
  put_be32(hdr + 16, v->kdf_iters);
  put_be32(hdr + 20, v->kdf_lanes);
  memcpy(hdr + 24, v->salt, WAYKEY_VAULT_SALT_LEN);
  memcpy(hdr + 40, nonce, WAYKEY_VAULT_NONCE_LEN);
  put_be32(hdr + 52, (uint32_t)plain_len);

  uint8_t *cipher = (uint8_t *)malloc(plain_len > 0 ? plain_len : 1);
  if (!cipher) {
    waykey_secure_zero(plain, plain_len);
    free(plain);
    return false;
  }
  uint8_t tag[WAYKEY_VAULT_TAG_LEN];
  bool enc_ok = aead_encrypt(v->master_key, nonce, hdr, sizeof(hdr),
                             plain, plain_len, cipher, tag);
  waykey_secure_zero(plain, plain_len);
  free(plain);
  if (!enc_ok) {
    free(cipher);
    return false;
  }

  char tmp_path[560];
  snprintf(tmp_path, sizeof(tmp_path), "%.510s.tmp.XXXXXX", v->file_path);
  int fd = mkstemp(tmp_path);
  if (fd < 0) {
    free(cipher);
    return false;
  }
  (void)fchmod(fd, 0600);

  bool write_ok = waykey_write_all_fd(fd, hdr, sizeof(hdr), -1) &&
                  (plain_len == 0 || waykey_write_all_fd(fd, cipher, plain_len, -1)) &&
                  waykey_write_all_fd(fd, tag, sizeof(tag), -1) &&
                  fsync(fd) == 0;
  close(fd);
  free(cipher);

  if (!write_ok) {
    unlink(tmp_path);
    return false;
  }
  if (rename(tmp_path, v->file_path) != 0) {
    unlink(tmp_path);
    return false;
  }
  /* Persist the rename itself: fsync the containing directory. */
  {
    char dir[560];
    snprintf(dir, sizeof(dir), "%.559s", v->file_path);
    char *slash = strrchr(dir, '/');
    if (slash) { if (slash == dir) dir[1] = '\0'; else *slash = '\0'; }
    else { dir[0] = '.'; dir[1] = '\0'; }
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) { (void)fsync(dfd); close(dfd); }
  }
  v->exists_on_disk = true;
  return true;
}

bool waykey_vault_unlock(WaykeyVault *v, const char *password, size_t password_len,
                         bool create_if_missing) {
  if (!v || !password || password_len == 0 || password_len > WAYKEY_MAX_PASS_LEN) return false;

  struct stat st;
  int fd = open(v->file_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  bool exists = false;
  if (fd >= 0) {
    /* fstat the opened descriptor: no check/use race with the path. */
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
      exists = true;
    } else {
      close(fd);
      return false;
    }
  } else if (errno != ENOENT) {
    return false;
  }
  v->exists_on_disk = exists;

  if (!exists) {
    if (!create_if_missing) return false;
    if (!fill_random_bytes(v->salt, sizeof(v->salt))) return false;
    v->kdf_id = 0;
    v->kdf_mem_kib = 0;
    v->kdf_iters = 0;
    v->kdf_lanes = 0;
    if (!derive_master_key(&v->kdf_id, &v->kdf_mem_kib, &v->kdf_iters, &v->kdf_lanes,
                           password, password_len, v->salt, v->master_key)) {
      waykey_secure_zero(v->master_key, sizeof(v->master_key));
      return false;
    }
    v->created = (uint64_t)time(NULL);
    v->modified = v->created;
    v->next_id = 1;
    v->unlocked = true;
    if (!waykey_vault_save(v)) {
      waykey_vault_lock(v);
      return false;
    }
    return true;
  }

  if (st.st_size < (off_t)(WK_VAULT_HDR_LEN + WAYKEY_VAULT_TAG_LEN) ||
      (size_t)st.st_size > WK_MAX_VAULT_SIZE) {
    close(fd);
    return false;
  }

  size_t fsz = (size_t)st.st_size;
  uint8_t *raw = (uint8_t *)malloc(fsz);
  if (!raw) {
    close(fd);
    return false;
  }
  bool rok = waykey_read_all_fd(fd, raw, fsz, -1);
  close(fd);
  if (!rok) {
    free(raw);
    return false;
  }

  if (memcmp(raw, "WKY1", 4) != 0) {
    free(raw);
    return false;
  }
  uint32_t ver = get_be32(raw + 4);
  uint32_t kdf_id = get_be32(raw + 8);
  uint32_t mem_kib = get_be32(raw + 12);
  uint32_t iters = get_be32(raw + 16);
  uint32_t lanes = get_be32(raw + 20);
  uint32_t payload_len = get_be32(raw + 52);

  if (ver != WK_VAULT_VERSION || kdf_id == 0 ||
      (size_t)payload_len + WK_VAULT_HDR_LEN + WAYKEY_VAULT_TAG_LEN != fsz) {
    free(raw);
    return false;
  }
  if (kdf_id == WK_KDF_ARGON2ID) {
    if (mem_kib < WK_ARGON2_MIN_MEM || mem_kib > WK_ARGON2_MAX_MEM ||
        iters < WK_ARGON2_MIN_ITERS || iters > WK_ARGON2_MAX_ITERS ||
        lanes < WK_ARGON2_MIN_LANES || lanes > WK_ARGON2_MAX_LANES) {
      free(raw);
      return false;
    }
  } else if (kdf_id == WK_KDF_PBKDF2) {
    if (iters < WK_PBKDF2_MIN_ITERS || iters > WK_PBKDF2_MAX_ITERS) {
      free(raw);
      return false;
    }
  } else if (kdf_id != WK_KDF_SELFTEST) {
    free(raw);
    return false;
  }

  uint8_t salt[WAYKEY_VAULT_SALT_LEN];
  uint8_t nonce[WAYKEY_VAULT_NONCE_LEN];
  memcpy(salt, raw + 24, sizeof(salt));
  memcpy(nonce, raw + 40, sizeof(nonce));

  uint8_t candidate_key[WAYKEY_VAULT_KEY_LEN];
  waykey_lock_mem(candidate_key, sizeof(candidate_key));
  if (!derive_master_key(&kdf_id, &mem_kib, &iters, &lanes,
                         password, password_len, salt, candidate_key)) {
    waykey_secure_zero(candidate_key, sizeof(candidate_key));
    waykey_unlock_mem(candidate_key, sizeof(candidate_key));
    free(raw);
    return false;
  }

  uint8_t *plain = (uint8_t *)malloc(payload_len > 0 ? payload_len : 1);
  if (!plain) {
    waykey_secure_zero(candidate_key, sizeof(candidate_key));
    waykey_unlock_mem(candidate_key, sizeof(candidate_key));
    free(raw);
    return false;
  }

  bool dec_ok = aead_decrypt(candidate_key, nonce, raw, WK_VAULT_HDR_LEN,
                             raw + WK_VAULT_HDR_LEN, payload_len,
                             raw + WK_VAULT_HDR_LEN + payload_len, plain);
  free(raw);

  if (!dec_ok) {
    waykey_secure_zero(plain, payload_len);
    free(plain);
    waykey_secure_zero(candidate_key, sizeof(candidate_key));
    waykey_unlock_mem(candidate_key, sizeof(candidate_key));
    return false;
  }

  bool deser_ok = deserialize_vault(v, plain, payload_len);
  waykey_secure_zero(plain, payload_len);
  free(plain);

  if (!deser_ok) {
    waykey_secure_zero(candidate_key, sizeof(candidate_key));
    waykey_unlock_mem(candidate_key, sizeof(candidate_key));
    return false;
  }

  v->kdf_id = kdf_id;
  v->kdf_mem_kib = mem_kib;
  v->kdf_iters = iters;
  v->kdf_lanes = lanes;
  memcpy(v->salt, salt, sizeof(salt));
  memcpy(v->master_key, candidate_key, sizeof(candidate_key));
  waykey_secure_zero(candidate_key, sizeof(candidate_key));
  waykey_unlock_mem(candidate_key, sizeof(candidate_key));
  v->unlocked = true;
  return true;
}

bool waykey_vault_verify_password(WaykeyVault *v, const char *password, size_t password_len) {
  if (!v || !v->unlocked || !password || password_len == 0 ||
      password_len > WAYKEY_MAX_PASS_LEN) {
    return false;
  }
  uint32_t kdf_id = v->kdf_id, mem_kib = v->kdf_mem_kib, iters = v->kdf_iters, lanes = v->kdf_lanes;
  uint8_t candidate_key[WAYKEY_VAULT_KEY_LEN];
  waykey_lock_mem(candidate_key, sizeof(candidate_key));
  if (!derive_master_key(&kdf_id, &mem_kib, &iters, &lanes,
                         password, password_len, v->salt, candidate_key)) {
    waykey_secure_zero(candidate_key, sizeof(candidate_key));
    waykey_unlock_mem(candidate_key, sizeof(candidate_key));
    return false;
  }
  unsigned char diff = 0;
  for (size_t i = 0; i < sizeof(candidate_key); i++) {
    diff |= (unsigned char)(candidate_key[i] ^ v->master_key[i]);
  }
  waykey_secure_zero(candidate_key, sizeof(candidate_key));
  waykey_unlock_mem(candidate_key, sizeof(candidate_key));
  return diff == 0;
}

bool waykey_vault_change_password(WaykeyVault *v, const char *new_pw, size_t new_pw_len) {
  if (!v || !v->unlocked || !new_pw || new_pw_len == 0 || new_pw_len > WAYKEY_MAX_PASS_LEN) {
    return false;
  }
  uint8_t new_salt[WAYKEY_VAULT_SALT_LEN];
  uint8_t new_key[WAYKEY_VAULT_KEY_LEN];
  if (!fill_random_bytes(new_salt, sizeof(new_salt))) return false;
  waykey_lock_mem(new_key, sizeof(new_key));

  uint32_t kdf_id = 0, mem_kib = 0, iters = 0, lanes = 0;
  if (!derive_master_key(&kdf_id, &mem_kib, &iters, &lanes,
                         new_pw, new_pw_len, new_salt, new_key)) {
    waykey_secure_zero(new_key, sizeof(new_key));
    waykey_unlock_mem(new_key, sizeof(new_key));
    return false;
  }

  /* Save backup of old key/salt in case disk write fails */
  uint8_t old_salt[WAYKEY_VAULT_SALT_LEN];
  uint8_t old_key[WAYKEY_VAULT_KEY_LEN];
  uint32_t old_kdf = v->kdf_id, old_mem = v->kdf_mem_kib, old_it = v->kdf_iters, old_ln = v->kdf_lanes;
  memcpy(old_salt, v->salt, sizeof(old_salt));
  memcpy(old_key, v->master_key, sizeof(old_key));

  v->kdf_id = kdf_id;
  v->kdf_mem_kib = mem_kib;
  v->kdf_iters = iters;
  v->kdf_lanes = lanes;
  memcpy(v->salt, new_salt, sizeof(new_salt));
  memcpy(v->master_key, new_key, sizeof(new_key));
  waykey_secure_zero(new_key, sizeof(new_key));
  waykey_unlock_mem(new_key, sizeof(new_key));

  v->modified = (uint64_t)time(NULL);
  if (!waykey_vault_save(v)) {
    v->kdf_id = old_kdf;
    v->kdf_mem_kib = old_mem;
    v->kdf_iters = old_it;
    v->kdf_lanes = old_ln;
    memcpy(v->salt, old_salt, sizeof(old_salt));
    memcpy(v->master_key, old_key, sizeof(old_key));
    waykey_secure_zero(old_key, sizeof(old_key));
    return false;
  }
  waykey_secure_zero(old_key, sizeof(old_key));
  return true;
}

WaykeyItem *waykey_vault_find_by_id(WaykeyVault *v, uint64_t id) {
  if (!v || !v->unlocked || id == 0) return NULL;
  for (size_t i = 0; i < v->n_items; i++) {
    if (v->items[i].id == id) return &v->items[i];
  }
  return NULL;
}

bool waykey_item_matches_attrs(const WaykeyItem *item, const WaykeyAttr *query, size_t n_query) {
  if (!item) return false;
  for (size_t q = 0; q < n_query; q++) {
    if (!query[q].key) continue;
    bool found = false;
    for (size_t a = 0; a < item->n_attrs; a++) {
      if (item->attrs[a].key && strcmp(item->attrs[a].key, query[q].key) == 0) {
        const char *iv = item->attrs[a].value ? item->attrs[a].value : "";
        const char *qv = query[q].value ? query[q].value : "";
        if (strcmp(iv, qv) == 0) {
          found = true;
          break;
        }
      }
    }
    if (!found) return false;
  }
  return true;
}

static bool items_exact_attrs_equal(const WaykeyItem *item, const WaykeyAttr *attrs, size_t n_attrs) {
  if (!item || item->n_attrs != n_attrs) return false;
  return waykey_item_matches_attrs(item, attrs, n_attrs);
}

/* Mirror deserialize_vault()'s field caps so a saved vault can always be re-read. */
static bool vault_str_fits(const char *s, size_t max_len) {
  return !s || strlen(s) <= max_len;
}

static bool vault_attrs_fit(const WaykeyAttr *attrs, size_t n_attrs) {
  for (size_t i = 0; i < n_attrs; i++) {
    if (!attrs[i].key || !attrs[i].value) return false;
    if (strlen(attrs[i].key) > 256 || strlen(attrs[i].value) > 2048) return false;
  }
  return true;
}

uint64_t waykey_vault_put_item(WaykeyVault *v,
                               const char *label,
                               const char *type,
                               const char *content_type,
                               const WaykeyAttr *attrs,
                               size_t n_attrs,
                               const uint8_t *secret,
                               size_t secret_len,
                               bool replace) {
  if (!v || !v->unlocked || secret_len > WAYKEY_MAX_SECRET_LEN || n_attrs > WAYKEY_VAULT_MAX_ATTRS) {
    return 0;
  }
  if (!vault_str_fits(label, 512) || !vault_str_fits(type, 256) ||
      !vault_str_fits(content_type, 128) || (n_attrs > 0 && (!attrs || !vault_attrs_fit(attrs, n_attrs)))) {
    return 0;
  }

  uint64_t now = (uint64_t)time(NULL);
  ssize_t match_idx = -1;

  if (replace && n_attrs > 0) {
    for (size_t i = 0; i < v->n_items; i++) {
      if (items_exact_attrs_equal(&v->items[i], attrs, n_attrs)) {
        match_idx = (ssize_t)i;
        break;
      }
    }
  }

  if (match_idx < 0 && v->n_items >= WAYKEY_VAULT_MAX_ITEMS) return 0;

  /* Build replacement item cleanly before mutating vault so OOM or disk save errors roll back */
  WaykeyItem fresh;
  memset(&fresh, 0, sizeof(fresh));
  fresh.label = wk_dupstr((label && label[0]) ? label : "Secret");
  fresh.type = wk_dupstr((type && type[0]) ? type : "org.freedesktop.Secret.Generic");
  fresh.content_type = wk_dupstr((content_type && content_type[0]) ? content_type : "text/plain");
  fresh.modified = now;
  if (!fresh.label || !fresh.type || !fresh.content_type) {
    item_clear(&fresh);
    return 0;
  }

  if (n_attrs > 0) {
    fresh.attrs = (WaykeyAttr *)calloc(n_attrs, sizeof(WaykeyAttr));
    if (!fresh.attrs) {
      item_clear(&fresh);
      return 0;
    }
    fresh.n_attrs = n_attrs;
    for (size_t i = 0; i < n_attrs; i++) {
      fresh.attrs[i].key = wk_dupstr(attrs[i].key);
      fresh.attrs[i].value = wk_dupstr(attrs[i].value);
      if (!fresh.attrs[i].key || !fresh.attrs[i].value) {
        item_clear(&fresh);
        return 0;
      }
    }
  }

  size_t alloc_len = secret_len > 0 ? secret_len : 1;
  fresh.secret = (uint8_t *)malloc(alloc_len);
  if (!fresh.secret) {
    item_clear(&fresh);
    return 0;
  }
  waykey_lock_mem(fresh.secret, alloc_len);
  if (secret_len > 0 && secret) {
    memcpy(fresh.secret, secret, secret_len);
  } else {
    fresh.secret[0] = 0;
  }
  fresh.secret_len = secret_len;

  uint64_t prev_mod = v->modified;
  uint64_t prev_next_id = v->next_id;

  if (match_idx < 0) {
    if (v->n_items >= v->cap_items) {
      size_t ncap = v->cap_items ? v->cap_items * 2 : 16;
      if (ncap > WAYKEY_VAULT_MAX_ITEMS) ncap = WAYKEY_VAULT_MAX_ITEMS;
      WaykeyItem *ni = (WaykeyItem *)realloc(v->items, ncap * sizeof(WaykeyItem));
      if (!ni) {
        item_clear(&fresh);
        return 0;
      }
      v->items = ni;
      v->cap_items = ncap;
    }
    fresh.id = v->next_id++;
    fresh.created = now;
    v->items[v->n_items] = fresh;
    v->n_items++;
    v->modified = now;
    if (!waykey_vault_save(v)) {
      v->n_items--;
      item_clear(&v->items[v->n_items]);
      v->next_id = prev_next_id;
      v->modified = prev_mod;
      return 0;
    }
    return v->items[v->n_items - 1].id;
  } else {
    WaykeyItem backup = v->items[match_idx];
    fresh.id = backup.id;
    fresh.created = backup.created;
    v->items[match_idx] = fresh;
    v->modified = now;
    if (!waykey_vault_save(v)) {
      item_clear(&v->items[match_idx]);
      v->items[match_idx] = backup;
      v->modified = prev_mod;
      return 0;
    }
    item_clear(&backup);
    return v->items[match_idx].id;
  }
}

bool waykey_vault_set_item_secret(WaykeyVault *v, uint64_t id,
                                  const uint8_t *secret, size_t secret_len,
                                  const char *content_type) {
  if (!v || !v->unlocked || secret_len > WAYKEY_MAX_SECRET_LEN) return false;
  WaykeyItem *it = waykey_vault_find_by_id(v, id);
  if (!it) return false;

  size_t alloc_len = secret_len > 0 ? secret_len : 1;
  uint8_t *ns = (uint8_t *)malloc(alloc_len);
  if (!ns) return false;
  waykey_lock_mem(ns, alloc_len);
  if (secret_len > 0 && secret) memcpy(ns, secret, secret_len);
  else ns[0] = 0;

  char *new_ct = NULL;
  if (content_type && content_type[0]) {
    new_ct = wk_dupstr(content_type);
    if (!new_ct) {
      waykey_secure_zero(ns, alloc_len);
      waykey_unlock_mem(ns, alloc_len);
      free(ns);
      return false;
    }
  }

  uint8_t *old_s = it->secret;
  size_t old_len = it->secret_len;
  char *old_ct = it->content_type;
  uint64_t old_imod = it->modified;
  uint64_t old_vmod = v->modified;

  it->secret = ns;
  it->secret_len = secret_len;
  if (new_ct) it->content_type = new_ct;
  it->modified = (uint64_t)time(NULL);
  v->modified = it->modified;

  if (!waykey_vault_save(v)) {
    it->secret = old_s;
    it->secret_len = old_len;
    it->content_type = old_ct;
    it->modified = old_imod;
    v->modified = old_vmod;
    waykey_secure_zero(ns, alloc_len);
    waykey_unlock_mem(ns, alloc_len);
    free(ns);
    free(new_ct);
    return false;
  }

  if (old_s) {
    size_t old_alloc = old_len > 0 ? old_len : 1;
    waykey_secure_zero(old_s, old_alloc);
    waykey_unlock_mem(old_s, old_alloc);
    free(old_s);
  }
  if (new_ct) free(old_ct);
  return true;
}

bool waykey_vault_set_label(WaykeyVault *v, const char *label) {
  if (!v || !v->unlocked || !label || !label[0]) return false;
  if (strlen(label) >= sizeof(v->label)) return false;
  char old_label[sizeof(v->label)];
  uint64_t old_mod = v->modified;
  memcpy(old_label, v->label, sizeof(old_label));
  snprintf(v->label, sizeof(v->label), "%s", label);
  v->modified = (uint64_t)time(NULL);
  if (!waykey_vault_save(v)) {
    memcpy(v->label, old_label, sizeof(old_label));
    v->modified = old_mod;
    return false;
  }
  return true;
}

bool waykey_vault_set_item_label(WaykeyVault *v, uint64_t id, const char *label) {
  if (!v || !v->unlocked || !label) return false;
  WaykeyItem *it = waykey_vault_find_by_id(v, id);
  if (!it) return false;
  char *nl = wk_dupstr(label[0] ? label : "Secret");
  if (!nl) return false;
  char *old_l = it->label;
  uint64_t old_imod = it->modified;
  uint64_t old_vmod = v->modified;
  it->label = nl;
  it->modified = (uint64_t)time(NULL);
  v->modified = it->modified;
  if (!waykey_vault_save(v)) {
    it->label = old_l;
    it->modified = old_imod;
    v->modified = old_vmod;
    free(nl);
    return false;
  }
  free(old_l);
  return true;
}

bool waykey_vault_set_item_attrs(WaykeyVault *v, uint64_t id,
                                 const WaykeyAttr *attrs, size_t n_attrs) {
  if (!v || !v->unlocked || n_attrs > WAYKEY_VAULT_MAX_ATTRS) return false;
  if (n_attrs > 0 && (!attrs || !vault_attrs_fit(attrs, n_attrs))) return false;
  WaykeyItem *it = waykey_vault_find_by_id(v, id);
  if (!it) return false;

  WaykeyAttr *na = NULL;
  if (n_attrs > 0) {
    na = (WaykeyAttr *)calloc(n_attrs, sizeof(WaykeyAttr));
    if (!na) return false;
    for (size_t i = 0; i < n_attrs; i++) {
      na[i].key = wk_dupstr(attrs[i].key);
      na[i].value = wk_dupstr(attrs[i].value);
      if (!na[i].key || !na[i].value) {
        for (size_t k = 0; k <= i; k++) {
          free(na[k].key);
          free(na[k].value);
        }
        free(na);
        return false;
      }
    }
  }

  WaykeyAttr *old_a = it->attrs;
  size_t old_n = it->n_attrs;
  uint64_t old_imod = it->modified;
  uint64_t old_vmod = v->modified;
  it->attrs = na;
  it->n_attrs = n_attrs;
  it->modified = (uint64_t)time(NULL);
  v->modified = it->modified;
  if (!waykey_vault_save(v)) {
    it->attrs = old_a;
    it->n_attrs = old_n;
    it->modified = old_imod;
    v->modified = old_vmod;
    for (size_t i = 0; i < n_attrs; i++) {
      free(na[i].key);
      free(na[i].value);
    }
    free(na);
    return false;
  }
  for (size_t i = 0; i < old_n; i++) {
    free(old_a[i].key);
    free(old_a[i].value);
  }
  free(old_a);
  return true;
}

bool waykey_vault_delete_item(WaykeyVault *v, uint64_t id) {
  if (!v || !v->unlocked || id == 0) return false;
  for (size_t i = 0; i < v->n_items; i++) {
    if (v->items[i].id == id) {
      /* Remove in memory but keep the item so we can roll back if persisting fails. */
      WaykeyItem removed = v->items[i];
      uint64_t old_modified = v->modified;
      if (i + 1 < v->n_items) {
        memmove(&v->items[i], &v->items[i + 1], (v->n_items - i - 1) * sizeof(WaykeyItem));
      }
      v->n_items--;
      v->modified = (uint64_t)time(NULL);
      if (!waykey_vault_save(v)) {
        if (i < v->n_items) {
          memmove(&v->items[i + 1], &v->items[i], (v->n_items - i) * sizeof(WaykeyItem));
        }
        v->items[i] = removed;
        v->n_items++;
        v->modified = old_modified;
        return false;
      }
      item_clear(&removed);
      return true;
    }
  }
  return false;
}

size_t waykey_vault_search(const WaykeyVault *v, const WaykeyAttr *query, size_t n_query,
                           uint64_t *out_ids, size_t max_out) {
  if (!v || !v->unlocked) return 0;
  size_t found = 0;
  for (size_t i = 0; i < v->n_items; i++) {
    if (waykey_item_matches_attrs(&v->items[i], query, n_query)) {
      if (out_ids && found < max_out) {
        out_ids[found] = v->items[i].id;
      }
      found++;
    }
  }
  return found;
}

/* ------------------------------------------------------------------ *
 * Freedesktop Secret Service Transport Crypto (DH-1024 + AES-128-CBC)
 *
 * F9 residual, stated precisely: this is the only DH algorithm the Secret
 * Service API registers (dh-ietf1024-sha256-aes128-cbc-pkcs7, RFC 2409
 * 1024-bit MODP group, HKDF-SHA256 to a 128-bit key, unauthenticated
 * AES-128-CBC). Interop requires this exact group under this exact name:
 * libsecret/gnome-keyring clients compute the shared secret modulo the
 * 1024-bit prime, so substituting a 2048-bit group would break every spec
 * client, and no client negotiates an unregistered stronger name. The
 * residual exposure is therefore inherent to protocol compatibility:
 * 1024-bit DH offers only ~80-bit-class passive security (log-now,
 * decrypt-later) and CBC has no integrity tag. Preconditions are local:
 * an attacker must share the user's session bus (same UID domain; msandbox
 * callers are denied at the daemon, and "plain" sessions are rejected so
 * passive observers at least face the DH exchange). Do not "upgrade" the
 * group under the dh-ietf1024 name.
 * ------------------------------------------------------------------ */

bool waykey_dh_negotiate(const uint8_t *client_pub, size_t client_pub_len,
                         uint8_t **server_pub_out, size_t *server_pub_len_out,
                         uint8_t aes_key_out[WAYKEY_AES128_KEY_LEN]) {
#ifdef WAYKEY_USE_OPENSSL
  if (!client_pub || client_pub_len == 0 || client_pub_len > 256 ||
      !server_pub_out || !server_pub_len_out) {
    return false;
  }

  BIGNUM *p = BN_get_rfc2409_prime_1024(NULL);
  BIGNUM *g = BN_new();
  BIGNUM *priv = BN_new();
  BIGNUM *pub = BN_new();
  BIGNUM *peer = BN_bin2bn(client_pub, (int)client_pub_len, NULL);
  BIGNUM *shared = BN_new();
  BN_CTX *bn_ctx = BN_CTX_new();
  bool ok = false;

  if (p && g && priv && pub && peer && shared && bn_ctx) {
    BN_set_word(g, 2);
    /* Validate peer public key: 1 < peer < p - 1 */
    BIGNUM *p_minus_1 = BN_dup(p);
    if (p_minus_1 && BN_sub_word(p_minus_1, 1) == 1 &&
        BN_cmp(peer, BN_value_one()) > 0 && BN_cmp(peer, p_minus_1) < 0 &&
        BN_rand(priv, 256, BN_RAND_TOP_ONE, BN_RAND_BOTTOM_ANY) == 1 &&
        BN_mod_exp(pub, g, priv, p, bn_ctx) == 1 &&
        BN_mod_exp(shared, peer, priv, p, bn_ctx) == 1) {
      /* Pad shared secret to exact prime length (128 bytes) per Secret Service spec */
      int prime_len = BN_num_bytes(p);
      uint8_t shared_buf[128];
      memset(shared_buf, 0, sizeof(shared_buf));
      if (prime_len == 128 && BN_bn2binpad(shared, shared_buf, 128) == 128) {
        /* HKDF-SHA256 with empty salt & empty info -> 16-byte AES-128 key */
        uint8_t prk[32];
        unsigned int prk_len = 0;
        uint8_t zero_salt[32];
        memset(zero_salt, 0, sizeof(zero_salt));
        if (HMAC(EVP_sha256(), zero_salt, sizeof(zero_salt),
                 shared_buf, sizeof(shared_buf), prk, &prk_len) != NULL) {
          uint8_t okm[32];
          unsigned int okm_len = 0;
          uint8_t info_one = 0x01;
          if (HMAC(EVP_sha256(), prk, prk_len, &info_one, 1, okm, &okm_len) != NULL) {
            memcpy(aes_key_out, okm, WAYKEY_AES128_KEY_LEN);
            uint8_t *spub = (uint8_t *)malloc(128);
            if (spub) {
              if (BN_bn2binpad(pub, spub, 128) == 128) {
                *server_pub_out = spub;
                *server_pub_len_out = 128;
                ok = true;
              } else {
                free(spub);
              }
            }
          }
          waykey_secure_zero(okm, sizeof(okm));
        }
        waykey_secure_zero(prk, sizeof(prk));
      }
      waykey_secure_zero(shared_buf, sizeof(shared_buf));
    }
    BN_free(p_minus_1);
  }

  BN_free(p);
  BN_free(g);
  BN_clear_free(priv);
  BN_free(pub);
  BN_free(peer);
  BN_clear_free(shared);
  BN_CTX_free(bn_ctx);
  return ok;
#else
  (void)client_pub;
  (void)client_pub_len;
  (void)server_pub_out;
  (void)server_pub_len_out;
  (void)aes_key_out;
  return false;
#endif
}

bool waykey_aes128_cbc_encrypt(const uint8_t key[WAYKEY_AES128_KEY_LEN],
                               const uint8_t *plain, size_t plain_len,
                               uint8_t iv_out[WAYKEY_AES128_IV_LEN],
                               uint8_t **cipher_out, size_t *cipher_len_out) {
#ifdef WAYKEY_USE_OPENSSL
  if (!key || !iv_out || !cipher_out || !cipher_len_out ||
      (plain_len > 0 && !plain) || plain_len > WAYKEY_MAX_SECRET_LEN) {
    return false;
  }
  if (!fill_random_bytes(iv_out, WAYKEY_AES128_IV_LEN)) return false;

  uint8_t *out = (uint8_t *)malloc(plain_len + 32);
  if (!out) return false;
  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  if (!ctx) {
    free(out);
    return false;
  }
  int len1 = 0, len2 = 0;
  bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_128_cbc(), NULL, key, iv_out) == 1 &&
            (plain_len == 0 || EVP_EncryptUpdate(ctx, out, &len1, plain, (int)plain_len) == 1) &&
            EVP_EncryptFinal_ex(ctx, out + len1, &len2) == 1;
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) {
    free(out);
    return false;
  }
  *cipher_out = out;
  *cipher_len_out = (size_t)(len1 + len2);
  return true;
#else
  (void)key; (void)plain; (void)plain_len; (void)iv_out; (void)cipher_out; (void)cipher_len_out;
  return false;
#endif
}

bool waykey_aes128_cbc_decrypt(const uint8_t key[WAYKEY_AES128_KEY_LEN],
                               const uint8_t iv[WAYKEY_AES128_IV_LEN],
                               const uint8_t *cipher, size_t cipher_len,
                               uint8_t **plain_out, size_t *plain_len_out) {
#ifdef WAYKEY_USE_OPENSSL
  if (!key || !iv || !cipher || cipher_len == 0 || cipher_len > WAYKEY_MAX_SECRET_LEN + 32 ||
      (cipher_len % 16) != 0 || !plain_out || !plain_len_out) {
    return false;
  }
  uint8_t *out = (uint8_t *)malloc(cipher_len + 1);
  if (!out) return false;
  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  if (!ctx) {
    free(out);
    return false;
  }
  int len1 = 0, len2 = 0;
  bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), NULL, key, iv) == 1 &&
            EVP_DecryptUpdate(ctx, out, &len1, cipher, (int)cipher_len) == 1 &&
            EVP_DecryptFinal_ex(ctx, out + len1, &len2) == 1;
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) {
    waykey_secure_zero(out, cipher_len);
    free(out);
    return false;
  }
  out[len1 + len2] = 0;
  *plain_out = out;
  *plain_len_out = (size_t)(len1 + len2);
  return true;
#else
  (void)key; (void)iv; (void)cipher; (void)cipher_len; (void)plain_out; (void)plain_len_out;
  return false;
#endif
}
