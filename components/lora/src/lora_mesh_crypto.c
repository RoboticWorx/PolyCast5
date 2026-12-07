// PSA implementation of lora_mesh_crypto.h (host tests link an OpenSSL drop-in instead).
//
// IDF 6.0.1 PSA rules this file follows:
//   - MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS: PSA never sees overlapping in/out buffers, so
//     every output goes through a local bounce buffer (callers may pass out == in)
//   - CTR with a protocol counter block needs the multi-part API (single-shot picks a random IV)
//   - MACs under 4 bytes are refused: always compute the full 32-byte HMAC
//   - Keys are imported per call and destroyed on every path (volatile key store is dynamic)

#include <string.h>

#include "esp_random.h"

#include "psa/crypto.h" // mbedtls 4.x: legacy mbedtls/*.h are private

#include "lora_mesh_crypto.h"

#define MESH_CRYPTO_MAX 256 // Largest buffer any mesh layer hands in (one LoRa frame)

// Zero memory the compiler may not elide (mbedtls_platform_zeroize is private in IDF 6)
static void mesh_crypto_wipe(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) {
        *v++ = 0;
    }
}

// IDF already runs psa_crypto_init() at boot; the call is idempotent, so a race here is harmless
static bool mesh_crypto_ready(void)
{
    static volatile bool s_ready = false; // Latched once init succeeds
    // Init on first use; a failed init is retried on the next call
    if (!s_ready && psa_crypto_init() == PSA_SUCCESS) {
        s_ready = true;
    }
    return s_ready;
}

// Import a raw AES key for one algorithm/usage. Returns PSA_KEY_ID_NULL on failure
static psa_key_id_t mesh_crypto_import_aes(const uint8_t *key, size_t key_len,
                                           psa_algorithm_t alg, psa_key_usage_t usage)
{
    // Describe the key: usage, algorithm, type and size
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, usage);
    psa_set_key_algorithm(&attr, alg);
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, key_len * 8);

    // Import into the volatile key store; caller destroys it
    psa_key_id_t kid = PSA_KEY_ID_NULL;
    if (psa_import_key(&attr, key, key_len, &kid) != PSA_SUCCESS) {
        kid = PSA_KEY_ID_NULL;
    }
    psa_reset_key_attributes(&attr);
    return kid;
}

