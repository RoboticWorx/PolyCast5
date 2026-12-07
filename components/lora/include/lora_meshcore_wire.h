#ifndef LORA_MESHCORE_WIRE_H
#define LORA_MESHCORE_WIRE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// ───────────────────────────────────────────────────────────────────────────
// MeshCore wire format, client role (pure C: no RTOS, radio or NVS, so it
// builds and unit-tests on the host). Byte-exact with MeshCore v1.19
// (meshcore-dev/MeshCore a2921870); see components/lora/LORA-PROTOCOLS.md §3.
//   frame   header | [tc0 u16 | tc1 u16, routes 0/3] | path_len | path | payload
//   hash    SHA256(type | [TRACE: path_len u16] | payload)[0..8)  (dedup key)
//   GRP_TXT chan_hash | MAC2 | AES-128-ECB(ts u32 | flags | "name: text")
//   ADVERT  pub32 | ts u32 | sig64 | app_data <= 32, signed over pub|ts|app_data
//   DM      dest_hash | src_hash | MAC2 | AES-128-ECB(...), key = Ed25519->X25519 ECDH
//   MAC2    HMAC-SHA256(secret32, ciphertext)[0..2), AES key = secret[0..16)
// Multi-byte integers are little-endian. Crypto: lora_mesh_crypto.h + orlp ed25519.
// Every function is stateless and thread-safe. Builders never write past `cap`;
// parsers check bounds before every read. Decrypts never run in place.
// ───────────────────────────────────────────────────────────────────────────

// ── PHY ────────────────────────────────────────────────────────────────────
#define MC_WIRE_SYNC_WORD     0x12        // -> SX126x regs 0x0740/0x0741 = 0x14/0x24
#define MC_WIRE_PREAMBLE(sf)  ((uint16_t)((sf) <= 8 ? 32 : 16)) // Symbols, TX and RX
#define MC_WIRE_RTC_TIME_MIN  1772323200u // 2026-03-01: floor for emitted timestamps

// ── Header byte 0bVVPPPPRR ─────────────────────────────────────────────────
#define MC_WIRE_PH_ROUTE_MASK 0x03
#define MC_WIRE_PH_TYPE_SHIFT 2
#define MC_WIRE_PH_TYPE_MASK  0x0F
#define MC_WIRE_PH_VER_SHIFT  6
#define MC_WIRE_PH_VER_MASK   0x03
#define MC_WIRE_PAYLOAD_VER_1 0x00 // Only version accepted on RX and sent on TX

#define MC_WIRE_HEADER(route, type) \
    ((uint8_t)((((type) & MC_WIRE_PH_TYPE_MASK) << MC_WIRE_PH_TYPE_SHIFT) | ((route) & MC_WIRE_PH_ROUTE_MASK)))

#define MC_WIRE_ROUTE_TRANSPORT_FLOOD  0x00 // Flood + transport codes
#define MC_WIRE_ROUTE_FLOOD            0x01
#define MC_WIRE_ROUTE_DIRECT           0x02 // Hash count 0 = zero-hop
#define MC_WIRE_ROUTE_TRANSPORT_DIRECT 0x03 // Direct + transport codes

#define MC_WIRE_ROUTE_IS_FLOOD(r) ((r) == MC_WIRE_ROUTE_FLOOD || (r) == MC_WIRE_ROUTE_TRANSPORT_FLOOD)
#define MC_WIRE_ROUTE_HAS_TC(r)   ((r) == MC_WIRE_ROUTE_TRANSPORT_FLOOD || (r) == MC_WIRE_ROUTE_TRANSPORT_DIRECT)

#define MC_WIRE_PAYLOAD_REQ        0x00
#define MC_WIRE_PAYLOAD_RESPONSE   0x01
#define MC_WIRE_PAYLOAD_TXT_MSG    0x02
#define MC_WIRE_PAYLOAD_ACK        0x03
#define MC_WIRE_PAYLOAD_ADVERT     0x04
#define MC_WIRE_PAYLOAD_GRP_TXT    0x05
#define MC_WIRE_PAYLOAD_GRP_DATA   0x06
#define MC_WIRE_PAYLOAD_ANON_REQ   0x07
#define MC_WIRE_PAYLOAD_PATH       0x08
#define MC_WIRE_PAYLOAD_TRACE      0x09
#define MC_WIRE_PAYLOAD_MULTIPART  0x0A
#define MC_WIRE_PAYLOAD_CONTROL    0x0B
#define MC_WIRE_PAYLOAD_RAW_CUSTOM 0x0F // 0x0C..0x0E reserved (never sent)

