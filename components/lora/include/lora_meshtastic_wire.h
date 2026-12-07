#ifndef LORA_MESHTASTIC_WIRE_H
#define LORA_MESHTASTIC_WIRE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "lora_pcp.h" // lora_region_t

// ───────────────────────────────────────────────────────────────────────────
// Meshtastic wire layer: pure functions, no RTOS / radio / NVS (host-testable).
// Every function is reentrant. Verified against meshtastic/firmware 4b86cf7c and
// meshtastic/protobufs 24998469:
//   presets   MeshRadio.h params, DisplayFormatters.cpp names, RadioInterface.cpp
//             region lists; LDRO = RadioLib auto rule (2^SF / BW >= 16 ms)
//   slots     numSlots = round(span / bw); slot = pin, else djb2(name) % n + 1;
//             centre = lo + bw/2 + (slot-1)*bw (spacing = padding = 0 everywhere)
//   channels  Channels::getKey PSK expansion; hash = xorHash(name) ^ xorHash(key)
//   crypto    AES-128/256-CTR, nonce = packetId (8 LE) | from (4 LE) | 0 (4)
//   protobuf  meshtastic.Data / User / Position, nanopb 0.4.93 decode semantics
//             (FW builds with PB_VALIDATE_UTF8, so User strings must be UTF-8)
// On air: [16-byte header][AES-CTR(Data protobuf)], frame <= 255 bytes.
// ───────────────────────────────────────────────────────────────────────────

#define MT_WIRE_HEADER_LEN   16
#define MT_WIRE_FRAME_MAX    255 // MAX_LORA_PAYLOAD_LEN, header included
#define MT_WIRE_DATA_MAX     (MT_WIRE_FRAME_MAX - MT_WIRE_HEADER_LEN) // 239: encoded Data budget
#define MT_WIRE_PAYLOAD_MAX  233 // Data.payload nanopb max_size (DATA_PAYLOAD_LEN)
#define MT_WIRE_TEXT_MAX     232 // Largest text whose Data (portnum + payload + bitfield) fits 239
#define MT_WIRE_SIG_LEN      64  // Data.xeddsa_signature: absent/empty or exactly 64 bytes

#define MT_WIRE_BROADCAST         0xFFFFFFFFu
#define MT_WIRE_HOP_LIMIT_DEFAULT 3    // HOP_RELIABLE
#define MT_WIRE_FLAGS_BCAST       0x63 // Originated broadcast: hop_limit 3 | hop_start 3

// PacketHeader.flags layout
#define MT_WIRE_FLAG_HOP_LIMIT_MASK  0x07
#define MT_WIRE_FLAG_WANT_ACK        0x08
#define MT_WIRE_FLAG_VIA_MQTT        0x10
#define MT_WIRE_FLAG_HOP_START_MASK  0xE0
#define MT_WIRE_FLAG_HOP_START_SHIFT 5

// Data.bitfield bits
#define MT_WIRE_BITFIELD_OK_TO_MQTT    0x01
#define MT_WIRE_BITFIELD_WANT_RESPONSE 0x02 // Mirrors want_response
#define MT_WIRE_BITFIELD_IS_AUTOMATION 0x04

// PortNum values (portnums.proto)
#define MT_WIRE_PORT_UNKNOWN    0
#define MT_WIRE_PORT_TEXT       1
#define MT_WIRE_PORT_POSITION   3
#define MT_WIRE_PORT_NODEINFO   4
#define MT_WIRE_PORT_ROUTING    5
#define MT_WIRE_PORT_TELEMETRY  67
#define MT_WIRE_PORT_TRACEROUTE 70

#define MT_WIRE_ROLE_CLIENT_MUTE 1 // Config.DeviceConfig.Role: never rebroadcasts

// Channel settings limits
#define MT_WIRE_CHAN_NAME_MAX 11   // UTF-8 bytes (nanopb char name[12])
#define MT_WIRE_PSK_MAX       32
#define MT_WIRE_PSK_DEFAULT   0x01 // 1-byte stored PSK selecting the default key ("AQ==")