bool lora_mesh_aes128_ecb(const uint8_t key[16], bool encrypt,
                          const uint8_t *in, uint8_t *out, size_t len)
{
    // Validate args: whole blocks only, and the result must fit the bounce buffer
    if (key == NULL || in == NULL || out == NULL ||
            len == 0 || (len % 16) != 0 || len > MESH_CRYPTO_MAX || !mesh_crypto_ready()) {
        return false;
    }

    // Import an AES-128 key usable only in the requested direction
    psa_key_id_t kid = mesh_crypto_import_aes(key, 16, PSA_ALG_ECB_NO_PADDING,
                                              encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    if (kid == PSA_KEY_ID_NULL) {
        return false;
    }

    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    uint8_t tmp[MESH_CRYPTO_MAX]; // Bounce buffer: PSA output never overlaps the input
    size_t out_len = 0, fin_len = 0; // Bytes written by update / finish

    // ECB has no IV: setup -> update -> finish
    psa_status_t st = encrypt ? psa_cipher_encrypt_setup(&op, kid, PSA_ALG_ECB_NO_PADDING)
                              : psa_cipher_decrypt_setup(&op, kid, PSA_ALG_ECB_NO_PADDING);
    if (st == PSA_SUCCESS) {
        st = psa_cipher_update(&op, in, len, tmp, sizeof(tmp), &out_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_cipher_finish(&op, tmp + out_len, sizeof(tmp) - out_len, &fin_len);
    }
    psa_cipher_abort(&op); // No-op after a successful finish
    psa_destroy_key(kid); // Key is destroyed whether or not the cipher ran

    // Copy out only if PSA produced exactly len bytes
    bool ok = (st == PSA_SUCCESS && out_len + fin_len == len);
    if (ok) {
        memcpy(out, tmp, len); // Safe when out == in
    }
    mesh_crypto_wipe(tmp, sizeof(tmp)); // Scrub the cipher output from the stack
    return ok;
}

bool lora_mesh_aes_ctr(const uint8_t *key, size_t key_len, const uint8_t iv[16],
                       uint8_t *buf, size_t len)
{
    // Validate args: AES-128 or AES-256 key, data must fit the bounce buffer
    if (key == NULL || iv == NULL || (key_len != 16 && key_len != 32) || len > MESH_CRYPTO_MAX) {
        return false;
    }
    if (len == 0) {
        return true; // Empty keystream XOR
    }
    if (buf == NULL || !mesh_crypto_ready()) {
        return false;
    }

    // CTR encrypt == decrypt (keystream XOR), so ENCRYPT usage serves both directions
    psa_key_id_t kid = mesh_crypto_import_aes(key, key_len, PSA_ALG_CTR, PSA_KEY_USAGE_ENCRYPT);
    if (kid == PSA_KEY_ID_NULL) {
        return false;
    }

    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    uint8_t tmp[MESH_CRYPTO_MAX]; // Bounce buffer: PSA output never overlaps buf
    size_t out_len = 0, fin_len = 0;

    // Multi-part with our own counter block: PSA increments all 16 bytes big-endian
    psa_status_t st = psa_cipher_encrypt_setup(&op, kid, PSA_ALG_CTR);
    if (st == PSA_SUCCESS) {
        st = psa_cipher_set_iv(&op, iv, 16); // Caller's counter block, not a random IV
    }
    if (st == PSA_SUCCESS) {
        st = psa_cipher_update(&op, buf, len, tmp, sizeof(tmp), &out_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_cipher_finish(&op, tmp + out_len, sizeof(tmp) - out_len, &fin_len);
    }
    psa_cipher_abort(&op);
    psa_destroy_key(kid); // Key is destroyed whether or not the cipher ran

    // Write back only if PSA produced exactly len bytes
    bool ok = (st == PSA_SUCCESS && out_len + fin_len == len);
    if (ok) {
        memcpy(buf, tmp, len); // In place for the caller, never for PSA
    }
    mesh_crypto_wipe(tmp, sizeof(tmp)); // Scrub the cipher output from the stack
    return ok;
}

bool lora_mesh_hmac_sha256(const uint8_t *key, size_t key_len,
                           const uint8_t *msg, size_t len, uint8_t out[32])
{
    // Validate args: key 1..64 bytes, msg may be NULL only when empty
    if (key == NULL || key_len == 0 || key_len > 64 || out == NULL ||
            (msg == NULL && len != 0) || !mesh_crypto_ready()) {
        return false;
    }

    // Describe an HMAC-SHA256 key that can only compute MACs
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC); // Bits left 0: taken from key_len

    // Import the key for this one call
    psa_key_id_t kid = PSA_KEY_ID_NULL;
    psa_status_t st = psa_import_key(&attr, key, key_len, &kid);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        return false;
    }

    static const uint8_t empty = 0; // Non-NULL input pointer for an empty message
    uint8_t mac[32]; // Full MAC; callers truncate it themselves
    size_t mac_len = 0;
    // One-shot MAC into the local buffer, then drop the key
    st = psa_mac_compute(kid, PSA_ALG_HMAC(PSA_ALG_SHA_256), (len != 0) ? msg : &empty, len,
                         mac, sizeof(mac), &mac_len);
    psa_destroy_key(kid);

    // Copy out only a full 32-byte MAC
    bool ok = (st == PSA_SUCCESS && mac_len == sizeof(mac));
    if (ok) {
        memcpy(out, mac, sizeof(mac)); // out may alias msg
    }
    mesh_crypto_wipe(mac, sizeof(mac)); // Scrub the MAC from the stack
    return ok;
}

bool lora_mesh_sha256(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
                      uint8_t out[32])
{
    // Validate args: each part may be NULL only when empty
    if (out == NULL || (a == NULL && a_len != 0) || (b == NULL && b_len != 0) || !mesh_crypto_ready()) {
        return false;
    }

    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    uint8_t digest[32]; // Bounce buffer: out is written only on success
    size_t olen = 0;

    // Hash a then b, skipping empty parts
    psa_status_t st = psa_hash_setup(&op, PSA_ALG_SHA_256);
    if (st == PSA_SUCCESS && a_len != 0) {
        st = psa_hash_update(&op, a, a_len);
    }
    if (st == PSA_SUCCESS && b_len != 0) {
        st = psa_hash_update(&op, b, b_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_hash_finish(&op, digest, sizeof(digest), &olen);
    }
    psa_hash_abort(&op); // No-op after a successful finish

    bool ok = (st == PSA_SUCCESS && olen == sizeof(digest));
    if (ok) {
        memcpy(out, digest, sizeof(digest)); // out may alias a or b
    }
    return ok;
}

void lora_mesh_random(uint8_t *out, size_t len)
{
    // Hardware RNG: true random only while Wi-Fi/BT RF is on (pseudo-random otherwise), so
    // long-term secrets (MeshCore identity) must be drawn while the portal's SoftAP is up
    if (out != NULL && len != 0) {
        esp_fill_random(out, len);
    }
}