// ── Sizes ──────────────────────────────────────────────────────────────────
#define MC_WIRE_MAX_HASH_SIZE      8   // Packet hash bytes
#define MC_WIRE_PUB_KEY_SIZE       32
#define MC_WIRE_PRV_KEY_SIZE       64  // orlp expanded key: clamp(SHA512(seed)[0..32)) | [32..64)
#define MC_WIRE_SEED_SIZE          32
#define MC_WIRE_SIGNATURE_SIZE     64
#define MC_WIRE_CIPHER_KEY_SIZE    16
#define MC_WIRE_CIPHER_BLOCK_SIZE  16
#define MC_WIRE_CIPHER_MAC_SIZE    2
#define MC_WIRE_MAX_PACKET_PAYLOAD 184
#define MC_WIRE_MAX_PATH_SIZE      64  // Path bytes (hash_count * hash_size)
#define MC_WIRE_MAX_TRANS_UNIT     255 // Whole frame on air
#define MC_WIRE_MAX_TEXT_LEN       160 // GRP "name: text" / DM text bytes
#define MC_WIRE_SCRATCH_SIZE       (MC_WIRE_MAX_PACKET_PAYLOAD + 1) // Decrypt buffer (+ terminator)
#define MC_WIRE_MAX_HOPS           63  // 6-bit hash count

// ── ADVERT ─────────────────────────────────────────────────────────────────
#define MC_WIRE_ADVERT_PUB_OFS        0
#define MC_WIRE_ADVERT_TS_OFS         32
#define MC_WIRE_ADVERT_SIG_OFS        36
#define MC_WIRE_ADVERT_APP_OFS        100
#define MC_WIRE_ADVERT_MIN_LEN        100 // Shorter adverts are dropped
#define MC_WIRE_MAX_ADVERT_DATA_SIZE  32  // app_data cap; bytes past it are unsigned and ignored
#define MC_WIRE_ADVERT_MAX_LEN        (MC_WIRE_ADVERT_APP_OFS + MC_WIRE_MAX_ADVERT_DATA_SIZE)

#define MC_WIRE_ADV_TYPE_NONE     0 // app_data flags, low nibble
#define MC_WIRE_ADV_TYPE_CHAT     1 // Clients (us)
#define MC_WIRE_ADV_TYPE_REPEATER 2
#define MC_WIRE_ADV_TYPE_ROOM     3
#define MC_WIRE_ADV_TYPE_SENSOR   4
#define MC_WIRE_ADV_LATLON_MASK   0x10 // lat i32 | lon i32 (degrees * 1e6)
#define MC_WIRE_ADV_FEAT1_MASK    0x20 // u16, reserved
#define MC_WIRE_ADV_FEAT2_MASK    0x40 // u16, reserved
#define MC_WIRE_ADV_NAME_MASK     0x80 // Rest of app_data, no terminator

// ── Text / DM ──────────────────────────────────────────────────────────────
#define MC_WIRE_TXT_TYPE_PLAIN        0 // flags = txt_type << 2 | (attempt & 3)
#define MC_WIRE_TXT_TYPE_CLI_DATA     1
#define MC_WIRE_TXT_TYPE_SIGNED_PLAIN 2 // Text after a 4-byte sender pub prefix
#define MC_WIRE_TXT_TYPE_CLI_COMMAND  3

#define MC_WIRE_ACK_SIZE         4    // ACK value: truncated SHA-256
#define MC_WIRE_ACK_PAYLOAD_LEN  6    // PLAIN ACK: value(4) | attempt byte | random byte
#define MC_WIRE_OUT_PATH_UNKNOWN 0xFF // Contact out_path_len: no direct route, flood
#define MC_WIRE_ACK_DELAY_MS     200  // Delay before our ACK / PATH reply

// ── Region scope ───────────────────────────────────────────────────────────
#define MC_WIRE_REGION_NAME_MAX  30   // Bytes, as typed (an implicit '#' is not counted)

// ── Channels ───────────────────────────────────────────────────────────────
#define MC_WIRE_PUBLIC_HASH      0x11 // SHA256(Public secret)[0]

/**
 * @brief The Public channel's 16-byte secret (base64 izOH6cXN6mrJ5e26oRXNcg==)
 */
extern const uint8_t mc_wire_public_secret[16];

// ── Framing ────────────────────────────────────────────────────────────────

/**
 * @brief One parsed frame. path / payload point into the caller's frame buffer.
 */
typedef struct {
    uint8_t        header;      // Raw header byte
    uint8_t        route;       // MC_WIRE_ROUTE_*
    uint8_t        type;        // MC_WIRE_PAYLOAD_*
    uint16_t       tc[2];       // Transport codes (0, 0 unless MC_WIRE_ROUTE_HAS_TC)
    uint8_t        path_len;    // Raw path_len byte (hash size - 1 in bits 6-7, count in 0-5)
    uint8_t        hash_size;   // 1..3 bytes per hop
    uint8_t        hash_count;  // Hops recorded, 0..63
    uint8_t        path_bytes;  // hash_size * hash_count (<= 64)
    const uint8_t *path;        // path_bytes bytes; the last entry is the repeater we heard
    const uint8_t *payload;     // payload_len bytes
    uint8_t        payload_len; // 0..184 (per-type handlers check their own minimum)
} mc_wire_pkt_t;

/**
 * @brief Bytes per hop hash encoded in a path_len byte (1..4; 4 is reserved)
 */