// User string limits (bytes, excluding NUL)
#define MT_WIRE_USER_ID_MAX      15 // nanopb max_size 16
#define MT_WIRE_USER_LONG_MAX    39 // Decode limit (nanopb max_size 40)
#define MT_WIRE_USER_LONG_TX_MAX 24 // Encode limit (FW clamps stored/sent long names to 24)
#define MT_WIRE_USER_SHORT_MAX   4  // nanopb max_size 5

// ── Modem presets ──────────────────────────────────────────────────────────

/**
 * @brief Meshtastic modem preset. Values = Config.LoRaConfig.ModemPreset (persisted).
 */
typedef enum {
    MT_WIRE_PRESET_LONG_FAST      = 0,
    MT_WIRE_PRESET_LONG_SLOW      = 1,
    MT_WIRE_PRESET_VERY_LONG_SLOW = 2, // Deprecated: never legal (display name "Invalid")
    MT_WIRE_PRESET_MEDIUM_SLOW    = 3,
    MT_WIRE_PRESET_MEDIUM_FAST    = 4,
    MT_WIRE_PRESET_SHORT_SLOW     = 5,
    MT_WIRE_PRESET_SHORT_FAST     = 6,
    MT_WIRE_PRESET_LONG_MODERATE  = 7,
    MT_WIRE_PRESET_SHORT_TURBO    = 8,
    MT_WIRE_PRESET_LONG_TURBO     = 9,
    MT_WIRE_PRESET_LITE_FAST      = 10, // EU_866 only: never legal here
    MT_WIRE_PRESET_LITE_SLOW      = 11, // EU_866 only: never legal here
    MT_WIRE_PRESET_NARROW_FAST    = 12, // EU_N_868 / ham only: never legal here
    MT_WIRE_PRESET_NARROW_SLOW    = 13, // EU_N_868 / ham only: never legal here
    MT_WIRE_PRESET_TINY_FAST      = 14, // Licensed ham 2 m only: never legal here
    MT_WIRE_PRESET_TINY_SLOW      = 15, // Licensed ham 2 m only: never legal here
    MT_WIRE_PRESET_MEDIUM_TURBO   = 16,
    MT_WIRE_PRESET_COUNT                // Not a preset; count for range checks
} mt_wire_preset_t;

#define MT_WIRE_PRESET_DEFAULT MT_WIRE_PRESET_LONG_FAST // Region default for all 11 regions

/**
 * @brief PHY parameters of one preset
 */
typedef struct {
    const char *name;  // Display name; hashed for channel hash + slot when a channel name is empty
    uint32_t    bw_hz; // Bandwidth (non-wide LoRa), e.g. 250000; TINY = 15600
    uint8_t     sf;    // Spreading factor 7..12
    uint8_t     cr;    // Coding-rate denominator (5 = 4/5)
    uint8_t     ldro;  // 1 if low-data-rate optimisation is on (RadioLib auto rule)
} mt_wire_preset_info_t;

/**
 * @brief Parameters of @p preset
 *
 * @returns Static row, or NULL if @p preset is out of range
 */
const mt_wire_preset_info_t *mt_wire_preset_info(mt_wire_preset_t preset);

/**
 * @brief True if Meshtastic offers @p preset in @p region: the STD list (LongFast,
 *        LongSlow, MediumSlow, MediumFast, ShortSlow, ShortFast, LongMod, ShortTurbo,
 *        LongTurbo, MediumTurbo) everywhere except EU, which drops the three TURBO
 *        presets. VeryLongSlow / Lite / Narrow / Tiny are never legal.
 */
bool mt_wire_preset_legal(mt_wire_preset_t preset, lora_region_t region);

// ── Frequency slots ────────────────────────────────────────────────────────

/**
 * @brief djb2 over the bytes of a NUL-terminated string (NULL hashes as "")
 */
