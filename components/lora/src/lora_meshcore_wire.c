// MeshCore wire format, client role. Pure C (no RTOS / radio / NVS) so it
// builds and unit-tests on the host. Byte layouts and accept/reject rules
// mirror MeshCore a2921870: Dispatcher.cpp (framing), Packet.cpp (hash),
// Utils.cpp (encrypt-then-MAC), Mesh.cpp (datagrams, adverts, PATH),
// BaseChatMesh.cpp (text, ACK), AdvertDataHelpers.cpp, UTF8Helpers.h,
// TransportKeyStore.cpp / RegionMap.cpp (scope codes). API in the header.

#include <string.h>

#include "ed25519.h" // orlp Ed25519: keypair, sign, verify, key exchange

#include "lora_mesh_crypto.h" // SHA-256, HMAC-SHA256, AES-128-ECB, RNG
#include "lora_meshcore_wire.h"

// Public channel secret (base64 izOH6cXN6mrJ5e26oRXNcg==), channel hash 0x11
const uint8_t mc_wire_public_secret[16] = {
    0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a,
    0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72,
};

// Ed25519 group order L, little-endian
static const uint8_t k_ed25519_l[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
    0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
};

// MeshCore's fixed test client keypair (Identity.cpp validatePrivateKey)
static const uint8_t k_test_prv[64] = {
    0x70, 0x65, 0xe1, 0x8f, 0xd9, 0xfa, 0xbb, 0x70, 0xc1, 0xed, 0x90, 0xdc, 0xa1, 0x99, 0x07, 0xde,
    0x69, 0x8c, 0x88, 0xb7, 0x09, 0xea, 0x14, 0x6e, 0xaf, 0xd9, 0x3d, 0x9b, 0x83, 0x0c, 0x7b, 0x60,
    0xc4, 0x68, 0x11, 0x93, 0xc7, 0x9b, 0xbc, 0x39, 0x94, 0x5b, 0xa8, 0x06, 0x41, 0x04, 0xbb, 0x61,
    0x8f, 0x8f, 0xd7, 0xa8, 0x4a, 0x0a, 0xf6, 0xf5, 0x70, 0x33, 0xd6, 0xe8, 0xdd, 0xcd, 0x64, 0x71,
};
// Public half of the test keypair
static const uint8_t k_test_pub[32] = {
    0x1e, 0xc7, 0x71, 0x75, 0xb0, 0x91, 0x8e, 0xd2, 0x06, 0xf9, 0xae, 0x04, 0xec, 0x13, 0x6d, 0x6d,
    0x5d, 0x43, 0x15, 0xbb, 0x26, 0x30, 0x54, 0x27, 0xf6, 0x45, 0xb4, 0x92, 0xe9, 0x35, 0x0c, 0x10,
};

// createPathReturn: path + extra + 5 must fit MAX_PACKET_PAYLOAD - 2 - one block
#define MC_WIRE_MAX_COMBINED_PATH (MC_WIRE_MAX_PACKET_PAYLOAD - 2 - MC_WIRE_CIPHER_BLOCK_SIZE)

// Largest plaintext any datagram can carry (padded): 184 - 2 MAC - hashes, rounded down
#define MC_WIRE_MAX_PLAIN 176

// ── Small helpers ──────────────────────────────────────────────────────────

// Read a little-endian u16
static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

// Read a little-endian u32
static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Write a little-endian u16
static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

// Write a little-endian u32
static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// True if all n bytes are zero (scans every byte, no early exit)
static bool all_zero(const uint8_t *p, size_t n)
{
    uint8_t acc = 0;
    for (size_t i = 0; i < n; i++) {
        acc |= p[i];
    }
    return acc == 0;
}

// Zero a buffer through a volatile pointer so the store is not optimized away
static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) {
        *v++ = 0;
    }
}

// Length of one valid UTF-8 sequence at s (UTF8Helpers.h validUtf8PrefixLength
// rules: no overlongs, no surrogates, <= U+10FFFF), 0 if invalid or truncated
static size_t utf8_seq(const uint8_t *s, size_t avail)
{
    if (avail == 0) {
        return 0;
    }
    uint8_t f = s[0];
    size_t n;
    // Sequence length from the lead byte; 0x80..0xC1 and 0xF5..0xFF never lead
    if (f <= 0x7F) {
        n = 1;
    } else if (f >= 0xC2 && f <= 0xDF) {
        n = 2;
    } else if (f >= 0xE0 && f <= 0xEF) {
        n = 3;
    } else if (f >= 0xF0 && f <= 0xF4) {
        n = 4;
    } else {
        return 0;
    }
    if (n > avail) { // Truncated sequence
        return 0;
    }
    // Every trailing byte must be 10xxxxxx
    for (size_t i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            return 0;
        }
    }
    // Reject overlong 3-byte forms (E0 80..9F) and surrogates (ED A0..BF)
    if (n == 3 && ((f == 0xE0 && s[1] < 0xA0) || (f == 0xED && s[1] > 0x9F))) {
        return 0;
    }
    // Reject overlong 4-byte forms (F0 80..8F) and code points above U+10FFFF
    if (n == 4 && ((f == 0xF0 && s[1] < 0x90) || (f == 0xF4 && s[1] > 0x8F))) {
        return 0;
    }
    return n;
}

// Whitespace trimmed around portal key input
static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Hex digit value (either case), -1 if not a hex digit
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// Strict hex: even length, every char a hex digit. Returns bytes, 0 on error.
static size_t hex_decode(const char *s, size_t n, uint8_t *out, size_t cap)
{
    if (n == 0 || (n & 1) != 0 || n / 2 > cap) { // Empty, odd length or too big for out
        return 0;
    }
    // Two hex chars per byte, high nibble first
    for (size_t i = 0; i < n; i += 2) {
        int hi = hex_val(s[i]);
        int lo = hex_val(s[i + 1]);
        if (hi < 0 || lo < 0) {
            return 0;
        }
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    return n / 2;
}

// Standard and URL-safe alphabets
static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+' || c == '-') { // '-' is the URL-safe 62
        return 62;
    }
    if (c == '/' || c == '_') { // '_' is the URL-safe 63
        return 63;
    }
    return -1;
}

// Base64 with optional padding; rejects bad chars, bad padding and non-zero
// leftover bits. Returns bytes, 0 on error.
static size_t b64_decode(const char *s, size_t n, uint8_t *out, size_t cap)
{
    // Strip up to two trailing '=' pad chars
    size_t pad = 0;
    while (n > 0 && s[n - 1] == '=' && pad < 2) {
        n--;
        pad++;
    }
    // Padding must complete a 4-char group; a 1-char tail or empty input is invalid
    if ((pad > 0 && ((n + pad) % 4) != 0) || (n % 4) == 1 || n == 0) {
        return 0;
    }
    // 3 bytes per full group, plus 1 or 2 from a 2- or 3-char tail
    size_t out_len = (n / 4) * 3 + ((n % 4) == 0 ? 0 : (n % 4) - 1);
    if (out_len > cap) {
        return 0;
    }
    uint32_t acc = 0; // Bits not yet emitted
    unsigned bits = 0; // Count of bits held in acc
    size_t o = 0;
    // 6 bits in per char, one byte out whenever 8 are held
    for (size_t i = 0; i < n; i++) {
        int v = b64_val(s[i]);
        if (v < 0) {
            return 0;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
            acc &= (1u << bits) - 1u; // Keep only the leftover bits
        }
    }
    if (acc != 0) {
        return 0; // Non-canonical tail bits
    }
    return o;
}

