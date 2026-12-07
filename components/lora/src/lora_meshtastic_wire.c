// Meshtastic wire layer: presets, frequency slots, channel keys/hashes, AES-CTR,
// PacketHeader and the Data / User / Position protobufs. Pure functions with no
// RTOS, radio or NVS dependency, so the host unit tests compile this file as is.
// Sources and constants: see lora_meshtastic_wire.h.

#include <string.h>

#include "lora_meshtastic_wire.h"
#include "lora_mesh_crypto.h"

// ── Modem presets ──────────────────────────────────────────────────────────

// MeshRadio.h params (non-wide BW), DisplayFormatters.cpp names. LDRO precomputed
// with RadioLib's rule; VERY_LONG_SLOW falls back to LongFast params in FW.
static const mt_wire_preset_info_t MT_PRESETS[MT_WIRE_PRESET_COUNT] = {
    // Name, bandwidth Hz, SF, coding-rate denominator, LDRO
    [MT_WIRE_PRESET_LONG_FAST     ] = { "LongFast",    250000, 11, 5, 0 },
    [MT_WIRE_PRESET_LONG_SLOW     ] = { "LongSlow",    125000, 12, 8, 1 },
    [MT_WIRE_PRESET_VERY_LONG_SLOW] = { "Invalid",     250000, 11, 5, 0 },
    [MT_WIRE_PRESET_MEDIUM_SLOW   ] = { "MediumSlow",  250000, 10, 5, 0 },
    [MT_WIRE_PRESET_MEDIUM_FAST   ] = { "MediumFast",  250000,  9, 5, 0 },
    [MT_WIRE_PRESET_SHORT_SLOW    ] = { "ShortSlow",   250000,  8, 5, 0 },
    [MT_WIRE_PRESET_SHORT_FAST    ] = { "ShortFast",   250000,  7, 5, 0 },
    [MT_WIRE_PRESET_LONG_MODERATE ] = { "LongMod",     125000, 11, 8, 1 },
    [MT_WIRE_PRESET_SHORT_TURBO   ] = { "ShortTurbo",  500000,  7, 5, 0 },
    [MT_WIRE_PRESET_LONG_TURBO    ] = { "LongTurbo",   500000, 11, 8, 0 },
    [MT_WIRE_PRESET_LITE_FAST     ] = { "LiteFast",    125000,  9, 5, 0 },
    [MT_WIRE_PRESET_LITE_SLOW     ] = { "LiteSlow",    125000, 10, 5, 0 },
    [MT_WIRE_PRESET_NARROW_FAST   ] = { "NarrowFast",   62500,  7, 6, 0 },
    [MT_WIRE_PRESET_NARROW_SLOW   ] = { "NarrowSlow",   62500,  8, 6, 0 },
    [MT_WIRE_PRESET_TINY_FAST     ] = { "TinyFast",     15600,  7, 5, 0 },
    [MT_WIRE_PRESET_TINY_SLOW     ] = { "TinySlow",     15600,  8, 6, 1 },
    [MT_WIRE_PRESET_MEDIUM_TURBO  ] = { "MediumTurbo", 500000,  9, 5, 0 },
};

#define PRESET_BIT(p) (1UL << (p)) // Bit for preset p in a legality mask

// PROFILE_STD preset list (RadioInterface.cpp)
#define MT_PRESETS_STD (PRESET_BIT(MT_WIRE_PRESET_LONG_FAST) | PRESET_BIT(MT_WIRE_PRESET_LONG_SLOW) | \
                        PRESET_BIT(MT_WIRE_PRESET_MEDIUM_SLOW) | PRESET_BIT(MT_WIRE_PRESET_MEDIUM_FAST) | \
                        PRESET_BIT(MT_WIRE_PRESET_SHORT_SLOW) | PRESET_BIT(MT_WIRE_PRESET_SHORT_FAST) | \
                        PRESET_BIT(MT_WIRE_PRESET_LONG_MODERATE) | PRESET_BIT(MT_WIRE_PRESET_SHORT_TURBO) | \
                        PRESET_BIT(MT_WIRE_PRESET_LONG_TURBO) | PRESET_BIT(MT_WIRE_PRESET_MEDIUM_TURBO))

// 500 kHz presets, absent from PROFILE_EU868
#define MT_PRESETS_TURBO (PRESET_BIT(MT_WIRE_PRESET_SHORT_TURBO) | PRESET_BIT(MT_WIRE_PRESET_LONG_TURBO) | \
                          PRESET_BIT(MT_WIRE_PRESET_MEDIUM_TURBO))

const mt_wire_preset_info_t *mt_wire_preset_info(mt_wire_preset_t preset)
{
    // Range check; the unsigned cast also rejects negative values
    if ((unsigned)preset >= MT_WIRE_PRESET_COUNT) {
        return NULL;
    }
    return &MT_PRESETS[preset];
}