static inline uint8_t mc_wire_path_hash_size(uint8_t path_len)
{
    return (uint8_t)((path_len >> 6) + 1u);
}

/**
 * @brief Hop count encoded in a path_len byte (0..63)
 */
static inline uint8_t mc_wire_path_hash_count(uint8_t path_len)
{
    return (uint8_t)(path_len & 63u);
}

/**
 * @brief Encode a path_len byte
 *
 * @param [in] hash_size  Bytes per hop, 1..3 (callers must not pass anything else)
 * @param [in] hash_count Hops, 0..63
 */
static inline uint8_t mc_wire_path_len_encode(uint8_t hash_size, uint8_t hash_count)
{
    return (uint8_t)((((hash_size - 1u) & 3u) << 6) | (hash_count & 63u));
}

/**
 * @brief True if @p path_len has hash size 1..3 and at most 64 path bytes
 */
bool mc_wire_path_len_valid(uint8_t path_len);

/**
 * @brief Path byte length of a valid path_len byte (0 if invalid)
 */
size_t mc_wire_path_byte_len(uint8_t path_len);

/**
 * @brief Parse a received frame (MeshCore Dispatcher::tryParsePacket accept set)
 *
 * Rejects: len < 2 or > 255, version != 0, missing transport codes / path_len,
 * reserved hash size, path > 64 bytes or truncated, payload > 184. An empty
 * payload is accepted (type handlers reject it).
 *
 * @param [in]  raw Frame bytes (must outlive @p out)
 * @param [in]  len Frame length
 * @param [out] out Parsed fields (zeroed on failure)
 *
 * @returns true if the frame is well formed
 */
bool mc_wire_pkt_parse(const uint8_t *raw, size_t len, mc_wire_pkt_t *out);

/**
 * @brief Serialize a frame for TX
 *
 * @param [out] out         Frame buffer
 * @param [in]  cap         Capacity of @p out
 * @param [in]  route       MC_WIRE_ROUTE_*
 * @param [in]  type        MC_WIRE_PAYLOAD_* (reserved 0x0C..0x0E refused)
 * @param [in]  tc          Transport codes for routes 0/3 (NULL = 0, 0); ignored otherwise
 * @param [in]  path_len    Raw path_len byte (must be valid)
 * @param [in]  path        mc_wire_path_byte_len(path_len) bytes (NULL allowed when 0)
 * @param [in]  payload     Payload bytes
 * @param [in]  payload_len At most 184
 *
 * @returns Frame length (<= 255), 0 if invalid or @p cap too small
 */
size_t mc_wire_pkt_serialize(uint8_t *out, size_t cap, uint8_t route, uint8_t type,
                             const uint16_t tc[2], uint8_t path_len, const uint8_t *path,
                             const uint8_t *payload, size_t payload_len);

/**
 * @brief Packet hash: SHA256(type | [TRACE only: path_len as u16 LE] | payload)[0..8).
 *        Route, transport codes and path are excluded, so every relayed copy of a
 *        packet hashes the same.
 *
 * @param [in]  type        Payload type
 * @param [in]  path_len    Raw path_len byte (used for TRACE only)
 * @param [in]  payload     Payload
 * @param [in]  payload_len Payload length
 * @param [out] out         8-byte hash
 *
 * @returns true on success
 */
bool mc_wire_pkt_hash(uint8_t type, uint8_t path_len, const uint8_t *payload, size_t payload_len,
                      uint8_t out[MC_WIRE_MAX_HASH_SIZE]);

// ── Region scope (TRANSPORT_FLOOD codes) ───────────────────────────────────

/**
 * @brief Region key = SHA256(name)[0..16) over the exact bytes, with '#' prepended
 *        when missing ("ottawa" == "#ottawa"). Case-sensitive.
 *
 * @param [in]  name NUL-terminated region name, 1..MC_WIRE_REGION_NAME_MAX bytes
 *                   (not counting an implicit '#'); '$' private regions, "*",
 *                   a bare "#" and control characters are refused
 * @param [out] key  16-byte key
 *
 * @returns true on success
 */
bool mc_wire_region_key(const char *name, uint8_t key[16]);

/**
 * @brief Transport code 0 = HMAC-SHA256(key, type | payload)[0..2) as u16 LE;
 *        0x0000 -> 0x0001, 0xFFFF -> 0xFFFE. Code 1 of a scoped send is 0.
 *
 * @returns Code (1..0xFFFE), 0 on crypto failure
 */
uint16_t mc_wire_transport_code(const uint8_t key[16], uint8_t type,
                                const uint8_t *payload, size_t payload_len);

// ── Channels ───────────────────────────────────────────────────────────────

/**
 * @brief A group channel key
 */
typedef struct {
    uint8_t secret[32]; // Key, zero-extended to 32 bytes (the HMAC key)
    uint8_t key_len;    // 16 or 32 (AES always uses secret[0..16))
    uint8_t hash;       // SHA256(secret[0..key_len))[0]
} mc_wire_channel_t;

/**
 * @brief Result of mc_wire_channel_from_input()
 */