// UTF-16 code units of s[0..n) as a JS TextDecoder would count them
// (invalid bytes count 1 each: close enough for the 1..49 split window)
static size_t utf16_units(const uint8_t *s, size_t n)
{
    size_t off = 0;
    size_t units = 0;
    while (off < n) {
        size_t k = utf8_seq(s + off, n - off);
        if (k == 0) { // Invalid byte counts as one unit
            units++;
            off++;
        } else {
            units += (k == 4) ? 2 : 1; // 4-byte sequence = surrogate pair
            off += k;
        }
    }
    return units;
}

// ── Framing ────────────────────────────────────────────────────────────────

bool mc_wire_path_len_valid(uint8_t path_len)
{
    uint8_t size = mc_wire_path_hash_size(path_len);
    if (size == 4) {
        return false; // Reserved
    }
    // hash_count * hash_size must fit the 64-byte path cap
    return (size_t)mc_wire_path_hash_count(path_len) * size <= MC_WIRE_MAX_PATH_SIZE;
}

size_t mc_wire_path_byte_len(uint8_t path_len)
{
    if (!mc_wire_path_len_valid(path_len)) { // Reserved hash size or path over 64 bytes
        return 0;
    }
    return (size_t)mc_wire_path_hash_count(path_len) * mc_wire_path_hash_size(path_len);
}

bool mc_wire_pkt_parse(const uint8_t *raw, size_t len, mc_wire_pkt_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out)); // Rejected frames leave no stale fields
    if (raw == NULL || len < 2 || len > MC_WIRE_MAX_TRANS_UNIT) { // Header + path_len at minimum
        return false;
    }

    // Header byte; only payload version 1 (bits 6-7 = 0) is accepted
    size_t i = 0; // Read offset into raw
    uint8_t hdr = raw[i++];
    if (((hdr >> MC_WIRE_PH_VER_SHIFT) & MC_WIRE_PH_VER_MASK) != MC_WIRE_PAYLOAD_VER_1) {
        return false;
    }
    uint8_t route = hdr & MC_WIRE_PH_ROUTE_MASK; // Bits 0-1
    uint16_t tc0 = 0; // Codes stay 0 on routes without them
    uint16_t tc1 = 0;
    // Transport routes carry two u16 LE codes before path_len
    if (MC_WIRE_ROUTE_HAS_TC(route)) {
        if (len < i + 4 + 1) {
            return false; // Codes + path_len
        }
        tc0 = rd_le16(raw + i);
        tc1 = rd_le16(raw + i + 2);
        i += 4;
    }
    // i < len here: len >= 2 (i == 1) or len >= 6 (i == 5)
    uint8_t path_len = raw[i++];
    if ((path_len >> 6) == 3) {
        return false; // Reserved hash size
    }
    // Path must fit the 64-byte cap and the bytes left in the frame
    size_t plen = (size_t)mc_wire_path_hash_count(path_len) * mc_wire_path_hash_size(path_len);
    if (plen > MC_WIRE_MAX_PATH_SIZE || plen > len - i) {
        return false;
    }
    const uint8_t *path = raw + i; // Points into the caller's frame
    i += plen;
    size_t payload_len = len - i; // Payload runs to the end of the frame
    if (payload_len > MC_WIRE_MAX_PACKET_PAYLOAD) {
        return false;
    }

    // Write out only after every check has passed
    out->header      = hdr;
    out->route       = route;
    out->type        = (uint8_t)((hdr >> MC_WIRE_PH_TYPE_SHIFT) & MC_WIRE_PH_TYPE_MASK); // Bits 2-5
    out->tc[0]       = tc0;
    out->tc[1]       = tc1;
    out->path_len    = path_len;
    out->hash_size   = mc_wire_path_hash_size(path_len);
    out->hash_count  = mc_wire_path_hash_count(path_len);
    out->path_bytes  = (uint8_t)plen;
    out->path        = path;
    out->payload     = raw + i;
    out->payload_len = (uint8_t)payload_len; // <= 184, fits u8
    return true;
}

size_t mc_wire_pkt_serialize(uint8_t *out, size_t cap, uint8_t route, uint8_t type,
                             const uint16_t tc[2], uint8_t path_len, const uint8_t *path,
                             const uint8_t *payload, size_t payload_len)
{
    // Refuse out-of-range route/type and the reserved types 0x0C..0x0E
    if (out == NULL || route > MC_WIRE_PH_ROUTE_MASK || type > MC_WIRE_PH_TYPE_MASK ||
        (type >= 0x0C && type <= 0x0E)) {
        return 0;
    }
    if (!mc_wire_path_len_valid(path_len) || payload_len > MC_WIRE_MAX_PACKET_PAYLOAD) {
        return 0;
    }
    size_t plen = mc_wire_path_byte_len(path_len);
    if ((plen > 0 && path == NULL) || (payload_len > 0 && payload == NULL)) { // NULL only for empty parts
        return 0;
    }
    bool has_tc = MC_WIRE_ROUTE_HAS_TC(route); // Routes 0 and 3 carry transport codes
    size_t n = 1 + (has_tc ? 4 : 0) + 1 + plen + payload_len; // <= 254
    if (n > MC_WIRE_MAX_TRANS_UNIT || n > cap) { // Fits a 255-byte frame and the caller's buffer
        return 0;
    }

    // header | [tc0 | tc1] | path_len | path | payload
    size_t i = 0;
    out[i++] = MC_WIRE_HEADER(route, type); // Version bits 0 (v1)
    if (has_tc) {
        wr_le16(out + i, tc != NULL ? tc[0] : 0); // NULL tc sends 0, 0
        wr_le16(out + i + 2, tc != NULL ? tc[1] : 0);
        i += 4;
    }
    out[i++] = path_len;
    if (plen > 0) {
        memcpy(out + i, path, plen);
        i += plen;
    }
    if (payload_len > 0) {
        memcpy(out + i, payload, payload_len);
        i += payload_len;
    }
    return i;
}