uint32_t mt_wire_djb2(const char *s);

/**
 * @brief Frequency slots of width @p bw_hz in the band [lo, hi]:
 *        round((hi - lo) / bw), exact integer form of the FW float math.
 *
 * @returns 0 if the band is narrower than one slot (preset unusable there)
 */
uint32_t mt_wire_num_slots(uint32_t band_lo_hz, uint32_t band_hi_hz, uint32_t bw_hz);

/**
 * @brief 1-based frequency slot (Meshtastic channel_num)
 *
 * @param [in] primary_name Stored primary channel name ("" / NULL / "Default" =
 *                          the preset display name)
 * @param [in] preset       Active preset (supplies the display name)
 * @param [in] pin          1-based slot pin; 0, or a pin > @p num_slots, is ignored
 *                          and the name hash decides
 * @param [in] num_slots    From mt_wire_num_slots()
 *
 * @returns @p pin if 1..num_slots, else djb2(effective name) % num_slots + 1
 *          (1 when @p num_slots is 0, as FW does)
 */
uint32_t mt_wire_slot(const char *primary_name, mt_wire_preset_t preset,
                      uint32_t pin, uint32_t num_slots);

/**
 * @brief Centre frequency of 1-based @p slot: lo + bw/2 + (slot - 1) * bw
 *
 * @returns Hz, or 0 if @p slot is 0 or the result overflows
 */
uint32_t mt_wire_slot_freq_hz(uint32_t band_lo_hz, uint32_t bw_hz, uint32_t slot);

/**
 * @brief Resolved RF placement of the primary channel
 */
typedef struct {
    uint32_t freq_hz;   // Centre frequency
    uint32_t num_slots; // Slots for this preset's bandwidth
    uint32_t slot;      // Effective 1-based slot
    bool     pinned;    // True if the pin was in range and chose the slot
} mt_wire_rf_t;

/**
 * @brief Resolve the radio frequency for @p preset in band [lo, hi]
 *        (lora_region_params_t.band_lo_hz / band_hi_hz)
 *
 * @param [in]  preset       Active preset (legality is the caller's check)
 * @param [in]  band_lo_hz   Region freqStart
 * @param [in]  band_hi_hz   Region freqEnd
 * @param [in]  primary_name Stored primary channel name ("" = preset display name)
 * @param [in]  pin          1-based slot pin, 0 = auto
 * @param [out] out          Result
 *
 * @returns false if @p preset is out of range or the band is narrower than its BW
 */
bool mt_wire_rf_resolve(mt_wire_preset_t preset, uint32_t band_lo_hz, uint32_t band_hi_hz,
                        const char *primary_name, uint32_t pin, mt_wire_rf_t *out);

// ── Channels ───────────────────────────────────────────────────────────────

/**
 * @brief Effective channel key (Channels::getKey). Bytes past @p len are zero.
 */
typedef struct {
    uint8_t bytes[MT_WIRE_PSK_MAX];
    uint8_t len; // 0 = no encryption, 16 = AES-128, 32 = AES-256
} mt_wire_key_t;

/**
 * @brief Expand a stored PSK into the effective key:
 *          0 bytes   primary: no encryption; secondary: the primary's effective key
 *          1 byte    0x00: no encryption; N: default key with last byte N
 *          2..16     zero-padded AES-128;  17..32  zero-padded AES-256
 *
 * @param [in]  psk         Stored PSK (NULL allowed when @p psk_len is 0)
 * @param [in]  psk_len     0..32
 * @param [in]  is_primary  True for the primary channel (slot 0)
 * @param [in]  primary_key The primary's effective key; required for a secondary
 *                          with an empty PSK (may alias @p out)
 * @param [out] out         Effective key
 *
 * @returns false on @p psk_len > 32, or an empty-PSK secondary without a valid
 *          @p primary_key
 */
bool mt_wire_psk_expand(const uint8_t *psk, size_t psk_len, bool is_primary,
                        const mt_wire_key_t *primary_key, mt_wire_key_t *out);