typedef enum {
    MC_WIRE_KEY_OK = 0,
    MC_WIRE_KEY_BAD_FORMAT, // Not 32/64 hex chars or base64 of 16/32 bytes
    MC_WIRE_KEY_ZERO,       // All-zero secret (would sink null-key traffic)
    MC_WIRE_KEY_MISSING,    // Empty key and the name is not a #hashtag
    MC_WIRE_KEY_FAIL,       // Crypto failure
} mc_wire_key_result_t;

/**
 * @brief Build a channel from raw secret bytes. A 32-byte secret whose upper
 *        half is zero is stored as a 16-byte key (MeshCore setChannel rule).
 *
 * @param [out] ch     Channel
 * @param [in]  secret 16 or 32 bytes
 * @param [in]  len    16 or 32
 *
 * @returns false on bad length, all-zero secret or crypto failure
 */
bool mc_wire_channel_set(mc_wire_channel_t *ch, const uint8_t *secret, size_t len);

/**
 * @brief Build a channel from portal input
 *
 * Key forms (surrounding whitespace ignored): 32 or 64 hex chars; standard or
 * URL-safe base64 (padding optional) of 16 or 32 bytes; or empty with a name
 * starting '#' -> hashtag key SHA256(utf8(name))[0..16) ('#' included,
 * case-sensitive, at least one character after '#').
 *
 * @param [out] ch   Channel (untouched on failure)
 * @param [in]  name NUL-terminated channel name (used only for a hashtag key)
 * @param [in]  key  NUL-terminated key text (NULL = empty)
 */
mc_wire_key_result_t mc_wire_channel_from_input(mc_wire_channel_t *ch, const char *name,
                                                const char *key);

/**
 * @brief Hashtag channel secret SHA256(name)[0..16)
 *
 * @param [in]  name NUL-terminated, starting '#' with at least one more byte
 * @param [out] out  16-byte secret
 *
 * @returns false if @p name is not a hashtag or on crypto failure
 */
bool mc_wire_hashtag_secret(const char *name, uint8_t out[16]);

/**
 * @brief Fill @p ch with the Public channel
 *
 * @returns true on success
 */
bool mc_wire_channel_public(mc_wire_channel_t *ch);

/**
 * @brief Lowercase hex of the channel key (32 or 64 chars), NUL-terminated
 *
 * @returns Chars written (excluding NUL), 0 if @p cap < 2 * key_len + 1
 */
size_t mc_wire_channel_key_hex(const mc_wire_channel_t *ch, char *out, size_t cap);

// ── Encrypt-then-MAC core (group + direct datagrams) ───────────────────────

/**
 * @brief MAC2 | AES-128-ECB(plain, zero-padded to 16)
 *
 * @param [in]  secret    32-byte secret (AES key = first 16; HMAC key = all 32)
 * @param [in]  plain     Plaintext
 * @param [in]  plain_len 1..176
 * @param [out] out       Output (must not overlap @p plain)
 * @param [in]  cap       Capacity of @p out
 *
 * @returns 2 + padded length, 0 on failure
 */
size_t mc_wire_encrypt_then_mac(const uint8_t secret[32], const uint8_t *plain, size_t plain_len,
                                uint8_t *out, size_t cap);

/**
 * @brief Verify MAC2 (constant time) and decrypt
 *
 * @param [in]  secret  32-byte secret
 * @param [in]  src     MAC2 | ciphertext
 * @param [in]  src_len Must be > 2 with (src_len - 2) % 16 == 0
 * @param [out] out     Plaintext; out[result] is set to 0 (needs cap >= result + 1)
 * @param [in]  cap     Capacity of @p out
 *
 * @returns Plaintext length (multiple of 16, may carry zero padding), 0 on reject
 */
size_t mc_wire_mac_then_decrypt(const uint8_t secret[32], const uint8_t *src, size_t src_len,
                                uint8_t *out, size_t cap);

// ── GRP_TXT ────────────────────────────────────────────────────────────────

/**
 * @brief Max message bytes after the "sender: " prefix (0 if the prefix alone
 *        reaches MC_WIRE_MAX_TEXT_LEN)
 */
size_t mc_wire_grp_text_max(const char *sender);

/**
 * @brief Compose the "sender: message" text, clamped to MC_WIRE_MAX_TEXT_LEN
 *        on a UTF-8 boundary (an embedded NUL ends the message)
 *
 * @param [out] out     Text (not NUL-terminated)
 * @param [in]  cap     Capacity of @p out (>= MC_WIRE_MAX_TEXT_LEN always suffices)
 * @param [in]  sender  NUL-terminated sender name
 * @param [in]  msg     Message bytes
 * @param [in]  msg_len Message length
 *
 * @returns Text length, 0 if the prefix does not fit
 */
size_t mc_wire_grp_text_compose(uint8_t *out, size_t cap, const char *sender,
                                const uint8_t *msg, size_t msg_len);