bool mc_wire_pkt_hash(uint8_t type, uint8_t path_len, const uint8_t *payload, size_t payload_len,
                      uint8_t out[MC_WIRE_MAX_HASH_SIZE])
{
    if (out == NULL || (payload == NULL && payload_len > 0)) {
        return false;
    }
    uint8_t pre[3]; // type [| path_len u16 LE for TRACE]
    size_t pre_len = 0;
    pre[pre_len++] = type & MC_WIRE_PH_TYPE_MASK;
    if ((type & MC_WIRE_PH_TYPE_MASK) == MC_WIRE_PAYLOAD_TRACE) {
        pre[pre_len++] = path_len; // Packet::path_len is a uint16_t: hashed as 2 bytes LE
        pre[pre_len++] = 0;
    }
    uint8_t h[32];
    // SHA256(prefix | payload): route, transport codes and path never enter it
    if (!lora_mesh_sha256(pre, pre_len, payload, payload_len, h)) {
        return false;
    }
    memcpy(out, h, MC_WIRE_MAX_HASH_SIZE); // Truncated to 8 bytes (dedup key)
    return true;
}

// ── Region scope ───────────────────────────────────────────────────────────

bool mc_wire_region_key(const char *name, uint8_t key[16])
{
    if (name == NULL || key == NULL) {
        return false;
    }
    size_t n = strnlen(name, MC_WIRE_REGION_NAME_MAX + 1); // One past the cap detects too-long names
    if (n == 0 || n > MC_WIRE_REGION_NAME_MAX || name[0] == '$') {
        return false; // '$' regions carry private keys, never derived
    }
    if (n == 1 && (name[0] == '#' || name[0] == '*')) { // Bare '#' or '*' is not a region
        return false;
    }
    // No control characters
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)name[i];
        if (c < 0x20 || c == 0x7F) { // Control char or DEL
            return false;
        }
    }
    static const uint8_t hash_char = '#'; // Prepended when the name lacks one
    uint8_t h[32];
    // Key = SHA256('#' + name) whether or not the '#' was typed
    bool ok = (name[0] == '#')
                  ? lora_mesh_sha256((const uint8_t *)name, n, NULL, 0, h)
                  : lora_mesh_sha256(&hash_char, 1, (const uint8_t *)name, n, h);
    if (!ok) {
        return false;
    }
    memcpy(key, h, 16); // First 16 bytes
    return true;
}

uint16_t mc_wire_transport_code(const uint8_t key[16], uint8_t type,
                                const uint8_t *payload, size_t payload_len)
{
    if (key == NULL || payload_len > MC_WIRE_MAX_PACKET_PAYLOAD || (payload == NULL && payload_len > 0)) {
        return 0;
    }
    uint8_t msg[1 + MC_WIRE_MAX_PACKET_PAYLOAD]; // type | payload
    msg[0] = type & MC_WIRE_PH_TYPE_MASK;
    if (payload_len > 0) {
        memcpy(msg + 1, payload, payload_len);
    }
    // HMAC-SHA256 keyed with the 16-byte region key
    uint8_t mac[32];
    if (!lora_mesh_hmac_sha256(key, 16, msg, 1 + payload_len, mac)) {
        return 0;
    }
    uint16_t code = rd_le16(mac); // First 2 MAC bytes, LE
    if (code == 0x0000) {
        code = 0x0001; // 0000 and FFFF are reserved
    } else if (code == 0xFFFF) {
        code = 0xFFFE;
    }
    return code;
}

// ── Channels ───────────────────────────────────────────────────────────────

bool mc_wire_channel_set(mc_wire_channel_t *ch, const uint8_t *secret, size_t len)
{
    if (ch == NULL || secret == NULL || (len != 16 && len != 32)) {
        return false;
    }
    mc_wire_channel_t c; // Built locally: ch is untouched on failure
    // Copy into a zeroed 32 bytes: a 16-byte secret is zero-extended
    memset(&c, 0, sizeof(c));
    memcpy(c.secret, secret, len);
    if (all_zero(c.secret, sizeof(c.secret))) { // All-zero secret refused
        return false;
    }
    c.key_len = all_zero(c.secret + 16, 16) ? 16 : 32; // setChannel rule
    // Channel hash = SHA256(secret[0..key_len))[0]
    uint8_t h[32];
    if (!lora_mesh_sha256(c.secret, c.key_len, NULL, 0, h)) {
        return false;
    }
    c.hash = h[0];
    *ch = c;
    return true;
}

bool mc_wire_hashtag_secret(const char *name, uint8_t out[16])
{
    if (name == NULL || out == NULL || name[0] != '#' || name[1] == '\0') { // Needs '#' plus at least one char
        return false;
    }
    // Secret = SHA256(name, '#' included)[0..16)
    uint8_t h[32];
    if (!lora_mesh_sha256((const uint8_t *)name, strlen(name), NULL, 0, h)) {
        return false;
    }
    memcpy(out, h, 16);
    return true;
}

mc_wire_key_result_t mc_wire_channel_from_input(mc_wire_channel_t *ch, const char *name,
                                                const char *key)
{
    if (ch == NULL) {
        return MC_WIRE_KEY_FAIL;
    }
    const char *k = (key != NULL) ? key : ""; // NULL key = empty
    size_t n = strnlen(k, 129); // Scan one past the 128-char limit
    if (n > 128) {
        return MC_WIRE_KEY_BAD_FORMAT; // Never a key, even with whitespace
    }
    // Trim surrounding whitespace
    while (n > 0 && is_space(k[0])) {
        k++;
        n--;
    }
    while (n > 0 && is_space(k[n - 1])) {
        n--;
    }

    uint8_t buf[32]; // Decoded secret (wiped after use)
    size_t got = 0;
    if (n == 0) { // No key: derive one from a #hashtag name
        if (name == NULL || name[0] != '#' || name[1] == '\0') { // Only a #hashtag name implies a key
            return MC_WIRE_KEY_MISSING;
        }
        if (!mc_wire_hashtag_secret(name, buf)) {
            return MC_WIRE_KEY_FAIL;
        }
        got = 16; // Hashtag keys are always 16 bytes
    } else {
        // Try hex for 32/64 chars, then base64
        if (n == 32 || n == 64) {
            got = hex_decode(k, n, buf, sizeof(buf)); // 0 if any char is not hex
        }
        if (got == 0) {
            got = b64_decode(k, n, buf, sizeof(buf));
        }
        if (got != 16 && got != 32) { // Only 16- or 32-byte secrets
            wipe(buf, sizeof(buf)); // May hold a partial decode
            return MC_WIRE_KEY_BAD_FORMAT;
        }
        if (all_zero(buf, got)) { // Refuse a null key
            return MC_WIRE_KEY_ZERO;
        }
    }
    bool ok = mc_wire_channel_set(ch, buf, got); // Writes ch only on success
    wipe(buf, sizeof(buf));
    return ok ? MC_WIRE_KEY_OK : MC_WIRE_KEY_FAIL;
}

bool mc_wire_channel_public(mc_wire_channel_t *ch)
{
    return mc_wire_channel_set(ch, mc_wire_public_secret, sizeof(mc_wire_public_secret));
}