/**
 * @brief Name used for hashing and slot selection: @p name, or the preset display
 *        name when @p name is NULL, "" or the legacy "Default" (FW rewrites it to "")
 *
 * @returns Never NULL ("Invalid" for an out-of-range preset, as FW does)
 */
const char *mt_wire_effective_name(const char *name, mt_wire_preset_t preset);

/**
 * @brief XOR of @p len bytes (0 for an empty buffer)
 */
uint8_t mt_wire_xor_hash(const uint8_t *p, size_t len);

/**
 * @brief Channel hash byte (PacketHeader.channel):
 *        xorHash(effective name) ^ xorHash(expanded key). use_aead channels are
 *        not supported, so the 0xAE term never applies.
 *
 * @param [in] name   Stored channel name (effective-name rule applied here)
 * @param [in] preset Active preset
 * @param [in] key    Effective key from mt_wire_psk_expand()
 */
uint8_t mt_wire_channel_hash(const char *name, mt_wire_preset_t preset, const mt_wire_key_t *key);

/**
 * @brief True if @p name can be stored as a channel name: at most 11 bytes, valid
 *        UTF-8, no control characters. "" is valid (the default channel).
 */
bool mt_wire_channel_name_valid(const char *name);

/**
 * @brief Strict UTF-8 check (RFC 3629: no overlongs, surrogates or > U+10FFFF).
 *        Used as the tie-breaker when several channels decode one packet.
 */
bool mt_wire_utf8_valid(const uint8_t *s, size_t len);

// ── Crypto ─────────────────────────────────────────────────────────────────

/**
 * @brief AES-CTR initial counter block: packetId (8 LE) | from (4 LE) | 0 0 0 0
 */
void mt_wire_nonce(uint32_t packet_id, uint32_t from, uint8_t nonce[16]);

/**
 * @brief Encrypt or decrypt @p buf in place (CTR: same operation). A 0-length key
 *        is a plaintext channel: @p buf is left unchanged.
 *
 * @param [in]     key       Effective key (len 0, 16 or 32)
 * @param [in]     packet_id Header id
 * @param [in]     from      Header from (original sender)
 * @param [in,out] buf       Data protobuf bytes
 * @param [in]     len       At most 256
 *
 * @returns false on a bad key length, @p len > 256 or a crypto failure
 */
bool mt_wire_crypt(const mt_wire_key_t *key, uint32_t packet_id, uint32_t from,
                   uint8_t *buf, size_t len);

/**
 * @brief Fresh non-zero random packet id (CSPRNG). Use a new one for every
 *        transmission, including per-channel copies of one message.
 */
uint32_t mt_wire_packet_id(void);

// ── PacketHeader ───────────────────────────────────────────────────────────

/**
 * @brief 16-byte on-air PacketHeader (all integers little-endian on air)
 */
typedef struct {
    uint32_t to;         // Destination node, MT_WIRE_BROADCAST for all
    uint32_t from;       // Original sender (never 0)
    uint32_t id;         // Packet id (non-zero for anything we send)
    uint8_t  flags;      // hop_limit | want_ack | via_mqtt | hop_start
    uint8_t  channel;    // Channel hash
    uint8_t  next_hop;   // 0 = no preference
    uint8_t  relay_node; // Low byte of the transmitting node (0 -> 0xFF)
} mt_wire_header_t;

/**
 * @brief Serialize @p h into 16 bytes
 */
void mt_wire_header_pack(const mt_wire_header_t *h, uint8_t out[MT_WIRE_HEADER_LEN]);

/**
 * @brief Parse a received frame's header. As FW does, next_hop and relay_node read
 *        as 0 when hop_start is 0 (pre-2.3 sender).
 *
 * @returns false if @p len < 16 or from == 0 (FW drops both)
 */
bool mt_wire_header_unpack(const uint8_t *frame, size_t len, mt_wire_header_t *h);