bool mt_wire_preset_legal(mt_wire_preset_t preset, lora_region_t region)
{
    // Out-of-range preset is never legal
    if ((unsigned)preset >= MT_WIRE_PRESET_COUNT) {
        return false;
    }
    uint32_t mask;
    // Pick the region's legal preset mask
    switch (region) {
    case LORA_REGION_EU:
        mask = MT_PRESETS_STD & ~MT_PRESETS_TURBO; // EU_868
        break;
    case LORA_REGION_US:
    case LORA_REGION_ANZ:
    case LORA_REGION_IN:
    case LORA_REGION_KR:
    case LORA_REGION_JP:
    case LORA_REGION_TW:
    case LORA_REGION_RU:
    case LORA_REGION_TH:
    case LORA_REGION_SG:
    case LORA_REGION_MY:
        mask = MT_PRESETS_STD; // PROFILE_STD, TURBO presets included
        break;
    default:
        return false; // A new region must be mapped explicitly
    }
    // Legal if the preset's bit is set in the mask
    return ((mask >> (unsigned)preset) & 1u) != 0;
}

// ── Frequency slots ────────────────────────────────────────────────────────

uint32_t mt_wire_djb2(const char *s)
{
    uint32_t h = 5381; // djb2 seed
    if (s != NULL) { // NULL hashes as ""
        while (*s != '\0') {
            h = h * 33u + (uint8_t)*s++; // h * 33 + byte, wrapping mod 2^32
        }
    }
    return h;
}

uint32_t mt_wire_num_slots(uint32_t band_lo_hz, uint32_t band_hi_hz, uint32_t bw_hz)
{
    if (bw_hz == 0 || band_hi_hz <= band_lo_hz || band_hi_hz - band_lo_hz < bw_hz) {
        return 0; // Band narrower than one slot: preset unusable in this region
    }
    // round() of an exact quotient; spacing = padding = 0 in every supported region
    return (uint32_t)(((uint64_t)(band_hi_hz - band_lo_hz) + bw_hz / 2) / bw_hz);
}

uint32_t mt_wire_slot(const char *primary_name, mt_wire_preset_t preset,
                      uint32_t pin, uint32_t num_slots)
{
    // An in-range pin overrides the name hash
    if (pin >= 1 && pin <= num_slots) {
        return pin;
    }
    if (num_slots == 0) { // No slots: fall back to slot 1, as FW does
        return 1;
    }
    // Hash the effective channel name into 1..num_slots
    return mt_wire_djb2(mt_wire_effective_name(primary_name, preset)) % num_slots + 1;
}

uint32_t mt_wire_slot_freq_hz(uint32_t band_lo_hz, uint32_t bw_hz, uint32_t slot)
{
    if (slot == 0) { // Slots are 1-based
        return 0;
    }
    // Slot centre in 64 bits: lo + bw/2 + (slot - 1) * bw
    uint64_t f = (uint64_t)band_lo_hz + bw_hz / 2 + (uint64_t)(slot - 1) * bw_hz;
    return (f > UINT32_MAX) ? 0 : (uint32_t)f; // 0 on overflow
}

bool mt_wire_rf_resolve(mt_wire_preset_t preset, uint32_t band_lo_hz, uint32_t band_hi_hz,
                        const char *primary_name, uint32_t pin, mt_wire_rf_t *out)
{
    const mt_wire_preset_info_t *pi = mt_wire_preset_info(preset);
    if (pi == NULL || out == NULL) {
        return false;
    }
    // Slot count for this preset's bandwidth; 0 = band too narrow
    uint32_t n = mt_wire_num_slots(band_lo_hz, band_hi_hz, pi->bw_hz);
    if (n == 0) {
        return false;
    }
    out->num_slots = n;
    out->pinned    = (pin >= 1 && pin <= n); // Same in-range test as mt_wire_slot()
    out->slot      = mt_wire_slot(primary_name, preset, pin, n);
    out->freq_hz   = mt_wire_slot_freq_hz(band_lo_hz, pi->bw_hz, out->slot);
    return out->freq_hz != 0; // False if the centre frequency overflowed
}

// ── Channels ───────────────────────────────────────────────────────────────

// Channels.h defaultpsk: the key a stored 1-byte PSK 0x01 expands to
static const uint8_t MT_DEFAULT_PSK[16] = {
    0xd4, 0xf1, 0xbb, 0x3a, 0x20, 0x29, 0x07, 0x59,
    0xf0, 0xbc, 0xff, 0xab, 0xcf, 0x4e, 0x69, 0x01,
};

// Valid effective key length: 0 (plaintext), 16 (AES-128) or 32 (AES-256)
static bool mt_key_len_ok(uint8_t len)
{
    return len == 0 || len == 16 || len == 32;
}

bool mt_wire_psk_expand(const uint8_t *psk, size_t psk_len, bool is_primary,
                        const mt_wire_key_t *primary_key, mt_wire_key_t *out)
{
    // Reject bad args and PSKs over 32 bytes
    if (out == NULL || psk_len > MT_WIRE_PSK_MAX || (psk_len > 0 && psk == NULL)) {
        return false;
    }
    if (psk_len == 0 && !is_primary) {
        // Secondary without a PSK borrows the primary's effective key
        if (primary_key == NULL || !mt_key_len_ok(primary_key->len)) {
            return false;
        }
        mt_wire_key_t k = *primary_key; // primary_key may alias out
        *out = k;
        return true;
    }

    memset(out, 0, sizeof(*out)); // len 0 = no encryption; unused key bytes stay zero
    if (psk_len == 0) {
        return true; // Primary without a PSK: no encryption
    }
    if (psk_len == 1) { // 1-byte PSK: 0 = off, N = default key variant
        if (psk[0] == 0) {
            return true; // "AA==": no encryption, no borrowing
        }
        memcpy(out->bytes, MT_DEFAULT_PSK, sizeof(MT_DEFAULT_PSK));
        out->bytes[15] = (uint8_t)(MT_DEFAULT_PSK[15] + psk[0] - 1); // simpleN = byte N+1
        out->len = 16; // AES-128
        return true;
    }
    memcpy(out->bytes, psk, psk_len); // Short keys stay zero-padded
    out->len = (psk_len <= 16) ? 16 : 32; // 2..16 bytes -> AES-128, 17..32 -> AES-256
    return true;
}

