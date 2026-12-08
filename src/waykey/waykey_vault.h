/*
 * waykey_vault.h — Encrypted Secret Service vault engine (Argon2id + AES-256-GCM
 * at rest, RFC 2409 DH-1024 + HKDF-SHA256 + AES-128-CBC for org.freedesktop.secrets
 * wire sessions, atomic 0600 file persistence, and mlock/zeroize memory hygiene).
 * The DH-1024/CBC transport is spec-mandated interop debt (F9): see the
 * residual note above waykey_dh_negotiate in waykey_vault.c. "Plain"
 * sessions are rejected by the daemon, not negotiated here.
 */
#ifndef WAYKEY_VAULT_H
#define WAYKEY_VAULT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WAYKEY_VAULT_KEY_LEN    32U
#define WAYKEY_VAULT_SALT_LEN   16U
#define WAYKEY_VAULT_NONCE_LEN  12U
#define WAYKEY_VAULT_TAG_LEN    16U
#define WAYKEY_VAULT_MAX_ITEMS  4096U
#define WAYKEY_VAULT_MAX_ATTRS  64U
#define WAYKEY_AES128_KEY_LEN   16U
#define WAYKEY_AES128_IV_LEN    16U

typedef struct {
  char *key;
  char *value;
} WaykeyAttr;

typedef struct {
  uint64_t id;
  char *label;
  char *type;
  char *content_type;
  uint64_t created;
  uint64_t modified;
  WaykeyAttr *attrs;
  size_t n_attrs;
  uint8_t *secret;
  size_t secret_len;
} WaykeyItem;

typedef struct {
  char name[65];         /* Collection slug, e.g. "login" */
  char label[128];       /* Human label, e.g. "Login" */
  char file_path[512];   /* ~/.local/share/modernwm/keyring/<name>.mkr */
  uint64_t created;
  uint64_t modified;
  uint64_t next_id;
  bool unlocked;
  bool exists_on_disk;
  uint32_t kdf_id;
  uint32_t kdf_mem_kib;
  uint32_t kdf_iters;
  uint32_t kdf_lanes;
  uint8_t salt[WAYKEY_VAULT_SALT_LEN];
  uint8_t master_key[WAYKEY_VAULT_KEY_LEN];
  WaykeyItem *items;
  size_t n_items;
  size_t cap_items;
} WaykeyVault;

WaykeyVault *waykey_vault_new(const char *vault_dir, const char *name, const char *label);
void waykey_vault_free(WaykeyVault *v);

void waykey_vault_lock(WaykeyVault *v);

bool waykey_vault_unlock(WaykeyVault *v, const char *password, size_t password_len,
                         bool create_if_missing);

bool waykey_vault_save(WaykeyVault *v);
bool waykey_vault_change_password(WaykeyVault *v, const char *new_pw, size_t new_pw_len);

/*
 * Verify a candidate current password against the unlocked vault without
 * mutating it: re-derive the master key from the candidate using the vault's
 * stored KDF parameters and salt, and compare with the in-RAM master key.
 * Returns false for a locked vault or any derivation mismatch.
 */
bool waykey_vault_verify_password(WaykeyVault *v, const char *password, size_t password_len);

WaykeyItem *waykey_vault_find_by_id(WaykeyVault *v, uint64_t id);
bool waykey_item_matches_attrs(const WaykeyItem *item, const WaykeyAttr *query, size_t n_query);

uint64_t waykey_vault_put_item(WaykeyVault *v,
                               const char *label,
                               const char *type,
                               const char *content_type,
                               const WaykeyAttr *attrs,
                               size_t n_attrs,
                               const uint8_t *secret,
                               size_t secret_len,
                               bool replace);

bool waykey_vault_set_item_secret(WaykeyVault *v, uint64_t id,
                                  const uint8_t *secret, size_t secret_len,
                                  const char *content_type);

bool waykey_vault_set_label(WaykeyVault *v, const char *label);
bool waykey_vault_set_item_label(WaykeyVault *v, uint64_t id, const char *label);
bool waykey_vault_set_item_attrs(WaykeyVault *v, uint64_t id,
                                 const WaykeyAttr *attrs, size_t n_attrs);

bool waykey_vault_delete_item(WaykeyVault *v, uint64_t id);

size_t waykey_vault_search(const WaykeyVault *v, const WaykeyAttr *query, size_t n_query,
                           uint64_t *out_ids, size_t max_out);

bool waykey_dh_negotiate(const uint8_t *client_pub, size_t client_pub_len,
                         uint8_t **server_pub_out, size_t *server_pub_len_out,
                         uint8_t aes_key_out[WAYKEY_AES128_KEY_LEN]);

bool waykey_aes128_cbc_encrypt(const uint8_t key[WAYKEY_AES128_KEY_LEN],
                               const uint8_t *plain, size_t plain_len,
                               uint8_t iv_out[WAYKEY_AES128_IV_LEN],
                               uint8_t **cipher_out, size_t *cipher_len_out);

bool waykey_aes128_cbc_decrypt(const uint8_t key[WAYKEY_AES128_KEY_LEN],
                               const uint8_t iv[WAYKEY_AES128_IV_LEN],
                               const uint8_t *cipher, size_t cipher_len,
                               uint8_t **plain_out, size_t *plain_len_out);

#endif /* WAYKEY_VAULT_H */