/**
 * @brief Flags byte: (hop_limit & 7) | want_ack << 3 | (hop_start & 7) << 5, via_mqtt 0
 */
uint8_t mt_wire_flags(uint8_t hop_limit, bool want_ack, uint8_t hop_start);

/**
 * @brief Hops a received packet has taken: hop_start - hop_limit (0 if hop_start
 *        is 0 or below hop_limit)
 */
uint8_t mt_wire_hops_taken(uint8_t flags);

/**
 * @brief relay_node byte for a node: its low byte, with 0 mapped to 0xFF
 */
uint8_t mt_wire_relay_node(uint32_t node_num);

/**
 * @brief Header for a packet we originate: hop_limit = hop_start = 3, want_ack 0,
 *        next_hop 0, relay_node from @p from. For @p to = MT_WIRE_BROADCAST the
 *        flags are MT_WIRE_FLAGS_BCAST (0x63).
 */
void mt_wire_header_originate(mt_wire_header_t *h, uint32_t to, uint32_t from,
                              uint32_t id, uint8_t channel_hash);

// ── Protobuf ───────────────────────────────────────────────────────────────

/**
 * @brief Bytes needed to encode @p v as a varint (1..10)
 */
size_t mt_wire_varint_len(uint64_t v);

/**
 * @brief Write @p v as a varint
 *
 * @returns Bytes written, 0 if @p cap is too small
 */
size_t mt_wire_varint_put(uint64_t v, uint8_t *out, size_t cap);

/**
 * @brief Read a varint at *@p p (nanopb pb_decode_varint: at most 10 bytes, no
 *        bits above 64), advancing *@p p
 *
 * @returns false on truncation or overflow
 */
bool mt_wire_varint_get(const uint8_t **p, const uint8_t *end, uint64_t *out);

/**
 * @brief meshtastic.Data, decoded (or to encode)
 */
typedef struct {
    uint32_t       portnum;       // 0 = UNKNOWN_APP (a decode the caller must reject)
    const uint8_t *payload;       // Points into the decoded buffer; never NULL after a decode
    uint16_t       payload_len;   // <= MT_WIRE_PAYLOAD_MAX
    bool           want_response; // Decode: field 3 || bitfield bit 1. Encode: field 3 + bit 1
    uint32_t       dest;          // fixed32 fields 4..8; 0 = absent / not encoded
    uint32_t       source;
    uint32_t       request_id;    // Set on replies: the request's packet id
    uint32_t       reply_id;
    uint32_t       emoji;
    bool           has_bitfield;  // Decode only; encode always emits field 9
    uint8_t        bitfield;      // Decode: raw. Encode: extra bits (bit 1 comes from want_response)
    bool           has_signature; // Decode only: 64-byte xeddsa_signature present (never verified)
} mt_wire_data_t;

/**
 * @brief Encode Data in field order: portnum, payload (if non-empty), want_response
 *        (if set), non-zero fixed32 fields, then ALWAYS bitfield (field 9, "48 00"
 *        when 0) as FW does. Never emits xeddsa_signature.
 *        {TEXT, "Hi"} encodes to 08 01 12 02 48 69 48 00.
 *
 * @returns Encoded length, 0 if d->payload_len > 233 or @p cap is too small
 */
size_t mt_wire_data_encode(const mt_wire_data_t *d, uint8_t *out, size_t cap);

/**
 * @brief Decode Data with nanopb semantics: known fields must carry their declared
 *        wire type; unknown fields of wire type 0/1/2/5 are skipped, others fail;
 *        truncation fails; payload > 233 bytes, bitfield > 255 or an
 *        xeddsa_signature that is neither empty nor 64 bytes fails. Duplicate
 *        fields: last wins. Does NOT check portnum (callers require != 0).
 *
 * @returns true if @p buf parses as a whole
 */
bool mt_wire_data_decode(const uint8_t *buf, size_t len, mt_wire_data_t *out);

/**
 * @brief meshtastic.User, decoded (NODEINFO_APP payload)
 */