/**
 * @brief Build a GRP_TXT payload: hash | MAC2 | AES(ts u32 | flags | text)
 *
 * @param [out] out      Payload buffer (<= 179 bytes used)
 * @param [in]  cap      Capacity of @p out
 * @param [in]  ch       Channel
 * @param [in]  ts       Sender timestamp (unique per send: equal plaintexts dedup)
 * @param [in]  flags    0 for normal sends (txt_type PLAIN, attempt 0)
 * @param [in]  text     Composed text, no NUL needed
 * @param [in]  text_len 0..MC_WIRE_MAX_TEXT_LEN
 *
 * @returns Payload length, 0 on failure
 */
size_t mc_wire_grp_txt_build(uint8_t *out, size_t cap, const mc_wire_channel_t *ch,
                             uint32_t ts, uint8_t flags, const uint8_t *text, size_t text_len);

/**
 * @brief Check channel hash and MAC of a GRP_TXT / GRP_DATA payload and decrypt
 *
 * @param [in]  ch          Channel to try
 * @param [in]  payload     Packet payload
 * @param [in]  len         Payload length (needs > 3, ciphertext a multiple of 16)
 * @param [out] scratch     Plaintext + terminator (MC_WIRE_SCRATCH_SIZE always fits)
 * @param [in]  scratch_cap Capacity of @p scratch
 *
 * @returns Plaintext length (scratch[len] = 0), 0 if not for this channel / invalid
 */
size_t mc_wire_grp_open(const mc_wire_channel_t *ch, const uint8_t *payload, size_t len,
                        uint8_t *scratch, size_t scratch_cap);

/**
 * @brief Decoded GRP_TXT plaintext
 */
typedef struct {
    uint32_t    timestamp; // Sender clock (unauthenticated)
    uint8_t     flags;     // Raw flags byte
    uint8_t     attempt;   // flags & 3
    const char *text;      // "sender: message" up to the first NUL (points into plaintext)
    size_t      text_len;  // Bytes before the first NUL
} mc_wire_grp_msg_t;

/**
 * @brief Parse a GRP_TXT plaintext as MeshCore does: len >= 5, txt_type
 *        (flags >> 2) must be PLAIN, text up to the first NUL or the end
 *
 * @param [in]  plain Plaintext from mc_wire_grp_open() (terminated at plain[len])
 * @param [in]  len   Plaintext length
 * @param [out] out   Message fields
 *
 * @returns true if MeshCore would deliver it
 */
bool mc_wire_grp_txt_parse(const uint8_t *plain, size_t len, mc_wire_grp_msg_t *out);

/**
 * @brief mc_wire_grp_open() + mc_wire_grp_txt_parse()
 */
bool mc_wire_grp_txt_open(const mc_wire_channel_t *ch, const uint8_t *payload, size_t len,
                          uint8_t *scratch, size_t scratch_cap, mc_wire_grp_msg_t *out);

/**
 * @brief Split "sender: message" (meshcore-decoder rule): the first ": " at a
 *        UTF-16 index 1..49 whose prefix holds no ':', '[' or ']'
 *
 * @param [in]  text       Text bytes
 * @param [in]  len        Text length
 * @param [out] sender_len Sender bytes (text[0..sender_len))
 * @param [out] msg_ofs    Offset of the message (sender_len + 2)
 *
 * @returns true if split; false = no sender, the whole text is the message
 */
bool mc_wire_split_sender(const char *text, size_t len, size_t *sender_len, size_t *msg_ofs);

// ── Identity + ADVERT ──────────────────────────────────────────────────────

/**
 * @brief True if pub[0] is a reserved node hash (0x00 or 0xFF)
 */
bool mc_wire_pub_reserved(const uint8_t pub[32]);

/**
 * @brief orlp keypair from a 32-byte random seed (the seed is not needed later)
 *
 * @param [in]  seed 32 random bytes
 * @param [out] pub  Public key
 * @param [out] prv  64-byte expanded private key
 *
 * @returns false if pub[0] is reserved: the caller must regenerate with a new seed
 */
bool mc_wire_identity_from_seed(const uint8_t seed[32], uint8_t pub[32], uint8_t prv[64]);

/**
 * @brief MeshCore validatePrivateKey without derive_pub: pub[0] not reserved,
 *        ECDH with MeshCore's test keypair agrees both ways and is non-zero,
 *        and a sign/verify round trip passes (pins @p pub to @p prv exactly).
 *        Two key exchanges + sign + verify (~3.3 KB stack): lora_task only.
 *
 * @returns true if the stored identity is usable
 */
bool mc_wire_identity_check(const uint8_t pub[32], const uint8_t prv[64]);

/**
 * @brief Encode advert app_data (MeshCore AdvertDataBuilder)
 *
 * @param [out] out      32-byte buffer
 * @param [in]  adv_type MC_WIRE_ADV_TYPE_* (low nibble)
 * @param [in]  name     NUL-terminated name or NULL; the longest whole-UTF-8 prefix
 *                       that fits is used (31 bytes, 23 with a location); empty = no NAME flag
 * @param [in]  has_loc  Include lat/lon
 * @param [in]  lat_e6   (int32_t)(degrees * 1e6), truncated toward zero
 * @param [in]  lon_e6   Same for longitude
 *
 * @returns app_data length (1..32)
 */