size_t mc_wire_channel_key_hex(const mc_wire_channel_t *ch, char *out, size_t cap)
{
    if (ch == NULL || (ch->key_len != 16 && ch->key_len != 32)) { // Unset or corrupt channel
        if (out != NULL && cap > 0) { // Leave an empty string
            out[0] = '\0';
        }
        return 0;
    }
    return mc_wire_hex(out, cap, ch->secret, ch->key_len);
}

// ── Encrypt-then-MAC core ──────────────────────────────────────────────────

size_t mc_wire_encrypt_then_mac(const uint8_t secret[32], const uint8_t *plain, size_t plain_len,
                                uint8_t *out, size_t cap)
{
    if (secret == NULL || plain == NULL || out == NULL || plain_len == 0 ||
        plain_len > MC_WIRE_MAX_PLAIN) {
        return 0;
    }
    // Round up to whole AES blocks
    size_t ct_len = (plain_len + MC_WIRE_CIPHER_BLOCK_SIZE - 1) & ~(size_t)(MC_WIRE_CIPHER_BLOCK_SIZE - 1);
    if (cap < MC_WIRE_CIPHER_MAC_SIZE + ct_len) { // MAC2 + ciphertext
        return 0;
    }
    uint8_t padded[MC_WIRE_MAX_PLAIN]; // Padded copy of plain
    memset(padded, 0, ct_len); // Last block zero-padded, no length field
    memcpy(padded, plain, plain_len);
    // AES-128-ECB with secret[0..16), ciphertext after the 2 MAC bytes
    bool ok = lora_mesh_aes128_ecb(secret, true, padded, out + MC_WIRE_CIPHER_MAC_SIZE, ct_len);
    wipe(padded, ct_len); // Plaintext copy off the stack
    // MAC = HMAC-SHA256(all 32 secret bytes, ciphertext), first 2 bytes kept
    uint8_t mac[32];
    if (!ok || !lora_mesh_hmac_sha256(secret, 32, out + MC_WIRE_CIPHER_MAC_SIZE, ct_len, mac)) {
        return 0;
    }
    out[0] = mac[0];
    out[1] = mac[1];
    return MC_WIRE_CIPHER_MAC_SIZE + ct_len;
}

size_t mc_wire_mac_then_decrypt(const uint8_t secret[32], const uint8_t *src, size_t src_len,
                                uint8_t *out, size_t cap)
{
    if (secret == NULL || src == NULL || out == NULL || src_len <= MC_WIRE_CIPHER_MAC_SIZE) {
        return 0;
    }
    size_t ct_len = src_len - MC_WIRE_CIPHER_MAC_SIZE;
    // Whole blocks only, and room for the terminator
    if ((ct_len % MC_WIRE_CIPHER_BLOCK_SIZE) != 0 || ct_len > MC_WIRE_MAX_PLAIN || cap < ct_len + 1) {
        return 0;
    }
    // Check the MAC over the ciphertext before decrypting
    uint8_t mac[32];
    if (!lora_mesh_hmac_sha256(secret, 32, src + MC_WIRE_CIPHER_MAC_SIZE, ct_len, mac)) {
        return 0;
    }
    // 2-byte compare, constant time
    if (((mac[0] ^ src[0]) | (mac[1] ^ src[1])) != 0) {
        return 0;
    }
    if (!lora_mesh_aes128_ecb(secret, false, src + MC_WIRE_CIPHER_MAC_SIZE, out, ct_len)) {
        wipe(out, ct_len); // Don't leave partial plaintext
        return 0;
    }
    out[ct_len] = 0; // MeshCore data[len] = 0: the block may hold no NUL
    return ct_len;
}

// ── GRP_TXT ────────────────────────────────────────────────────────────────

size_t mc_wire_grp_text_max(const char *sender)
{
    size_t prefix = (sender != NULL ? strnlen(sender, MC_WIRE_MAX_TEXT_LEN) : 0) + 2; // Sender plus ': '
    return prefix >= MC_WIRE_MAX_TEXT_LEN ? 0 : MC_WIRE_MAX_TEXT_LEN - prefix;
}

size_t mc_wire_grp_text_compose(uint8_t *out, size_t cap, const char *sender,
                                const uint8_t *msg, size_t msg_len)
{
    if (out == NULL || sender == NULL || (msg == NULL && msg_len > 0)) {
        return 0;
    }
    size_t s = strnlen(sender, MC_WIRE_MAX_TEXT_LEN); // Sender bytes, capped at the text limit
    size_t prefix = s + 2; // "<sender>: "
    if (prefix > MC_WIRE_MAX_TEXT_LEN) { // Sender + ': ' overflows the text cap
        return 0;
    }
    // Truncate at an embedded NUL
    if (msg_len > 0) {
        const uint8_t *nul = memchr(msg, 0, msg_len);
        if (nul != NULL) {
            msg_len = (size_t)(nul - msg); // Receivers stop at the first NUL anyway
        }
    }
    // Fit the message in what the prefix leaves, on a UTF-8 boundary
    size_t m = mc_wire_utf8_clamp(msg, msg_len, MC_WIRE_MAX_TEXT_LEN - prefix);
    if (prefix + m > cap) {
        return 0;
    }
    // Write sender, ': ', then the message (not NUL-terminated)
    memcpy(out, sender, s);
    out[s] = ':';
    out[s + 1] = ' ';
    if (m > 0) {
        memcpy(out + prefix, msg, m);
    }
    return prefix + m;
}

size_t mc_wire_grp_txt_build(uint8_t *out, size_t cap, const mc_wire_channel_t *ch,
                             uint32_t ts, uint8_t flags, const uint8_t *text, size_t text_len)
{
    if (out == NULL || ch == NULL || cap < 1 || (ch->key_len != 16 && ch->key_len != 32) ||
        (text == NULL && text_len > 0) || text_len > MC_WIRE_MAX_TEXT_LEN) {
        return 0;
    }
    uint8_t plain[5 + MC_WIRE_MAX_TEXT_LEN]; // ts u32 | flags | text
    wr_le32(plain, ts);
    plain[4] = flags;
    if (text_len > 0) {
        memcpy(plain + 5, text, text_len);
    }
    // Encrypt after the 1-byte channel hash
    size_t n = mc_wire_encrypt_then_mac(ch->secret, plain, 5 + text_len, out + 1, cap - 1);
    if (n == 0) {
        return 0;
    }
    out[0] = ch->hash; // Receivers match this before trying the MAC
    return 1 + n;
}

size_t mc_wire_grp_open(const mc_wire_channel_t *ch, const uint8_t *payload, size_t len,
                        uint8_t *scratch, size_t scratch_cap)
{
    if (ch == NULL || payload == NULL || scratch == NULL || (ch->key_len != 16 && ch->key_len != 32)) {
        return 0;
    }
    if (len <= 1 + MC_WIRE_CIPHER_MAC_SIZE || len > MC_WIRE_MAX_PACKET_PAYLOAD) {
        return 0; // Mesh.cpp: hash + MAC + at least one data byte
    }
    if (payload[0] != ch->hash) { // Not this channel: skip the MAC work
        return 0;
    }
    // MAC2 | ciphertext follow the hash byte
    return mc_wire_mac_then_decrypt(ch->secret, payload + 1, len - 1, scratch, scratch_cap);
}