typedef struct {
    char     id[MT_WIRE_USER_ID_MAX + 1];
    char     long_name[MT_WIRE_USER_LONG_MAX + 1];
    char     short_name[MT_WIRE_USER_SHORT_MAX + 1];
    uint32_t role;            // Config.DeviceConfig.Role
    bool     is_licensed;
    bool     has_public_key;  // Non-empty public_key (PKI-capable sender)
    bool     has_unmessagable;
    bool     is_unmessagable;
} mt_wire_user_t;

/**
 * @brief Encode our User: id (1), long_name (2), short_name (3), role (7) =
 *        CLIENT_MUTE, is_unmessagable (9) = true (we cannot receive PKI DMs).
 *        Strings are cut on a UTF-8 boundary to 15 / 24 / 4 bytes; empty ones are
 *        omitted.
 *
 * @returns Encoded length, 0 if a string is not valid UTF-8 or @p cap is too small
 */
size_t mt_wire_user_encode(const char *id, const char *long_name, const char *short_name,
                           uint8_t *out, size_t cap);

/**
 * @brief Decode a User with nanopb semantics: id / long_name / short_name must fit
 *        15 / 39 / 4 bytes and be valid UTF-8 (FW rejects the NodeInfo otherwise);
 *        macaddr must be 0 or 6 bytes, public_key <= 32; unknown fields skipped.
 *
 * @returns true if @p buf parses as a whole
 */
bool mt_wire_user_decode(const uint8_t *buf, size_t len, mt_wire_user_t *out);

/**
 * @brief meshtastic.Position subset for debug logging (integers only)
 */
typedef struct {
    bool     has_lat;
    bool     has_lon;
    bool     has_alt;
    int32_t  lat_i; // Degrees x 1e7
    int32_t  lon_i; // Degrees x 1e7
    int32_t  alt_m; // Metres above MSL
    uint32_t time;  // Unix seconds (0 = unknown)
} mt_wire_position_t;

/**
 * @brief Decode latitude_i (1), longitude_i (2), altitude (3) and time (4);
 *        other fields are skipped by wire type
 *
 * @returns false on malformed input or a wrong wire type on fields 1..4
 */
bool mt_wire_position_decode(const uint8_t *buf, size_t len, mt_wire_position_t *out);

// ── Frames ─────────────────────────────────────────────────────────────────

/**
 * @brief Build a frame: header + Data encrypted with @p key
 *
 * @param [in]  hdr      Header (id/from also form the nonce)
 * @param [in]  key      Channel's effective key (len 0 = plaintext)
 * @param [in]  data     Encoded Data (may alias @p out + 16)
 * @param [in]  data_len At most MT_WIRE_DATA_MAX
 * @param [out] out      Frame buffer
 * @param [in]  cap      Capacity of @p out
 *
 * @returns Frame length (16 + data_len), 0 on error
 */
size_t mt_wire_frame_build(const mt_wire_header_t *hdr, const mt_wire_key_t *key,
                           const uint8_t *data, size_t data_len, uint8_t *out, size_t cap);

/**
 * @brief Try one candidate channel on a received frame: copy the payload into
 *        @p scratch, decrypt with @p key, decode Data and require portnum != 0
 *        (FW's per-channel acceptance test; no payload/UTF-8 check).
 *
 * @param [in]  frame   Whole frame (header included), length >= 16
 * @param [in]  len     Frame length
 * @param [in]  key     Candidate channel's effective key
 * @param [out] scratch Decrypt buffer (>= len - 16 bytes); @p out points into it
 * @param [in]  cap     Capacity of @p scratch
 * @param [out] out     Decoded Data
 *
 * @returns true if this channel decodes the frame
 */
bool mt_wire_frame_open(const uint8_t *frame, size_t len, const mt_wire_key_t *key,
                        uint8_t *scratch, size_t cap, mt_wire_data_t *out);

#endif // LORA_MESHTASTIC_WIRE_H