size_t mc_wire_advert_app_data(uint8_t out[MC_WIRE_MAX_ADVERT_DATA_SIZE], uint8_t adv_type,
                               const char *name, bool has_loc, int32_t lat_e6, int32_t lon_e6);

/**
 * @brief Build a signed ADVERT payload: pub | ts | sig(pub | ts | app_data) | app_data
 *
 * Every advert sent, zero-hop or flood, needs a strictly newer @p ts: equal
 * payloads share a packet hash and repeaters drop the second copy.
 *
 * @param [out] out      Payload buffer (100 + app_len bytes)
 * @param [in]  cap      Capacity of @p out
 * @param [in]  pub      Our public key
 * @param [in]  prv      Our 64-byte private key
 * @param [in]  ts       Timestamp
 * @param [in]  app_data From mc_wire_advert_app_data()
 * @param [in]  app_len  0..32
 *
 * @returns Payload length, 0 on failure
 */
size_t mc_wire_advert_build(uint8_t *out, size_t cap, const uint8_t pub[32], const uint8_t prv[64],
                            uint32_t ts, const uint8_t *app_data, size_t app_len);

/**
 * @brief Result of mc_wire_advert_parse()
 */
typedef enum {
    MC_WIRE_ADV_OK = 0,      // Complete, app_data valid and named
    MC_WIRE_ADV_SHORT,       // payload < 100 bytes: nothing else is filled
    MC_WIRE_ADV_BAD_APP,     // app_data empty or shorter than its optional fields
    MC_WIRE_ADV_NO_NAME,     // Valid but unnamed: chat clients ignore it
} mc_wire_adv_result_t;

/**
 * @brief Parsed ADVERT. Pointers point into the payload.
 */
typedef struct {
    const uint8_t *pub;       // 32 bytes
    uint32_t       timestamp; // Sender clock; replay rule: ignore <= last seen for a contact
    const uint8_t *sig;       // 64 bytes
    const uint8_t *app_data;  // Truncated to 32 bytes (signed part)
    uint8_t        app_len;   // 0..32
    uint8_t        flags;     // app_data[0] (0 if app_len == 0)
    uint8_t        adv_type;  // flags & 0x0F
    bool           has_loc;
    int32_t        lat_e6;    // Valid when has_loc
    int32_t        lon_e6;
    uint16_t       feat1;
    uint16_t       feat2;
    uint8_t        name_len;  // Bytes before the first NUL (raw, not UTF-8 checked)
    char           name[MC_WIRE_MAX_ADVERT_DATA_SIZE + 1]; // NUL-terminated
} mc_wire_advert_t;

/**
 * @brief Parse an ADVERT payload (length, app_data and name checks; no signature)
 *
 * @param [in]  payload Packet payload (must outlive @p out)
 * @param [in]  len     Payload length
 * @param [out] out     Fields (zeroed first)
 */
mc_wire_adv_result_t mc_wire_advert_parse(const uint8_t *payload, size_t len, mc_wire_advert_t *out);

/**
 * @brief Verify an advert's signature over pub | ts | app_data (truncated to 32).
 *        Strict: see mc_wire_ed25519_verify_strict(). ~3.3 KB of stack.
 *
 * @param [in] adv From mc_wire_advert_parse() (any result but MC_WIRE_ADV_SHORT)
 */
bool mc_wire_advert_verify(const mc_wire_advert_t *adv);

/**
 * @brief Ed25519 verify that rejects S >= L (malleated copies), then orlp
 *        ed25519_verify. Honest MeshCore signers never emit S >= L.
 */
bool mc_wire_ed25519_verify_strict(const uint8_t sig[64], const uint8_t *msg, size_t len,
                                   const uint8_t pub[32]);

// ── Direct messages: TXT_MSG / ACK / PATH ──────────────────────────────────
// Client flow (MeshCore BaseChatMesh + companion MyMesh):
//   send   unknown out_path -> TXT_MSG flood, timeout 500 + 16*airtime ms;
//          known out_path -> TXT_MSG direct along it, timeout per hop
//   recv   TXT_MSG by flood -> reply PATH(flood) with path = packet path and
//          extra = ACK(6); by direct -> ACK(6) flood if out_path unknown, else
//          direct along out_path; MC_WIRE_ACK_DELAY_MS before either reply
//   recv   PATH by flood -> store out_path, take an ACK from extra, then send a
//          PATH with no extra back DIRECT along the received out_path
//   ack    match the first 4 bytes against the expected ACK of each pending DM
// Not supported (documented, caller drops): CLI_DATA / CLI_COMMAND text,
// REQ / RESPONSE / ANON_REQ (room/repeater login), MULTIPART other than ACK, TRACE.