bool mc_wire_grp_txt_parse(const uint8_t *plain, size_t len, mc_wire_grp_msg_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (plain == NULL || len < 5) { // ts + flags at minimum
        return false;
    }
    uint8_t flags = plain[4]; // txt_type << 2 | attempt
    if ((flags >> 2) != MC_WIRE_TXT_TYPE_PLAIN) {
        return false; // BaseChatMesh drops other txt_types; attempt bits are ignored
    }
    const uint8_t *t = plain + 5; // Text after ts + flags
    size_t tl = len - 5;
    const uint8_t *nul = (tl > 0) ? memchr(t, 0, tl) : NULL; // Text ends at the first NUL (zero padding)
    out->timestamp = rd_le32(plain);
    out->flags     = flags;
    out->attempt   = flags & 3;
    out->text      = (const char *)t;
    out->text_len  = (nul != NULL) ? (size_t)(nul - t) : tl;
    return true;
}

bool mc_wire_grp_txt_open(const mc_wire_channel_t *ch, const uint8_t *payload, size_t len,
                          uint8_t *scratch, size_t scratch_cap, mc_wire_grp_msg_t *out)
{
    size_t n = mc_wire_grp_open(ch, payload, len, scratch, scratch_cap);
    if (n == 0) {
        if (out != NULL) { // Same zeroed out as a parse failure
            memset(out, 0, sizeof(*out));
        }
        return false;
    }
    return mc_wire_grp_txt_parse(scratch, n, out);
}

bool mc_wire_split_sender(const char *text, size_t len, size_t *sender_len, size_t *msg_ofs)
{
    if (text == NULL || sender_len == NULL || msg_ofs == NULL) {
        return false;
    }
    const uint8_t *s = (const uint8_t *)text;
    size_t k = 0;
    // k = offset of the first ': '
    while (k + 1 < len && !(s[k] == ':' && s[k + 1] == ' ')) {
        k++;
    }
    if (k + 1 >= len) {
        return false; // No ": "
    }
    size_t units = utf16_units(s, k); // Sender length as JS counts it
    if (units < 1 || units >= 50) { // Sender must be 1..49 UTF-16 units
        return false;
    }
    // Sender may not contain ':', '[' or ']'
    for (size_t i = 0; i < k; i++) {
        if (s[i] == ':' || s[i] == '[' || s[i] == ']') {
            return false;
        }
    }
    *sender_len = k;
    *msg_ofs = k + 2; // Skip ': '
    return true;
}

// ── Identity + ADVERT ──────────────────────────────────────────────────────

bool mc_wire_pub_reserved(const uint8_t pub[32])
{
    return pub == NULL || pub[0] == 0x00 || pub[0] == 0xFF; // 0x00 / 0xFF node hashes are reserved
}

bool mc_wire_identity_from_seed(const uint8_t seed[32], uint8_t pub[32], uint8_t prv[64])
{
    if (seed == NULL || pub == NULL || prv == NULL) {
        return false;
    }
    ed25519_create_keypair(pub, prv, seed);
    return !mc_wire_pub_reserved(pub); // Caller retries with a new seed
}

bool mc_wire_identity_check(const uint8_t pub[32], const uint8_t prv[64])
{
    if (prv == NULL || mc_wire_pub_reserved(pub)) { // Also rejects a NULL pub
        return false;
    }
    // ECDH with MeshCore's test keypair must agree both ways and be non-zero
    uint8_t ss1[32];
    uint8_t ss2[32];
    ed25519_key_exchange(ss1, k_test_pub, prv);
    ed25519_key_exchange(ss2, pub, k_test_prv);
    bool ok = memcmp(ss1, ss2, sizeof(ss1)) == 0 && !all_zero(ss1, sizeof(ss1));
    wipe(ss1, sizeof(ss1)); // Shared secrets off the stack
    wipe(ss2, sizeof(ss2));
    if (!ok) {
        return false;
    }
    // ECDH ignores the sign of x: a sign round trip pins the exact pub encoding
    static const uint8_t probe[] = "PolyCast5 identity check";
    uint8_t sig[64];
    ed25519_sign(sig, probe, sizeof(probe) - 1, pub, prv); // sizeof - 1: probe's NUL not signed
    return mc_wire_ed25519_verify_strict(sig, probe, sizeof(probe) - 1, pub);
}

size_t mc_wire_advert_app_data(uint8_t out[MC_WIRE_MAX_ADVERT_DATA_SIZE], uint8_t adv_type,
                               const char *name, bool has_loc, int32_t lat_e6, int32_t lon_e6)
{
    if (out == NULL) {
        return 0;
    }
    size_t i = 0;
    out[i++] = adv_type & 0x0F; // Flags byte: type in the low nibble
    if (has_loc) { // lat i32 | lon i32, LE
        out[0] |= MC_WIRE_ADV_LATLON_MASK;
        wr_le32(out + i, (uint32_t)lat_e6);
        i += 4;
        wr_le32(out + i, (uint32_t)lon_e6);
        i += 4;
    }
    if (name != NULL && name[0] != '\0') { // Empty name: no NAME flag
        // Longest whole-UTF-8 prefix of the name that fits the remaining bytes
        size_t nlen = mc_wire_utf8_prefix_len((const uint8_t *)name,
                                              strnlen(name, MC_WIRE_MAX_ADVERT_DATA_SIZE),
                                              MC_WIRE_MAX_ADVERT_DATA_SIZE - i);
        if (nlen > 0) { // Nothing valid fits: no NAME flag
            out[0] |= MC_WIRE_ADV_NAME_MASK;
            memcpy(out + i, name, nlen);
            i += nlen;
        }
    }
    return i;
}

size_t mc_wire_advert_build(uint8_t *out, size_t cap, const uint8_t pub[32], const uint8_t prv[64],
                            uint32_t ts, const uint8_t *app_data, size_t app_len)
{
    if (out == NULL || pub == NULL || prv == NULL || app_len > MC_WIRE_MAX_ADVERT_DATA_SIZE ||
        (app_data == NULL && app_len > 0)) {
        return 0;
    }
    size_t n = MC_WIRE_ADVERT_APP_OFS + app_len; // pub | ts | sig | app_data
    if (cap < n) {
        return 0;
    }
    // Signed message: pub | ts | app_data
    uint8_t msg[MC_WIRE_PUB_KEY_SIZE + 4 + MC_WIRE_MAX_ADVERT_DATA_SIZE];
    memcpy(msg, pub, MC_WIRE_PUB_KEY_SIZE);
    wr_le32(msg + MC_WIRE_PUB_KEY_SIZE, ts);
    if (app_len > 0) {
        memcpy(msg + MC_WIRE_PUB_KEY_SIZE + 4, app_data, app_len);
    }
    // Payload: pub | ts | sig | app_data
    memcpy(out + MC_WIRE_ADVERT_PUB_OFS, pub, MC_WIRE_PUB_KEY_SIZE);
    wr_le32(out + MC_WIRE_ADVERT_TS_OFS, ts);
    ed25519_sign(out + MC_WIRE_ADVERT_SIG_OFS, msg, MC_WIRE_PUB_KEY_SIZE + 4 + app_len, pub, prv);
    if (app_len > 0) {
        memcpy(out + MC_WIRE_ADVERT_APP_OFS, app_data, app_len);
    }
    return n;
}

