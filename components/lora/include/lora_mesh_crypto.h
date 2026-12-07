#ifndef LORA_MESH_CRYPTO_H
#define LORA_MESH_CRYPTO_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// Symmetric primitives shared by the Meshtastic and MeshCore wire layers.
// Device build: PSA crypto (lora_mesh_crypto.c). Host tests link a drop-in
// replacement, so the wire layers never include psa/crypto.h themselves.
// Every function is stateless and thread-safe (keys are imported per call).

/**
 * @brief AES-128-ECB encrypt or decrypt whole 16-byte blocks (no padding)
 *
 * @param [in]  key     16-byte AES key
 * @param [in]  encrypt True to encrypt, false to decrypt
 * @param [in]  in      Input, @p len bytes
 * @param [out] out     Output, @p len bytes (may equal @p in)
 * @param [in]  len     Multiple of 16, at most 256
 *
 * @returns true on success
 */
bool lora_mesh_aes128_ecb(const uint8_t key[16], bool encrypt,
                          const uint8_t *in, uint8_t *out, size_t len);

/**
 * @brief AES-CTR keystream XOR in place (encrypt == decrypt)
 *
 * The full 16-byte initial counter block is supplied by the caller and is
 * incremented big-endian per block, matching both mesh protocols for any
 * payload under 4 KiB.
 *
 * @param [in]     key     AES key
 * @param [in]     key_len 16 (AES-128) or 32 (AES-256)
 * @param [in]     iv      16-byte initial counter block
 * @param [in,out] buf     Data, @p len bytes
 * @param [in]     len     At most 256
 *
 * @returns true on success
 */
bool lora_mesh_aes_ctr(const uint8_t *key, size_t key_len, const uint8_t iv[16],
                       uint8_t *buf, size_t len);

/**
 * @brief HMAC-SHA256
 *
 * @param [in]  key     MAC key (1..64 bytes)
 * @param [in]  key_len Key length
 * @param [in]  msg     Message
 * @param [in]  len     Message length
 * @param [out] out     32-byte MAC
 *
 * @returns true on success
 */
bool lora_mesh_hmac_sha256(const uint8_t *key, size_t key_len,
                           const uint8_t *msg, size_t len, uint8_t out[32]);

/**
 * @brief SHA-256 over two concatenated buffers (either may be empty)
 *
 * @param [in]  a     First part (NULL allowed when @p a_len is 0)
 * @param [in]  a_len First part length
 * @param [in]  b     Second part (NULL allowed when @p b_len is 0)
 * @param [in]  b_len Second part length
 * @param [out] out   32-byte digest
 *
 * @returns true on success
 */
bool lora_mesh_sha256(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
                      uint8_t out[32]);

/**
 * @brief Fill @p out with cryptographically secure random bytes
 */
void lora_mesh_random(uint8_t *out, size_t len);

#endif // LORA_MESH_CRYPTO_H