/**
 * @brief ECDH shared secret (orlp ed25519_key_exchange: Edwards -> Montgomery,
 *        X25519 with the clamped private scalar). Symmetric between the peers.
 *        ~0.7 KB of stack; run on lora_task, cache per contact.
 *
 * @param [out] secret   32-byte secret (AES key = first 16, HMAC key = all 32)
 * @param [in]  peer_pub Peer's Ed25519 public key
 * @param [in]  my_prv   Our 64-byte private key
 *
 * @returns false if @p peer_pub is all zero or the result is all zero
 *          (small-order key: never use it)
 */
bool mc_wire_dm_secret(uint8_t secret[32], const uint8_t peer_pub[32], const uint8_t my_prv[64]);

/**
 * @brief ACK value = SHA256(data[0..len) | pub)[0..4)
 *
 * PLAIN text: data = ts | flags | text (no NUL), pub = the SENDER's key (the
 * sender with its own key, the receiver with the sender's).
 */
bool mc_wire_ack_value(const uint8_t *data, size_t len, const uint8_t pub[32],
                       uint8_t ack[MC_WIRE_ACK_SIZE]);

/**
 * @brief Peek dest/src hashes of a TXT_MSG / PATH / REQ / RESPONSE payload
 *
 * @returns false if the payload is too short to carry MAC + data (len <= 4)
 */
bool mc_wire_dm_hashes(const uint8_t *payload, size_t len, uint8_t *dest_hash, uint8_t *src_hash);

/**
 * @brief Build a TXT_MSG payload (PLAIN text, MeshCore composeMsgPacket)
 *
 * Plaintext: ts u32 | (attempt & 3) | text, plus 0x00 | attempt when attempt > 3.
 *
 * @param [out] out       Payload buffer
 * @param [in]  cap       Capacity of @p out
 * @param [in]  secret    Shared secret with the recipient
 * @param [in]  dest_hash Recipient pub[0]
 * @param [in]  src_hash  Our pub[0]
 * @param [in]  ts        Timestamp (unique per message; retries reuse it)
 * @param [in]  attempt   0 for the first send, +1 per retry (> 3 uses the tail byte)
 * @param [in]  text      Valid UTF-8, no NUL or control chars but \t \n \r
 * @param [in]  text_len  1..160 (1..158 when attempt > 3)
 * @param [in]  my_pub    Our public key (ACK input)
 * @param [out] ack       Expected ACK value
 *
 * @returns Payload length, 0 on failure (bad text, too long, crypto)
 */
size_t mc_wire_txt_msg_build(uint8_t *out, size_t cap, const uint8_t secret[32],
                             uint8_t dest_hash, uint8_t src_hash, uint32_t ts, uint8_t attempt,
                             const uint8_t *text, size_t text_len, const uint8_t my_pub[32],
                             uint8_t ack[MC_WIRE_ACK_SIZE]);

/**
 * @brief Verify and decrypt a TXT_MSG / PATH / REQ / RESPONSE payload
 *        (dest_hash | src_hash | MAC2 | ciphertext) with one candidate secret
 *
 * @param [in]  secret      Shared secret of a contact whose pub[0] == src_hash
 * @param [in]  payload     Packet payload
 * @param [in]  len         Payload length
 * @param [out] scratch     Plaintext + terminator (MC_WIRE_SCRATCH_SIZE always fits)
 * @param [in]  scratch_cap Capacity of @p scratch
 *
 * @returns Plaintext length (scratch[len] = 0), 0 if the MAC fails / invalid
 */
size_t mc_wire_dm_open(const uint8_t secret[32], const uint8_t *payload, size_t len,
                       uint8_t *scratch, size_t scratch_cap);

/**
 * @brief Decoded TXT_MSG plaintext
 */
typedef struct {
    uint32_t       timestamp;  // Sender clock
    uint8_t        txt_type;   // MC_WIRE_TXT_TYPE_PLAIN or _SIGNED_PLAIN
    uint8_t        attempt;    // flags & 3, or the extended attempt byte (>= 4)
    const uint8_t *signer;     // SIGNED_PLAIN: 4-byte pub prefix of the author, else NULL
    const char    *text;       // Up to the first NUL (points into plaintext)
    size_t         text_len;
    uint8_t        ack[MC_WIRE_ACK_PAYLOAD_LEN]; // ACK payload / PATH extra to send back
    uint8_t        ack_len;    // 6 (PLAIN: value | attempt byte | random) or 4 (SIGNED_PLAIN)
} mc_wire_dm_msg_t;

/**
 * @brief Validate and parse a TXT_MSG plaintext exactly as MeshCore BaseChatMesh:
 *        len > 5, text (offset 5, or 9 for SIGNED_PLAIN) valid UTF-8 with only
 *        zero padding after the first NUL (one extended-attempt byte allowed),
 *        then the ACK to return. CLI_DATA / CLI_COMMAND / unknown types: false.
 *
 * @param [in]  plain      Plaintext from mc_wire_dm_open() (terminated at plain[len])
 * @param [in]  len        Plaintext length
 * @param [in]  sender_pub Sender's public key (PLAIN ACK input)
 * @param [in]  my_pub     Our public key (SIGNED_PLAIN ACK input)
 * @param [out] out        Message + ACK (ack[5] is random)
 *
 * @returns true if MeshCore would deliver it and ACK it
 */