mc_wire_adv_result_t mc_wire_advert_parse(const uint8_t *payload, size_t len, mc_wire_advert_t *out)
{
    if (out == NULL) {
        return MC_WIRE_ADV_SHORT;
    }
    memset(out, 0, sizeof(*out));
    if (payload == NULL || len < MC_WIRE_ADVERT_MIN_LEN) {
        return MC_WIRE_ADV_SHORT;
    }
    // Fixed fields point into the payload
    out->pub       = payload + MC_WIRE_ADVERT_PUB_OFS;
    out->timestamp = rd_le32(payload + MC_WIRE_ADVERT_TS_OFS);
    out->sig       = payload + MC_WIRE_ADVERT_SIG_OFS;
    out->app_data  = payload + MC_WIRE_ADVERT_APP_OFS;
    size_t app_len = len - MC_WIRE_ADVERT_APP_OFS;
    if (app_len > MC_WIRE_MAX_ADVERT_DATA_SIZE) {
        app_len = MC_WIRE_MAX_ADVERT_DATA_SIZE; // Unsigned tail: ignored
    }
    out->app_len = (uint8_t)app_len;
    if (app_len == 0) { // No flags byte
        return MC_WIRE_ADV_BAD_APP;
    }

    // app_data: flags | [lat | lon] | [feat1] | [feat2] | [name]
    const uint8_t *a = out->app_data;
    uint8_t flags = a[0];
    out->flags    = flags;
    out->adv_type = flags & 0x0F;
    out->has_loc  = (flags & MC_WIRE_ADV_LATLON_MASK) != 0;
    size_t i = 1; // Past the flags byte
    // Optional fields in flag order; i advances even when truncated (caught below)
    if (flags & MC_WIRE_ADV_LATLON_MASK) {
        if (app_len >= i + 8) {
            out->lat_e6 = (int32_t)rd_le32(a + i);
            out->lon_e6 = (int32_t)rd_le32(a + i + 4);
        }
        i += 8;
    }
    if (flags & MC_WIRE_ADV_FEAT1_MASK) {
        if (app_len >= i + 2) {
            out->feat1 = rd_le16(a + i);
        }
        i += 2;
    }
    if (flags & MC_WIRE_ADV_FEAT2_MASK) {
        if (app_len >= i + 2) {
            out->feat2 = rd_le16(a + i);
        }
        i += 2;
    }
    if (app_len < i) { // Flags claim more bytes than app_data holds
        // Clear any fields read before the shortfall
        out->lat_e6 = out->lon_e6 = 0;
        out->feat1 = out->feat2 = 0;
        return MC_WIRE_ADV_BAD_APP;
    }
    if (flags & MC_WIRE_ADV_NAME_MASK) {
        size_t nlen = app_len - i; // Rest of app_data, at most 31 bytes
        const uint8_t *nul = (nlen > 0) ? memchr(a + i, 0, nlen) : NULL;
        if (nul != NULL) {
            nlen = (size_t)(nul - (a + i)); // Used as a C string downstream
        }
        memcpy(out->name, a + i, nlen);
        out->name[nlen] = '\0';
        out->name_len = (uint8_t)nlen;
    }
    return out->name_len > 0 ? MC_WIRE_ADV_OK : MC_WIRE_ADV_NO_NAME; // No NAME flag or an empty name
}

bool mc_wire_ed25519_verify_strict(const uint8_t sig[64], const uint8_t *msg, size_t len,
                                   const uint8_t pub[32])
{
    if (sig == NULL || pub == NULL || (msg == NULL && len > 0)) {
        return false;
    }
    // S must be < L (little-endian compare from the top byte)
    const uint8_t *s = sig + 32; // S half of R | S
    bool lt = false; // Stays false when S == L
    for (int i = 31; i >= 0; i--) {
        if (s[i] != k_ed25519_l[i]) { // First differing byte decides
            lt = s[i] < k_ed25519_l[i];
            break;
        }
    }
    if (!lt) { // S >= L: malleable, reject
        return false;
    }
    static const uint8_t empty = 0; // Non-NULL message for len 0
    return ed25519_verify(sig, msg != NULL ? msg : &empty, len, pub) == 1;
}

bool mc_wire_advert_verify(const mc_wire_advert_t *adv)
{
    if (adv == NULL || adv->pub == NULL || adv->sig == NULL ||
        adv->app_len > MC_WIRE_MAX_ADVERT_DATA_SIZE || (adv->app_data == NULL && adv->app_len > 0)) {
        return false;
    }
    // Rebuild the signed message: pub | ts | app_data (truncated to 32)
    uint8_t msg[MC_WIRE_PUB_KEY_SIZE + 4 + MC_WIRE_MAX_ADVERT_DATA_SIZE];
    memcpy(msg, adv->pub, MC_WIRE_PUB_KEY_SIZE);
    wr_le32(msg + MC_WIRE_PUB_KEY_SIZE, adv->timestamp);
    if (adv->app_len > 0) {
        memcpy(msg + MC_WIRE_PUB_KEY_SIZE + 4, adv->app_data, adv->app_len);
    }
    return mc_wire_ed25519_verify_strict(adv->sig, msg, MC_WIRE_PUB_KEY_SIZE + 4 + adv->app_len,
                                         adv->pub);
}

// ── Direct messages ────────────────────────────────────────────────────────

bool mc_wire_dm_secret(uint8_t secret[32], const uint8_t peer_pub[32], const uint8_t my_prv[64])
{
    if (secret == NULL) {
        return false;
    }
    memset(secret, 0, 32); // Zero on every failure path
    if (peer_pub == NULL || my_prv == NULL || all_zero(peer_pub, 32)) {
        return false; // Empty roster slot: order-4 point, all-zero secret
    }
    ed25519_key_exchange(secret, peer_pub, my_prv); // orlp X25519 over the Ed25519 keys
    return !all_zero(secret, 32); // Any small-order key lands here
}

bool mc_wire_ack_value(const uint8_t *data, size_t len, const uint8_t pub[32],
                       uint8_t ack[MC_WIRE_ACK_SIZE])
{
    if (data == NULL || pub == NULL || ack == NULL) {
        return false;
    }
    uint8_t h[32];
    // SHA256(data | pub), first 4 bytes
    if (!lora_mesh_sha256(data, len, pub, MC_WIRE_PUB_KEY_SIZE, h)) {
        return false;
    }
    memcpy(ack, h, MC_WIRE_ACK_SIZE);
    return true;
}