const char *mt_wire_effective_name(const char *name, mt_wire_preset_t preset)
{
    // NULL, empty or legacy "Default": use the preset display name
    if (name == NULL || name[0] == '\0' || strcmp(name, "Default") == 0) {
        const mt_wire_preset_info_t *pi = mt_wire_preset_info(preset);
        return (pi != NULL) ? pi->name : "Invalid"; // Out-of-range preset hashes as "Invalid"
    }
    return name;
}

uint8_t mt_wire_xor_hash(const uint8_t *p, size_t len)
{
    uint8_t h = 0;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
    }
    return h;
}

uint8_t mt_wire_channel_hash(const char *name, mt_wire_preset_t preset, const mt_wire_key_t *key)
{
    const char *eff = mt_wire_effective_name(name, preset); // Empty or "Default" name hashes as the preset name
    uint8_t h = mt_wire_xor_hash((const uint8_t *)eff, strlen(eff));
    // XOR in the expanded key; a plaintext key (len 0) adds nothing
    if (key != NULL && key->len <= MT_WIRE_PSK_MAX) {
        h ^= mt_wire_xor_hash(key->bytes, key->len);
    }
    return h;
}

bool mt_wire_utf8_valid(const uint8_t *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        if (c < 0x80) { // ASCII
            i++;
            continue;
        }
        size_t  n;          // Continuation bytes
        uint8_t lo = 0x80;  // Allowed range of the first continuation byte
        uint8_t hi = 0xBF;
        // Lead byte sets the length and the second byte's allowed range
        if (c >= 0xC2 && c <= 0xDF) { // 2-byte (C0/C1 would be overlong)
            n = 1;
        } else if (c == 0xE0) {
            n = 2; lo = 0xA0; // Overlong
        } else if (c == 0xED) {
            n = 2; hi = 0x9F; // Surrogates
        } else if (c >= 0xE1 && c <= 0xEF) { // Other 3-byte leads
            n = 2;
        } else if (c == 0xF0) {
            n = 3; lo = 0x90; // Overlong
        } else if (c >= 0xF1 && c <= 0xF3) { // Other 4-byte leads
            n = 3;
        } else if (c == 0xF4) {
            n = 3; hi = 0x8F; // > U+10FFFF
        } else {
            return false; // Continuation byte, C0/C1 or F5..FF
        }
        // Sequence must fit and its second byte be in range
        if (len - i - 1 < n || s[i + 1] < lo || s[i + 1] > hi) {
            return false;
        }
        // Remaining bytes must be continuations (10xxxxxx)
        for (size_t k = 2; k <= n; k++) {
            if ((s[i + k] & 0xC0) != 0x80) {
                return false;
            }
        }
        i += n + 1; // Skip past the whole sequence
    }
    return true;
}

bool mt_wire_channel_name_valid(const char *name)
{
    if (name == NULL) {
        return false;
    }
    size_t n = 0;
    // Count bytes; reject C0 controls, DEL and names over MT_WIRE_CHAN_NAME_MAX
    while (name[n] != '\0') {
        uint8_t c = (uint8_t)name[n];
        if (c < 0x20 || c == 0x7F || ++n > MT_WIRE_CHAN_NAME_MAX) {
            return false;
        }
    }
    return mt_wire_utf8_valid((const uint8_t *)name, n); // Then it must be valid UTF-8
}

// ── Crypto ─────────────────────────────────────────────────────────────────

// Write v little-endian at p
static void mt_put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// Read a little-endian u32 at p
static uint32_t mt_get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void mt_wire_nonce(uint32_t packet_id, uint32_t from, uint8_t nonce[16])
{
    memset(nonce, 0, 16);
    mt_put_u32le(nonce, packet_id); // 64-bit LE id: bytes 4..7 stay 0
    mt_put_u32le(nonce + 8, from);  // bytes 12..15: block counter from 0
}

bool mt_wire_crypt(const mt_wire_key_t *key, uint32_t packet_id, uint32_t from,
                   uint8_t *buf, size_t len)
{
    // Reject a bad key, len over 256 (AES-CTR helper limit) or a NULL buffer
    if (key == NULL || !mt_key_len_ok(key->len) || len > 256 || (len > 0 && buf == NULL)) {
        return false;
    }
    if (key->len == 0 || len == 0) {
        return true; // Plaintext channel: payload is the raw Data protobuf
    }
    // CTR: the same keystream XOR encrypts and decrypts
    uint8_t nonce[16];
    mt_wire_nonce(packet_id, from, nonce);
    return lora_mesh_aes_ctr(key->bytes, key->len, nonce, buf, len);
}