bool mc_wire_txt_msg_parse(const uint8_t *plain, size_t len, const uint8_t sender_pub[32],
                           const uint8_t my_pub[32], mc_wire_dm_msg_t *out);

/**
 * @brief Read the ACK value of an ACK payload (len >= 4)
 */
bool mc_wire_ack_parse(const uint8_t *payload, size_t len, uint8_t ack[MC_WIRE_ACK_SIZE]);

/**
 * @brief Read the ACK value of a MULTIPART payload carrying an ACK
 *        (payload[0] low nibble ACK, len >= 5)
 */
bool mc_wire_multi_ack_parse(const uint8_t *payload, size_t len, uint8_t ack[MC_WIRE_ACK_SIZE]);

/**
 * @brief Build a PATH payload (MeshCore createPathReturn)
 *
 * Plaintext: path_len | path | extra_type | extra; with no extra, 0xFF | 4
 * random bytes keep the packet hash unique.
 *
 * @param [out] out        Payload buffer
 * @param [in]  cap        Capacity of @p out
 * @param [in]  secret     Shared secret with the recipient
 * @param [in]  dest_hash  Recipient pub[0]
 * @param [in]  src_hash   Our pub[0]
 * @param [in]  path_len   Raw path_len of the route from the recipient to us (the
 *                         received packet's path_len; must be valid)
 * @param [in]  path       Its path bytes
 * @param [in]  extra_type MC_WIRE_PAYLOAD_ACK etc. (ignored when @p extra_len is 0)
 * @param [in]  extra      Extra bytes (an ACK from mc_wire_dm_msg_t.ack)
 * @param [in]  extra_len  0 for a bare return path
 *
 * @returns Payload length, 0 on failure
 */
size_t mc_wire_path_build(uint8_t *out, size_t cap, const uint8_t secret[32],
                          uint8_t dest_hash, uint8_t src_hash, uint8_t path_len,
                          const uint8_t *path, uint8_t extra_type,
                          const uint8_t *extra, size_t extra_len);

/**
 * @brief Decoded PATH plaintext
 */
typedef struct {
    uint8_t        path_len;   // Raw path_len: our out_path to the sender
    uint8_t        path_bytes; // mc_wire_path_byte_len(path_len)
    const uint8_t *path;       // Points into plaintext
    uint8_t        extra_type; // Low nibble only; 0x0F = dummy (no extra)
    const uint8_t *extra;      // Points into plaintext
    uint8_t        extra_len;  // Remainder, may include zero padding
} mc_wire_path_t;

/**
 * @brief Parse a PATH plaintext (rejects an invalid path_len or a path that
 *        leaves no room for extra_type)
 *
 * @param [in]  plain Plaintext from mc_wire_dm_open()
 * @param [in]  len   Plaintext length
 * @param [out] out   Fields
 *
 * @returns true if well formed
 */
bool mc_wire_path_parse(const uint8_t *plain, size_t len, mc_wire_path_t *out);

/**
 * @brief ACK value carried in a PATH's extra (extra_type ACK, extra_len >= 4)
 *
 * @returns true if @p p carries an ACK
 */
bool mc_wire_path_ack(const mc_wire_path_t *p, uint8_t ack[MC_WIRE_ACK_SIZE]);

/**
 * @brief How long to wait for a DM's ACK (companion timeouts)
 *
 * @param [in] airtime_ms   Time on air of the TXT_MSG frame
 * @param [in] out_path_len MC_WIRE_OUT_PATH_UNKNOWN (flood) or the direct path_len
 *
 * @returns Timeout in ms: flood 500 + 16 * airtime; direct
 *          500 + (6 * airtime + 250) * (hops + 1)
 */
uint32_t mc_wire_dm_timeout_ms(uint32_t airtime_ms, uint8_t out_path_len);

// ── UTF-8 + hex helpers (MeshCore UTF8Helpers.h) ───────────────────────────

/**
 * @brief Longest prefix of whole, valid UTF-8 sequences within @p max_bytes,
 *        stopping at a NUL (validUtf8PrefixLength)
 */
size_t mc_wire_utf8_prefix_len(const uint8_t *s, size_t len, size_t max_bytes);

/**
 * @brief MeshCore isValidUtf8TextAndPadding: valid UTF-8 without control
 *        chars (except \t \n \r) up to the first NUL, then only zero bytes,
 *        except one byte >= 4 and != 0xFF right after the NUL
 */
bool mc_wire_utf8_text_valid(const uint8_t *data, size_t len);

/**
 * @brief Largest length <= @p max that does not split a UTF-8 sequence
 */
size_t mc_wire_utf8_clamp(const uint8_t *s, size_t len, size_t max);

/**
 * @brief Lowercase hex of @p n bytes, NUL-terminated
 *
 * @returns Chars written (excluding NUL), 0 if @p cap < 2 * n + 1
 */
size_t mc_wire_hex(char *out, size_t cap, const uint8_t *in, size_t n);

#endif // LORA_MESHCORE_WIRE_H