bool mc_wire_dm_hashes(const uint8_t *payload, size_t len, uint8_t *dest_hash, uint8_t *src_hash)
{
    if (payload == NULL || len <= 2 + MC_WIRE_CIPHER_MAC_SIZE) {
        return false; // Mesh.cpp: i + CIPHER_MAC_SIZE >= payload_len drops
    }
    if (dest_hash != NULL) {
        *dest_hash = payload[0]; // Recipient pub[0]
    }
    if (src_hash != NULL) {
        *src_hash = payload[1]; // Sender pub[0]
    }
    return true;
}

size_t mc_wire_txt_msg_build(uint8_t *out, size_t cap, const uint8_t secret[32],
                             uint8_t dest_hash, uint8_t src_hash, uint32_t ts, uint8_t attempt,
                             const uint8_t *text, size_t text_len, const uint8_t my_pub[32],
                             uint8_t ack[MC_WIRE_ACK_SIZE])
{
    if (out == NULL || secret == NULL || text == NULL || my_pub == NULL || ack == NULL || cap < 2) {
        return 0;
    }
    // Tail attempt needs 2 spare bytes (NUL + attempt)
    if (text_len == 0 || text_len > MC_WIRE_MAX_TEXT_LEN || (attempt > 3 && text_len > MC_WIRE_MAX_TEXT_LEN - 2)) {
        return 0;
    }
    // Receivers drop text that fails this; 0xFF is not a legal tail attempt byte
    if (attempt == 0xFF || memchr(text, 0, text_len) != NULL || !mc_wire_utf8_text_valid(text, text_len)) {
        return 0;
    }
    uint8_t plain[5 + MC_WIRE_MAX_TEXT_LEN]; // ts | flags | text [| 0 | attempt]
    wr_le32(plain, ts);
    plain[4] = (uint8_t)((MC_WIRE_TXT_TYPE_PLAIN << 2) | (attempt & 3)); // PLAIN, low 2 attempt bits
    memcpy(plain + 5, text, text_len);
    size_t n = 5 + text_len;
    // Expected ACK = SHA256(ts | flags | text | our pub), tail excluded
    if (!mc_wire_ack_value(plain, n, my_pub, ack)) {
        return 0;
    }
    if (attempt > 3) { // 2-bit field can't hold it: append a tail
        plain[n++] = 0;       // Terminator
        plain[n++] = attempt; // Extended attempt, keeps the packet hash unique
    }
    // Encrypt after the dest/src hash bytes
    size_t m = mc_wire_encrypt_then_mac(secret, plain, n, out + 2, cap - 2);
    wipe(plain, sizeof(plain)); // Plaintext off the stack
    if (m == 0) {
        return 0;
    }
    out[0] = dest_hash; // Recipient pub[0]
    out[1] = src_hash; // Our pub[0]
    return 2 + m;
}

size_t mc_wire_dm_open(const uint8_t secret[32], const uint8_t *payload, size_t len,
                       uint8_t *scratch, size_t scratch_cap)
{
    // dest | src | MAC2 | ciphertext; mc_wire_dm_hashes checks the minimum length
    if (secret == NULL || scratch == NULL || !mc_wire_dm_hashes(payload, len, NULL, NULL) ||
        len > MC_WIRE_MAX_PACKET_PAYLOAD) {
        return 0;
    }
    return mc_wire_mac_then_decrypt(secret, payload + 2, len - 2, scratch, scratch_cap);
}

bool mc_wire_txt_msg_parse(const uint8_t *plain, size_t len, const uint8_t sender_pub[32],
                           const uint8_t my_pub[32], mc_wire_dm_msg_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (plain == NULL || len <= 5) { // Needs a byte past ts + flags
        return false;
    }
    uint8_t txt_type = plain[4] >> 2; // Upper 6 bits of flags
    size_t ofs = (txt_type == MC_WIRE_TXT_TYPE_SIGNED_PLAIN) ? 9 : 5; // SIGNED_PLAIN: 4-byte signer prefix
    // Text and anything after it must pass MeshCore's UTF-8 + padding check
    if (len < ofs || !mc_wire_utf8_text_valid(plain + ofs, len - ofs)) {
        return false;
    }
    const uint8_t *t = plain + ofs;
    size_t tl = len - ofs;
    const uint8_t *nul = (tl > 0) ? memchr(t, 0, tl) : NULL; // Text stops at the first NUL
    size_t text_len = (nul != NULL) ? (size_t)(nul - t) : tl;

    out->timestamp = rd_le32(plain);
    out->txt_type  = txt_type;
    out->attempt   = plain[4] & 3;
    out->text      = (const char *)t;
    out->text_len  = text_len;

    if (txt_type == MC_WIRE_TXT_TYPE_PLAIN) {
        // ACK = SHA256(ts | flags | text | SENDER pub)[0..4) | tail byte | random
        if (mc_wire_ack_value(plain, 5 + text_len, sender_pub, out->ack)) {
            size_t x = 5 + text_len + 1; // Byte after the NUL: extended attempt
            uint8_t ext = (x < len) ? plain[x] : 0; // 0 when absent
            out->ack[4] = ext;
            lora_mesh_random(&out->ack[5], 1); // Random last byte
            out->ack_len = MC_WIRE_ACK_PAYLOAD_LEN; // 6: value | attempt | random
            if (ext >= 4) { // Tail byte overrides the 2-bit attempt
                out->attempt = ext;
            }
            return true;
        }
    } else if (txt_type == MC_WIRE_TXT_TYPE_SIGNED_PLAIN) {
        // ACK = SHA256(ts | flags | prefix | text | OUR pub)[0..4)
        if (mc_wire_ack_value(plain, 9 + text_len, my_pub, out->ack)) {
            out->signer  = plain + 5; // 4-byte pub prefix of the author
            out->ack_len = MC_WIRE_ACK_SIZE; // 4: value only
            return true;
        }
    }
    memset(out, 0, sizeof(*out)); // CLI_DATA / CLI_COMMAND / unknown: unsupported
    return false;
}

bool mc_wire_ack_parse(const uint8_t *payload, size_t len, uint8_t ack[MC_WIRE_ACK_SIZE])
{
    if (payload == NULL || ack == NULL || len < MC_WIRE_ACK_SIZE) {
        return false;
    }
    memcpy(ack, payload, MC_WIRE_ACK_SIZE); // Bytes past the value are ignored
    return true;
}

bool mc_wire_multi_ack_parse(const uint8_t *payload, size_t len, uint8_t ack[MC_WIRE_ACK_SIZE])
{
    if (payload == NULL || ack == NULL || len < 1 + MC_WIRE_ACK_SIZE ||
        (payload[0] & 0x0F) != MC_WIRE_PAYLOAD_ACK) { // Low nibble = inner payload type
        return false;
    }
    memcpy(ack, payload + 1, MC_WIRE_ACK_SIZE); // ACK value after the type byte
    return true;
}