uint32_t mt_wire_packet_id(void)
{
    uint32_t id = 0;
    // Redraw on 0: our packet ids are never 0
    while (id == 0) {
        uint8_t b[4];
        lora_mesh_random(b, sizeof(b));
        id = mt_get_u32le(b);
    }
    return id;
}

// ── PacketHeader ───────────────────────────────────────────────────────────

void mt_wire_header_pack(const mt_wire_header_t *h, uint8_t out[MT_WIRE_HEADER_LEN])
{
    // to / from / id little-endian, then the four single-byte fields
    mt_put_u32le(out + 0, h->to);
    mt_put_u32le(out + 4, h->from);
    mt_put_u32le(out + 8, h->id);
    out[12] = h->flags;
    out[13] = h->channel; // Channel hash
    out[14] = h->next_hop;
    out[15] = h->relay_node;
}

bool mt_wire_header_unpack(const uint8_t *frame, size_t len, mt_wire_header_t *h)
{
    if (frame == NULL || h == NULL || len < MT_WIRE_HEADER_LEN) {
        return false;
    }
    // Same layout as mt_wire_header_pack()
    h->to         = mt_get_u32le(frame + 0);
    h->from       = mt_get_u32le(frame + 4);
    h->id         = mt_get_u32le(frame + 8);
    h->flags      = frame[12];
    h->channel    = frame[13];
    h->next_hop   = frame[14];
    h->relay_node = frame[15];
    if ((h->flags & MT_WIRE_FLAG_HOP_START_MASK) == 0) {
        h->next_hop   = 0; // Legacy sender: fields not populated
        h->relay_node = 0;
    }
    return h->from != 0; // FW drops a packet from node 0
}

uint8_t mt_wire_flags(uint8_t hop_limit, bool want_ack, uint8_t hop_start)
{
    // hop_limit bits 0..2, want_ack bit 3, hop_start bits 5..7; via_mqtt left 0
    return (uint8_t)((hop_limit & MT_WIRE_FLAG_HOP_LIMIT_MASK) |
                     (want_ack ? MT_WIRE_FLAG_WANT_ACK : 0) |
                     ((hop_start & 0x07) << MT_WIRE_FLAG_HOP_START_SHIFT));
}

uint8_t mt_wire_hops_taken(uint8_t flags)
{
    uint8_t hop_limit = flags & MT_WIRE_FLAG_HOP_LIMIT_MASK;
    uint8_t hop_start = (uint8_t)((flags & MT_WIRE_FLAG_HOP_START_MASK) >> MT_WIRE_FLAG_HOP_START_SHIFT);
    return (hop_start >= hop_limit) ? (uint8_t)(hop_start - hop_limit) : 0; // 0 if hop_start is below hop_limit
}

uint8_t mt_wire_relay_node(uint32_t node_num)
{
    return ((node_num & 0xFF) != 0) ? (uint8_t)node_num : 0xFF; // Low byte; 0 maps to 0xFF
}

void mt_wire_header_originate(mt_wire_header_t *h, uint32_t to, uint32_t from,
                              uint32_t id, uint8_t channel_hash)
{
    h->to         = to;
    h->from       = from;
    h->id         = id;
    h->flags      = mt_wire_flags(MT_WIRE_HOP_LIMIT_DEFAULT, false, MT_WIRE_HOP_LIMIT_DEFAULT); // hop_limit = hop_start = 3
    h->channel    = channel_hash;
    h->next_hop   = 0; // No next-hop preference
    h->relay_node = mt_wire_relay_node(from); // Originator is the transmitter
}

// ── Protobuf reader (nanopb 0.4.x decode semantics) ────────────────────────

#define PB_WT_VARINT 0 // int, bool, enum
#define PB_WT_64BIT  1 // fixed64, double
#define PB_WT_STRING 2 // Length-delimited: bytes, string, message
#define PB_WT_32BIT  5 // fixed32, sfixed32, float

// Read cursor over one protobuf message
typedef struct {
    const uint8_t *p; // Next unread byte
    const uint8_t *end; // One past the last byte
} mt_pb_t;

// Start a reader over buf[0..len)
static void mt_pb_init(mt_pb_t *s, const uint8_t *buf, size_t len)
{
    s->p   = buf;
    s->end = (len > 0) ? buf + len : buf; // No pointer arithmetic on an empty (maybe NULL) buffer
}

size_t mt_wire_varint_len(uint64_t v)
{
    size_t n = 1; // 0 still takes one byte
    while (v >= 0x80) { // One more byte per extra 7 bits
        v >>= 7;
        n++;
    }
    return n;
}

size_t mt_wire_varint_put(uint64_t v, uint8_t *out, size_t cap)
{
    size_t n = mt_wire_varint_len(v);
    if (out == NULL || cap < n) {
        return 0;
    }
    // Emit 7 bits per byte, least significant group first
    for (size_t i = 0; i < n; i++) {
        uint8_t b = (uint8_t)(v & 0x7F);
        v >>= 7;
        out[i] = (i + 1 < n) ? (uint8_t)(b | 0x80) : b; // Continuation bit on all but the last byte
    }
    return n;
}

bool mt_wire_varint_get(const uint8_t **p, const uint8_t *end, uint64_t *out)
{
    uint64_t v = 0;
    unsigned bitpos = 0; // Shift for the next 7-bit group
    uint8_t  b;
    do {
        if (*p >= end) { // Truncated
            return false;
        }
        b = *(*p)++;
        // Byte 10 may only hold bit 63 and must end the varint
        if (bitpos >= 63 && (b & 0xFE) != 0) {
            return false; // pb_decode_varint: "varint overflow"
        }
        v |= (uint64_t)(b & 0x7F) << bitpos;
        bitpos += 7;
    } while (b & 0x80); // Continuation bit set: keep reading
    *out = v;
    return true;
}

// pb_decode_varint32: tags, lengths and bools. Extra bytes are allowed only as
// zero padding or int32 sign extension.
static bool mt_pb_varint32(mt_pb_t *s, uint32_t *out)
{
    if (s->p >= s->end) {
        return false;
    }
    uint8_t b = *s->p++;
    uint32_t v = b & 0x7F; // Byte 1: bits 0..6
    unsigned bitpos = 7;
    while (b & 0x80) { // Continuation bit set: read the next byte
        if (s->p >= s->end) {
            return false;
        }
        b = *s->p++;
        // Bytes 6..10: only zero padding or int32 sign extension
        if (bitpos >= 32) {
            uint8_t sign_ext = (bitpos < 63) ? 0xFF : 0x01; // Negative int32 pads with 0xFF, then 0x01 in byte 10
            bool valid_ext = ((b & 0x7F) == 0x00) || ((v >> 31) != 0 && b == sign_ext);
            if (bitpos >= 64 || !valid_ext) { // 11th byte, or bad padding
                return false;
            }
        } else if (bitpos == 28) { // 5th byte: low 4 bits complete the u32
            if ((b & 0x70) != 0 && (b & 0x78) != 0x78) { // Bits 32..34 must be 0, or all set along with bit 31
                return false;
            }
            v |= (uint32_t)(b & 0x0F) << bitpos;
        } else { // Bytes 2..4: plain 7-bit groups
            v |= (uint32_t)(b & 0x7F) << bitpos;
        }
        bitpos += 7;
    }
    *out = v;
    return true;
}

// 64-bit varint at the reader cursor
static bool mt_pb_varint(mt_pb_t *s, uint64_t *out)
{
    return mt_wire_varint_get(&s->p, s->end, out);
}

// Next field: 1 = got one, 0 = clean end of buffer, -1 = error (truncated tag, field 0)
static int mt_pb_tag(mt_pb_t *s, uint32_t *field, uint8_t *wire)
{
    if (s->p >= s->end) {
        return 0;
    }
    uint32_t tag;
    if (!mt_pb_varint32(s, &tag) || (tag >> 3) == 0) {
        return -1;
    }
    *field = tag >> 3; // Field number
    *wire  = (uint8_t)(tag & 0x07); // Wire type (low 3 bits)
    return 1;
}

// Fixed32 field body: 4 bytes little-endian
static bool mt_pb_fixed32(mt_pb_t *s, uint32_t *out)
{
    if (s->end - s->p < 4) {
        return false;
    }
    *out = mt_get_u32le(s->p);
    s->p += 4;
    return true;
}

// Length-delimited field body
static bool mt_pb_bytes(mt_pb_t *s, const uint8_t **ptr, uint32_t *len)
{
    uint32_t n;
    if (!mt_pb_varint32(s, &n) || (size_t)(s->end - s->p) < n) { // Length prefix, then bounds-check the body
        return false;
    }
    *ptr = s->p; // Points into the source buffer, no copy
    *len = n;
    s->p += n;
    return true;
}

// pb_skip_field: groups (3/4) and reserved wire types fail
static bool mt_pb_skip(mt_pb_t *s, uint8_t wire)
{
    switch (wire) {
    case PB_WT_VARINT: { // Read until a byte without the continuation bit
        uint8_t b;
        do {
            if (s->p >= s->end) {
                return false;
            }
            b = *s->p++;
        } while (b & 0x80);
        return true;
    }
    case PB_WT_64BIT:
        if (s->end - s->p < 8) {
            return false;
        }
        s->p += 8;
        return true;
    case PB_WT_STRING: { // Length prefix + body
        const uint8_t *ptr;
        uint32_t len;
        return mt_pb_bytes(s, &ptr, &len);
    }
    case PB_WT_32BIT:
        if (s->end - s->p < 4) {
            return false;
        }
        s->p += 4;
        return true;
    default:
        return false;
    }
}