size_t mc_wire_path_build(uint8_t *out, size_t cap, const uint8_t secret[32],
                          uint8_t dest_hash, uint8_t src_hash, uint8_t path_len,
                          const uint8_t *path, uint8_t extra_type,
                          const uint8_t *extra, size_t extra_len)
{
    if (out == NULL || secret == NULL || cap < 2 || !mc_wire_path_len_valid(path_len)) {
        return 0;
    }
    size_t plen = mc_wire_path_byte_len(path_len);
    // NULL only for empty parts; path + extra + 5 must fit MC_WIRE_MAX_COMBINED_PATH
    if ((plen > 0 && path == NULL) || (extra_len > 0 && extra == NULL) ||
        plen + extra_len + 5 > MC_WIRE_MAX_COMBINED_PATH) {
        return 0;
    }
    uint8_t data[MC_WIRE_MAX_COMBINED_PATH]; // Plaintext: path_len | path | type | extra
    size_t n = 0;
    data[n++] = path_len;
    if (plen > 0) {
        memcpy(data + n, path, plen);
        n += plen;
    }
    if (extra_len > 0) { // extra_type | extra
        data[n++] = extra_type;
        memcpy(data + n, extra, extra_len);
        n += extra_len;
    } else {
        data[n++] = 0xFF; // Dummy type + 4 random bytes: unique packet hash
        lora_mesh_random(data + n, 4);
        n += 4;
    }
    // Encrypt after the dest/src hash bytes
    size_t m = mc_wire_encrypt_then_mac(secret, data, n, out + 2, cap - 2);
    if (m == 0) {
        return 0;
    }
    out[0] = dest_hash; // Recipient pub[0]
    out[1] = src_hash; // Our pub[0]
    return 2 + m;
}

bool mc_wire_path_parse(const uint8_t *plain, size_t len, mc_wire_path_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (plain == NULL || len < 2 || len > MC_WIRE_MAX_PLAIN) { // path_len + extra_type at minimum
        return false;
    }
    uint8_t path_len = plain[0];
    if (!mc_wire_path_len_valid(path_len)) {
        return false;
    }
    size_t plen = mc_wire_path_byte_len(path_len);
    if (1 + plen + 1 > len) {
        return false; // MeshCore would read past the plaintext here
    }
    out->path_len   = path_len;
    out->path_bytes = (uint8_t)plen;
    out->path       = plain + 1;
    out->extra_type = plain[1 + plen] & 0x0F; // Upper nibble reserved
    out->extra      = plain + 2 + plen;
    out->extra_len  = (uint8_t)(len - 2 - plen); // Includes any zero padding
    return true;
}

bool mc_wire_path_ack(const mc_wire_path_t *p, uint8_t ack[MC_WIRE_ACK_SIZE])
{
    if (p == NULL || ack == NULL || p->extra == NULL || p->extra_type != MC_WIRE_PAYLOAD_ACK ||
        p->extra_len < MC_WIRE_ACK_SIZE) {
        return false;
    }
    memcpy(ack, p->extra, MC_WIRE_ACK_SIZE); // First 4 bytes of extra
    return true;
}

uint32_t mc_wire_dm_timeout_ms(uint32_t airtime_ms, uint8_t out_path_len)
{
    if (out_path_len == MC_WIRE_OUT_PATH_UNKNOWN) { // Flood send
        return 500u + 16u * airtime_ms;
    }
    uint32_t hops = mc_wire_path_hash_count(out_path_len); // Direct send: scales with hop count
    return 500u + (6u * airtime_ms + 250u) * (hops + 1u);
}

// ── UTF-8 + hex ────────────────────────────────────────────────────────────

size_t mc_wire_utf8_prefix_len(const uint8_t *s, size_t len, size_t max_bytes)
{
    if (s == NULL) {
        return 0;
    }
    size_t off = 0;
    while (off < len && s[off] != 0) { // Stop at a NUL
        size_t n = utf8_seq(s + off, len - off);
        if (n == 0 || off + n > max_bytes) { // Invalid, or would pass max_bytes
            break;
        }
        off += n;
    }
    return off;
}

bool mc_wire_utf8_text_valid(const uint8_t *data, size_t len)
{
    if (data == NULL) {
        return len == 0; // NULL is valid only when empty
    }
    size_t off = 0;
    bool seen_null = false; // Set at the first NUL: only padding or one attempt byte may follow
    size_t null_pos = 0; // Offset of that NUL
    while (off < len) {
        uint8_t f = data[off];
        if (seen_null) {
            if (f == 0) {
                off++; // Zero padding
            } else if (off == null_pos + 1 && f >= 4 && f != 0xFF) {
                off++; // Extended attempt byte
            } else {
                return false;
            }
        } else if (f == 0) { // First NUL ends the text
            seen_null = true;
            null_pos = off;
            off++;
        } else { // Text byte before the NUL
            // Sequence length from the lead byte
            size_t n;
            if (f < 0x20 && f != '\t' && f != '\n' && f != '\r') {
                return false; // Control character
            } else if (f <= 0x7F) {
                n = 1;
            } else if (f >= 0xC2 && f <= 0xDF) {
                n = 2;
            } else if (f >= 0xE0 && f <= 0xEF) {
                n = 3;
            } else if (f >= 0xF0 && f <= 0xF4) {
                n = 4;
            } else {
                return false;
            }
            if (n > len - off) { // Truncated sequence
                return false;
            }
            // Continuation bytes must be 10xxxxxx
            for (size_t i = 1; i < n; i++) {
                if ((data[off + i] & 0xC0) != 0x80) {
                    return false;
                }
            }
            off += n;
        }
    }
    return true;
}

size_t mc_wire_utf8_clamp(const uint8_t *s, size_t len, size_t max)
{
    if (len <= max) { // Already fits
        return len;
    }
    if (s == NULL) {
        return 0;
    }
    size_t i = max; // Clean cut if s[max] starts a new sequence
    while (i > 0 && (s[i] & 0xC0) == 0x80) {
        i--; // s[i] continues a sequence that started before max
    }
    return i;
}

size_t mc_wire_hex(char *out, size_t cap, const uint8_t *in, size_t n)
{
    static const char digits[] = "0123456789abcdef";
    if (out == NULL || cap == 0) {
        return 0;
    }
    if ((in == NULL && n > 0) || n > (cap - 1) / 2) { // Needs 2 * n + 1 chars
        out[0] = '\0';
        return 0;
    }
    // High nibble first, lowercase
    for (size_t i = 0; i < n; i++) {
        out[2 * i]     = digits[in[i] >> 4];
        out[2 * i + 1] = digits[in[i] & 0x0F];
    }
    out[2 * n] = '\0';
    return 2 * n;
}