// int32: nanopb keeps the low 32 bits (no overflow error)
static bool mt_pb_int32(mt_pb_t *s, uint32_t *out)
{
    uint64_t v;
    if (!mt_pb_varint(s, &v)) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

// Enum (FW UENUM, 32-bit): past 32 bits nanopb fails "integer too large"
static bool mt_pb_uenum(mt_pb_t *s, uint32_t *out)
{
    uint64_t v;
    if (!mt_pb_varint(s, &v) || v > UINT32_MAX) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

// Bool: any non-zero varint32 reads as true
static bool mt_pb_bool(mt_pb_t *s, bool *out)
{
    uint32_t v;
    if (!mt_pb_varint32(s, &v)) {
        return false;
    }
    *out = (v != 0);
    return true;
}

// nanopb string field into a char[cap]: overflow fails; with PB_VALIDATE_UTF8 the
// text up to the first NUL must be valid UTF-8
static bool mt_pb_string(mt_pb_t *s, char *dst, size_t cap)
{
    const uint8_t *ptr;
    uint32_t len;
    if (!mt_pb_bytes(s, &ptr, &len) || len >= cap) { // Needs room for the NUL
        return false;
    }
    if (len > 0) {
        memcpy(dst, ptr, len);
    }
    dst[len] = '\0';
    return mt_wire_utf8_valid((const uint8_t *)dst, strlen(dst)); // strlen stops at an embedded NUL
}

// ── Protobuf writer ────────────────────────────────────────────────────────

// Write cursor; ok latches false on the first overflow, later writes are skipped
typedef struct {
    uint8_t *out; // Output buffer
    size_t   cap; // Capacity of out
    size_t   off; // Bytes written so far
    bool     ok; // False once a write did not fit
} mt_pb_w_t;

// Append a varint
static void mt_pbw_varint(mt_pb_w_t *w, uint64_t v)
{
    if (!w->ok) {
        return;
    }
    size_t n = mt_wire_varint_put(v, w->out + w->off, w->cap - w->off);
    if (n == 0) {
        w->ok = false; // Did not fit
    }
    w->off += n;
}

// Append a field key: (field << 3) | wire type
static void mt_pbw_tag(mt_pb_w_t *w, uint32_t field, uint8_t wire)
{
    mt_pbw_varint(w, ((uint64_t)field << 3) | wire);
}

// Append raw bytes
static void mt_pbw_raw(mt_pb_w_t *w, const void *src, size_t len)
{
    if (!w->ok) {
        return;
    }
    if (w->cap - w->off < len) { // Does not fit
        w->ok = false;
        return;
    }
    if (len > 0) {
        memcpy(w->out + w->off, src, len);
    }
    w->off += len;
}

// Append a fixed32 field: key + 4 bytes LE
static void mt_pbw_fixed32(mt_pb_w_t *w, uint32_t field, uint32_t v)
{
    uint8_t b[4];
    mt_put_u32le(b, v);
    mt_pbw_tag(w, field, PB_WT_32BIT);
    mt_pbw_raw(w, b, sizeof(b));
}

// Append a length-delimited field: key, length, bytes
static void mt_pbw_bytes(mt_pb_w_t *w, uint32_t field, const void *src, size_t len)
{
    mt_pbw_tag(w, field, PB_WT_STRING);
    mt_pbw_varint(w, len);
    mt_pbw_raw(w, src, len);
}

// Largest length <= max that does not split a UTF-8 sequence
static size_t mt_utf8_cut(const char *s, size_t max)
{
    size_t len = strlen(s);
    if (len <= max) {
        return len;
    }
    while (max > 0 && ((uint8_t)s[max] & 0xC0) == 0x80) { // Cut lands inside a sequence: back up to its lead byte
        max--;
    }
    return max;
}

// ── Data ───────────────────────────────────────────────────────────────────

size_t mt_wire_data_encode(const mt_wire_data_t *d, uint8_t *out, size_t cap)
{
    // Reject a payload over 233 bytes or a NULL payload with a length
    if (d == NULL || out == NULL || d->payload_len > MT_WIRE_PAYLOAD_MAX ||
            (d->payload_len > 0 && d->payload == NULL)) {
        return 0;
    }
    mt_pb_w_t w = { .out = out, .cap = cap, .off = 0, .ok = true };

    // Field 1 portnum, omitted when 0
    if (d->portnum != 0) {
        mt_pbw_tag(&w, 1, PB_WT_VARINT);
        mt_pbw_varint(&w, d->portnum); // UENUM: unsigned, as pb_encode
    }
    // Field 2 payload, omitted when empty
    if (d->payload_len > 0) {
        mt_pbw_bytes(&w, 2, d->payload, d->payload_len);
    }
    // Field 3 want_response, only when set
    if (d->want_response) {
        mt_pbw_tag(&w, 3, PB_WT_VARINT);
        mt_pbw_varint(&w, 1);
    }
    // Fields 4..8: dest, source, request_id, reply_id, emoji; zeros omitted
    const uint32_t fixed[5] = { d->dest, d->source, d->request_id, d->reply_id, d->emoji };
    for (uint32_t i = 0; i < 5; i++) {
        if (fixed[i] != 0) {
            mt_pbw_fixed32(&w, 4 + i, fixed[i]);
        }
    }
    // optional bitfield: FW always sets it on originated packets (bit 1 = want_response)
    uint8_t bitfield = (uint8_t)(d->bitfield | (d->want_response ? MT_WIRE_BITFIELD_WANT_RESPONSE : 0));
    mt_pbw_tag(&w, 9, PB_WT_VARINT);
    mt_pbw_varint(&w, bitfield);

    return w.ok ? w.off : 0; // 0 if anything overflowed cap
}

bool mt_wire_data_decode(const uint8_t *buf, size_t len, mt_wire_data_t *out)
{
    if (out == NULL || (len > 0 && buf == NULL)) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    // payload is never NULL after a decode, even for an empty buffer
    static const uint8_t k_empty = 0;
    out->payload = (buf != NULL) ? buf : &k_empty;

    mt_pb_t s;
    mt_pb_init(&s, buf, len);
    bool want_response = false; // Field 3; merged with bitfield bit 1 at the end
    // Walk fields until the buffer ends cleanly
    for (;;) {
        uint32_t field;
        uint8_t  wire;
        int r = mt_pb_tag(&s, &field, &wire);
        if (r == 0) { // Clean end of buffer
            break;
        }
        if (r < 0) { // Malformed tag or field 0
            return false;
        }

        // Known fields must carry their declared wire type ("wrong wire type")
        switch (field) {
        case 1: // portnum (enum)
            if (wire != PB_WT_VARINT || !mt_pb_uenum(&s, &out->portnum)) {
                return false;
            }
            break;
        case 2: { // payload (bytes, max 233)
            const uint8_t *ptr;
            uint32_t n;
            if (wire != PB_WT_STRING || !mt_pb_bytes(&s, &ptr, &n) || n > MT_WIRE_PAYLOAD_MAX) {
                return false;
            }
            out->payload     = ptr; // Points into buf
            out->payload_len = (uint16_t)n;
            break;
        }
        case 3: // want_response (bool)
            if (wire != PB_WT_VARINT || !mt_pb_bool(&s, &want_response)) {
                return false;
            }
            break;
        case 4: // dest .. emoji (fixed32)
        case 5:
        case 6:
        case 7:
        case 8: {
            uint32_t v;
            if (wire != PB_WT_32BIT || !mt_pb_fixed32(&s, &v)) {
                return false;
            }
            if (field == 4) {
                out->dest = v;
            } else if (field == 5) {
                out->source = v;
            } else if (field == 6) {
                out->request_id = v;
            } else if (field == 7) {
                out->reply_id = v;
            } else {
                out->emoji = v;
            }
            break;
        }
        case 9: { // optional bitfield (uint32, int_size:8: > 255 is "integer too large")
            uint64_t v;
            if (wire != PB_WT_VARINT || !mt_pb_varint(&s, &v) || v > 0xFF) {
                return false;
            }
            out->has_bitfield = true;
            out->bitfield     = (uint8_t)v;
            break;
        }
        case 10: { // xeddsa_signature: FW drops any size but 0 or 64
            const uint8_t *ptr;
            uint32_t n;
            if (wire != PB_WT_STRING || !mt_pb_bytes(&s, &ptr, &n) ||
                    (n != 0 && n != MT_WIRE_SIG_LEN)) {
                return false;
            }
            out->has_signature = (n == MT_WIRE_SIG_LEN); // Presence only; never verified
            break;
        }
        default: // Unknown field: skip by wire type
            if (!mt_pb_skip(&s, wire)) {
                return false;
            }
            break;
        }
    }
    // Field 3 or bitfield bit 1 sets want_response
    out->want_response = want_response ||
                         (out->has_bitfield && (out->bitfield & MT_WIRE_BITFIELD_WANT_RESPONSE));
    return true;
}

// ── User ───────────────────────────────────────────────────────────────────

size_t mt_wire_user_encode(const char *id, const char *long_name, const char *short_name,
                           uint8_t *out, size_t cap)
{
    if (out == NULL) {
        return 0;
    }
    // Fields 1..3 (id, long_name, short_name) with their TX byte limits
    const char  *str[3] = { id, long_name, short_name };
    const size_t max[3] = { MT_WIRE_USER_ID_MAX, MT_WIRE_USER_LONG_TX_MAX, MT_WIRE_USER_SHORT_MAX };
    mt_pb_w_t w = { .out = out, .cap = cap, .off = 0, .ok = true };

    for (uint32_t i = 0; i < 3; i++) {
        if (str[i] == NULL) { // NULL: field omitted
            continue;
        }
        size_t n = mt_utf8_cut(str[i], max[i]); // Cut on a UTF-8 boundary
        if (!mt_wire_utf8_valid((const uint8_t *)str[i], n)) {
            return 0; // FW (PB_VALIDATE_UTF8) would reject the whole User
        }
        if (n > 0) { // Empty strings are omitted
            mt_pbw_bytes(&w, i + 1, str[i], n); // Field number = index + 1
        }
    }
    mt_pbw_tag(&w, 7, PB_WT_VARINT); // role
    mt_pbw_varint(&w, MT_WIRE_ROLE_CLIENT_MUTE); // Never rebroadcasts
    mt_pbw_tag(&w, 9, PB_WT_VARINT); // is_unmessagable: no PKI, FW peers cannot DM us
    mt_pbw_varint(&w, 1);

    return w.ok ? w.off : 0; // 0 if anything overflowed cap
}

bool mt_wire_user_decode(const uint8_t *buf, size_t len, mt_wire_user_t *out)
{
    if (out == NULL || (len > 0 && buf == NULL)) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    mt_pb_t s;
    mt_pb_init(&s, buf, len);
    // Walk fields until the buffer ends cleanly
    for (;;) {
        uint32_t field;
        uint8_t  wire;
        int r = mt_pb_tag(&s, &field, &wire);
        if (r == 0) { // Clean end of buffer
            break;
        }
        if (r < 0) { // Malformed tag or field 0
            return false;
        }

        bool ok; // Right wire type, not truncated, within limits
        switch (field) {
        case 1: // id
            ok = (wire == PB_WT_STRING) && mt_pb_string(&s, out->id, sizeof(out->id));
            break;
        case 2: // long_name
            ok = (wire == PB_WT_STRING) && mt_pb_string(&s, out->long_name, sizeof(out->long_name));
            break;
        case 3: // short_name
            ok = (wire == PB_WT_STRING) && mt_pb_string(&s, out->short_name, sizeof(out->short_name));
            break;
        case 4:   // macaddr: fixed_length 6 (empty allowed)
        case 8: { // public_key: max 32
            const uint8_t *ptr;
            uint32_t n;
            ok = (wire == PB_WT_STRING) && mt_pb_bytes(&s, &ptr, &n) &&
                 ((field == 4) ? (n == 0 || n == 6) : (n <= 32));
            if (ok && field == 8) {
                out->has_public_key = (n > 0); // PKI-capable sender
            }
            break;
        }
        case 5: { // hw_model (enum)
            uint32_t v;
            ok = (wire == PB_WT_VARINT) && mt_pb_uenum(&s, &v); // Validated only; value unused
            break;
        }
        case 6: // is_licensed
            ok = (wire == PB_WT_VARINT) && mt_pb_bool(&s, &out->is_licensed);
            break;
        case 7: // role
            ok = (wire == PB_WT_VARINT) && mt_pb_uenum(&s, &out->role);
            break;
        case 9: // is_unmessagable
            ok = (wire == PB_WT_VARINT) && mt_pb_bool(&s, &out->is_unmessagable);
            out->has_unmessagable = ok; // Field was present
            break;
        default: // Unknown field: skip by wire type
            ok = mt_pb_skip(&s, wire);
            break;
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

// ── Position ───────────────────────────────────────────────────────────────

bool mt_wire_position_decode(const uint8_t *buf, size_t len, mt_wire_position_t *out)
{
    if (out == NULL || (len > 0 && buf == NULL)) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    mt_pb_t s;
    mt_pb_init(&s, buf, len);
    // Walk fields until the buffer ends cleanly
    for (;;) {
        uint32_t field;
        uint8_t  wire;
        int r = mt_pb_tag(&s, &field, &wire);
        if (r == 0) { // Clean end of buffer
            break;
        }
        if (r < 0) { // Malformed tag or field 0
            return false;
        }

        uint32_t v = 0; // Raw value of fields 1..4
        bool ok;
        switch (field) {
        case 1: // latitude_i (sfixed32)
        case 2: // longitude_i (sfixed32)
        case 4: // time (fixed32)
            ok = (wire == PB_WT_32BIT) && mt_pb_fixed32(&s, &v);
            break;
        case 3: // altitude (int32)
            ok = (wire == PB_WT_VARINT) && mt_pb_int32(&s, &v);
            break;
        default: // Other fields: skip by wire type
            ok = mt_pb_skip(&s, wire);
            break;
        }
        if (!ok) {
            return false;
        }
        // Store fields 1..4; signed ones reinterpret the raw bits
        if (field == 1) {
            out->lat_i   = (int32_t)v;
            out->has_lat = true;
        } else if (field == 2) {
            out->lon_i   = (int32_t)v;
            out->has_lon = true;
        } else if (field == 3) {
            out->alt_m   = (int32_t)v;
            out->has_alt = true;
        } else if (field == 4) {
            out->time = v;
        }
    }
    return true;
}

// ── Frames ─────────────────────────────────────────────────────────────────

size_t mt_wire_frame_build(const mt_wire_header_t *hdr, const mt_wire_key_t *key,
                           const uint8_t *data, size_t data_len, uint8_t *out, size_t cap)
{
    // Data must fit its 239-byte budget and out must hold header + data
    if (hdr == NULL || key == NULL || out == NULL || data_len > MT_WIRE_DATA_MAX ||
            (data_len > 0 && data == NULL) || cap < MT_WIRE_HEADER_LEN + data_len) {
        return 0;
    }
    if (data_len > 0) {
        memmove(out + MT_WIRE_HEADER_LEN, data, data_len); // data may already sit at out + 16
    }
    mt_wire_header_pack(hdr, out); // Plaintext 16-byte header
    // Encrypt the Data in place; header id and from form the nonce
    if (!mt_wire_crypt(key, hdr->id, hdr->from, out + MT_WIRE_HEADER_LEN, data_len)) {
        return 0;
    }
    return MT_WIRE_HEADER_LEN + data_len;
}

bool mt_wire_frame_open(const uint8_t *frame, size_t len, const mt_wire_key_t *key,
                        uint8_t *scratch, size_t cap, mt_wire_data_t *out)
{
    // Need a whole header and room in scratch for the rest
    if (frame == NULL || key == NULL || scratch == NULL || out == NULL ||
            len < MT_WIRE_HEADER_LEN || len - MT_WIRE_HEADER_LEN > cap) {
        return false;
    }
    size_t n = len - MT_WIRE_HEADER_LEN;
    // Decrypt a copy; frame stays intact for the next candidate key
    if (n > 0) {
        memcpy(scratch, frame + MT_WIRE_HEADER_LEN, n);
    }
    uint32_t from = mt_get_u32le(frame + 4); // Header from (bytes 4..7)
    uint32_t id   = mt_get_u32le(frame + 8); // Header id (bytes 8..11)
    if (!mt_wire_crypt(key, id, from, scratch, n)) {
        return false;
    }
    // FW's per-channel acceptance: Data decodes with a non-zero portnum
    return mt_wire_data_decode(scratch, n, out) && out->portnum != MT_WIRE_PORT_UNKNOWN;
}
