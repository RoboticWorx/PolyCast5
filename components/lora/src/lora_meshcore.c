// MeshCore client for PolyCast5 (companion-equivalent; never repeats).
//
// Ed25519 identity (made on the first portal session), signed ADVERTs, the Public /
// hashtag / private channels (GRP_TXT) and direct messages to contacts (TXT_MSG with
// ACK / PATH return), byte-compatible with stock MeshCore companions and repeaters.
// Name, radio, region scope, channels, contacts, identity and the emitted-timestamp
// high water persist in NVS (ns "mc_cfg"). Framing and crypto live in
// lora_meshcore_wire.c; the message log, node roster and portal TX queue in lora_mesh.c.
//
// Threading:
//   lora_task      lora_meshcore_run(): RX decode/verify/ACK, sole TX producer, identity,
//                  ECDH, DM retries, retunes, TX watchdog, NVS flushes (8 KB stack)
//   event handler  lora_meshcore_handle_irq(): copies frames into s_rx_q, re-arms RX
//   HTTP task      config_json / config_apply / text_max / dm_peer_valid: config only
//   esp_restart    mc_shutdown_flush() on the restarting task: contact / identity saves
//                  still pending
// s_radio_mtx serialises radio command sequences. s_cfg_mtx guards the name, radio
// config, channels and contacts against the HTTP task; only lora_task writes contacts.

#include "polycast5_macros.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_system.h" // esp_register_shutdown_handler
#include "esp_timer.h"
#include "nvs.h"

#include "cJSON.h"

#include "sx126x.h"

#include "lora_mesh.h"
#include "lora_mesh_crypto.h"
#include "lora_meshcore.h"
#include "lora_meshcore_wire.h"
#include "lora_pcp.h"   // Region NVS load + region table (band edges, duty cycle)
#include "lora_radio.h" // lora_radio_log_health (TX watchdog diagnostics)

static const char *TAG = "MESHCORE";

#define MC_TX_WATCHDOG_MS 10000 // Margin past a frame's airtime before TX_DONE counts as lost
#define MC_RX_WAIT_MS     50    // Run loop blocks this long on the RX queue
#define MC_RX_QUEUE_LEN   6     // Frames buffered from the event task to the run loop

#define MC_SEEN_MAX       160 // SimpleMeshTables ring
#define MC_ECHO_MAX       16  // Own sends remembered for heard-repeat counting
#define MC_OUTBOX_MAX     8   // Framed packets waiting for the radio
#define MC_DM_MAX         4   // DMs awaiting an ACK at once
#define MC_DM_ATTEMPTS    3   // Attempts 0..2
#define MC_DM_DEDUP_MAX   16  // Inbound DMs remembered so a retry is not logged twice
#define MC_DM_LATE_MAX    4   // Given-up DMs whose ACK still counts
#define MC_DM_LATE_MS     30000LL // meshcore-open / MeshCoreOne late-ACK grace
#define MC_PEER_SEARCH    24  // BaseChatMesh MAX_SEARCH_RESULTS
#define MC_GRP_SEARCH     4   // Mesh.cpp: channels tried per hash

#define MC_LBT_GIVEUP_MS  4000 // Dispatcher getCADFailMaxDuration: then transmit anyway
#define MC_LBT_RETRY_MS   120  // Mesh getCADFailRetryDelay: 120 x 1..3

#define MC_ADVERT_SESSION_MS (5LL * 60 * 1000)  // Session-start zero-hop advert: at most this often
#define MC_ADVERT_ZERO_MS    60000LL            // Portal zero-hop advert
#define MC_ADVERT_FLOOD_MS   (30LL * 60 * 1000) // Portal flood advert

#define MC_SAVE_MS        10000LL // Contacts / identity NVS flush, at most this often
#define MC_SHUTDOWN_WAIT_MS 500   // esp_restart flush: longest wait for s_cfg_mtx
#define MC_PATH_RETURN_MS 500     // Mesh.cpp: reciprocal PATH after a flooded PATH
#define MC_PATH_RETRY_MS  3000    // BaseChatMesh handleReturnPathRetry
#define MC_ID_TRIES       10      // Companion regenerates a reserved pub[0] up to 10 times

#define MC_NAME_MAX  31 // Node / channel name bytes
#define MC_SCOPE_MAX 23 // Region scope bytes (fits the NVS radio blob)

#define MC_REG_SYNC_WORD  0x0740 // LoRa sync word MSB/LSB
#define MC_REG_RX_HDR_CRC 0x076B // Bit 4: last LoRa header announced a payload CRC

// Persistence (one versioned blob per record; nvs_set_* hits flash immediately)
#define MC_NVS_NS       "mc_cfg"   // Namespace
#define MC_NVS_ID       "id"       // prv64 || pub32 blob
#define MC_NVS_NAME     "name"     // User node name string
#define MC_NVS_RADIO    "radio"    // mc_radio_nvs_t
#define MC_NVS_CHANS    "chans"    // mc_chans_nvs_t
#define MC_NVS_CONTACTS "contacts" // mc_contacts_nvs_t
#define MC_NVS_CLK      "clk"      // Emitted-timestamp high water (u32)
#define MC_NVS_VER      1          // Version byte of the radio / chans / contacts blobs

#define MC_JSON_STR_MAX 96 // Longest string mc_json_str() escapes

// Channel key help text for the portal (keyHint)
#define MC_KEY_HINT "32 or 64 hex chars, or base64 of a 16/32-byte key. Leave empty for a #hashtag " \
                    "channel (key from the exact name; most apps use lowercase). Random key makes a private channel."

// Store buffers must hold MeshCore's sizes; the scope must fit the wire
_Static_assert(LORA_MESH_TEXT_MAX >= MC_WIRE_MAX_TEXT_LEN, "store text cap must hold a MeshCore text");
_Static_assert(LORA_MESH_CHAN_NAME_MAX >= MC_NAME_MAX, "store channel name too short");
_Static_assert(LORA_MESH_NAME_MAX >= MC_NAME_MAX, "store sender name too short");
_Static_assert(MC_SCOPE_MAX <= MC_WIRE_REGION_NAME_MAX, "scope longer than the wire allows");

// NVS "radio" blob
typedef struct __attribute__((packed)) {
    uint8_t  ver;       // MC_NVS_VER
    int8_t   preset;    // k_presets index, -1 = custom
    uint8_t  sf;        // Spreading factor 5..12
    uint8_t  cr;        // 5..8 (4/5..4/8)
    uint8_t  path_hash; // Flood path hash size 1..3
    uint8_t  rsvd[3];   // Zero
    uint32_t freq_hz;   // Channel centre
    uint32_t bw_hz;     // Channel bandwidth
    char     scope[MC_SCOPE_MAX + 1]; // Region scope, "" = unscoped
} mc_radio_nvs_t;

// One channel slot (slot 0 = Public, fixed)
typedef struct __attribute__((packed)) {
    uint8_t used;    // 1 = slot in use
    uint8_t key_len; // 16 | 32
    char    name[MC_NAME_MAX + 1]; // NUL-terminated
    uint8_t secret[32];            // Key, zero-extended to 32 bytes
} mc_chan_nvs_t;

// NVS "chans" blob
typedef struct __attribute__((packed)) {
    uint8_t       ver;                       // MC_NVS_VER
    mc_chan_nvs_t ch[LORA_MESH_CHANNEL_MAX]; // Indexed by slot
} mc_chans_nvs_t;

// One contact (NVS layout)
typedef struct __attribute__((packed)) {
    uint8_t  pub[MC_WIRE_PUB_KEY_SIZE]; // Ed25519 public key
    char     name[MC_NAME_MAX + 1];
    uint8_t  type;         // MC_WIRE_ADV_TYPE_*
    uint32_t last_adv_ts;  // Their newest accepted advert timestamp (replay guard)
    uint32_t last_heard;   // Our clock when last heard
    uint8_t  out_path_len; // MC_WIRE_OUT_PATH_UNKNOWN = flood
    uint8_t  out_path[MC_WIRE_MAX_PATH_SIZE]; // Hop hashes of the direct route
} mc_contact_nvs_t;

// NVS "contacts" blob
typedef struct __attribute__((packed)) {
    uint8_t          ver;   // MC_NVS_VER
    uint8_t          count; // Entries used in c[], packed from 0
    mc_contact_nvs_t c[LORA_MESH_NODE_MAX];
} mc_contacts_nvs_t;

// Persisted layouts: a blob of another size loads as the default
_Static_assert(sizeof(mc_radio_nvs_t) == 40, "mc_cfg/radio blob layout");
_Static_assert(sizeof(mc_chans_nvs_t) == 1 + LORA_MESH_CHANNEL_MAX * 66, "mc_cfg/chans blob layout");
_Static_assert(sizeof(mc_contacts_nvs_t) == 2 + LORA_MESH_NODE_MAX * 138, "mc_cfg/contacts blob layout");

// Community preset (api.meshcore.nz) on a PolyCast5 band
typedef struct {
    const char   *name;      // Portal label
    lora_region_t region;    // Band it is offered on
    bool          dflt;      // The region's default
    uint32_t      freq_hz;   // Channel centre
    uint32_t      bw_hz;
    uint8_t       sf;        // Spreading factor
    uint8_t       cr;        // Coding rate denominator 5..8
    uint8_t       path_hash; // network_settings.path_hash_size (1 when absent)
} mc_preset_t;

// Ids persist in NVS: APPEND ONLY. 433 MHz and Vietnam presets have no PolyCast5 band
static const mc_preset_t k_presets[] = {
    // name, region, default, freq Hz, BW Hz, SF, CR 4/x, path hash bytes
    { "Australia",                 LORA_REGION_ANZ, true,  915800000, 250000, 10, 5, 2 },
    { "Australia (Narrow)",        LORA_REGION_ANZ, false, 916575000,  62500,  7, 7, 2 },
    { "Australia (Mid)",           LORA_REGION_ANZ, false, 915075000, 125000,  9, 5, 2 },
    { "Australia: SA, WA",         LORA_REGION_ANZ, false, 923125000,  62500,  8, 8, 2 },
    { "Australia: QLD",            LORA_REGION_ANZ, false, 923125000,  62500,  8, 5, 2 },
    { "Brazil",                    LORA_REGION_US,  false, 923125000,  62500,  8, 8, 1 },
    { "Canada",                    LORA_REGION_US,  false, 910525000,  62500,  7, 5, 3 },
    { "Costa Rica",                LORA_REGION_US,  false, 910525000, 125000, 11, 5, 1 },
    { "EU/UK (Narrow)",            LORA_REGION_EU,  true,  869618000,  62500,  8, 8, 1 },
    { "EU/UK (Deprecated)",        LORA_REGION_EU,  false, 869525000, 250000, 11, 5, 1 },
    { "Czech Republic (Narrow)",   LORA_REGION_EU,  false, 869432000,  62500,  7, 5, 2 },
    { "Hungary",                   LORA_REGION_EU,  false, 869618000,  62500,  7, 5, 2 },
    { "Netherlands",               LORA_REGION_EU,  false, 869618000,  62500,  7, 5, 1 },
    { "Netherlands (Limburg)",     LORA_REGION_EU,  false, 869618000,  62500,  8, 8, 2 },
    { "New Zealand (Narrow)",      LORA_REGION_ANZ, false, 917375000,  62500,  7, 5, 2 },
    { "New Zealand (Gisborne)",    LORA_REGION_ANZ, false, 917375000, 250000, 11, 5, 1 },
    { "Portugal 868",              LORA_REGION_EU,  false, 869618000,  62500,  7, 6, 1 },
    { "Slovakia",                  LORA_REGION_EU,  false, 869618000,  62500,  7, 5, 2 },
    { "Switzerland",               LORA_REGION_EU,  false, 869618000,  62500,  8, 8, 1 },
    { "Thailand",                  LORA_REGION_TH,  true,  921000000,  62500,  7, 5, 1 },
    { "USA",                       LORA_REGION_US,  true,  910525000,  62500,  7, 5, 1 },
    { "USA - Southern California", LORA_REGION_US,  false, 927875000,  62500,  7, 5, 3 },
};
#define MC_PRESET_COUNT ((int)(sizeof(k_presets) / sizeof(k_presets[0])))

// Radio config in effect
typedef struct {
    int8_t   preset;    // k_presets index, -1 = custom
    uint8_t  sf;        // 5..12
    uint8_t  cr;        // 5..8
    uint8_t  path_hash; // 1..3
    uint32_t freq_hz;   // Channel centre
    uint32_t bw_hz;     // Channel bandwidth
    char     scope[MC_SCOPE_MAX + 1]; // "" = unscoped floods
} mc_radio_t;

// Channel slot in effect
typedef struct {
    bool              used;
    char              name[MC_NAME_MAX + 1]; // Portal / log name
    mc_wire_channel_t ch;                    // Key, its length and hash
} mc_chan_t;

// Contact in effect (written by lora_task only, read by the HTTP task under s_cfg_mtx)
typedef struct {
    bool     used;
    uint8_t  pub[MC_WIRE_PUB_KEY_SIZE];
    char     name[MC_NAME_MAX + 1];
    uint8_t  type;         // MC_WIRE_ADV_TYPE_*
    uint32_t last_adv_ts;  // Newest accepted advert timestamp (replay guard)
    uint32_t last_heard;   // Our clock when last heard
    uint8_t  out_path_len; // MC_WIRE_OUT_PATH_UNKNOWN = flood
    uint8_t  out_path[MC_WIRE_MAX_PATH_SIZE];
} mc_contact_t;

// Received frame (event task -> run loop)
typedef struct {
    uint8_t len;  // Frame bytes
    int8_t  rssi; // Packet RSSI, dBm
    int8_t  snr;  // Packet SNR, dB
    uint8_t data[MC_WIRE_MAX_TRANS_UNIT];
} mc_rx_frame_t;

// Framed packet waiting for the radio
typedef struct {
    bool     used;
    bool     user;     // Portal text (channel message or DM attempt)
    uint8_t  prio;     // Dispatcher priority: lower goes first
    uint8_t  type;     // MC_WIRE_PAYLOAD_*
    uint8_t  route;    // MC_WIRE_ROUTE_*
    uint8_t  len;      // Frame bytes
    int8_t   dm;       // s_dms index of a DM attempt, else -1
    uint8_t  dm_path;  // DM attempt: out path_len used (MC_WIRE_OUT_PATH_UNKNOWN = flood)
    uint32_t log_id;   // Outbound log entry (0 none): marked failed if this never goes on air
    int64_t  due_ms;   // Earliest send time (uptime ms)
    uint8_t  frame[MC_WIRE_MAX_TRANS_UNIT]; // Serialized frame
} mc_out_t;

// Our DM awaiting an ACK
typedef struct {
    bool     used;
    bool     waiting; // Attempt on air, deadline running
    bool     direct;  // Last attempt went along the contact's out path
    uint8_t  sent;    // Attempts queued so far
    uint8_t  n_ack;   // Expected ACKs recorded (one per attempt)
    uint8_t  pub[MC_WIRE_PUB_KEY_SIZE]; // Recipient
    uint32_t ts;      // Shared by every attempt
    uint32_t log_id;  // Outbound log entry
    int64_t  deadline_ms; // ACK wait ends here (uptime ms)
    uint8_t  ack[MC_DM_ATTEMPTS][MC_WIRE_ACK_SIZE]; // Expected ACK of each attempt
    uint8_t  text_len;
    char     text[MC_WIRE_MAX_TEXT_LEN + 1]; // Resent by every attempt
} mc_dm_t;

// Given-up DM: an ACK for an attempt that went on air still marks it delivered
typedef struct {
    uint8_t  n_ack;   // 0 = free
    uint8_t  pub[MC_WIRE_PUB_KEY_SIZE]; // Recipient
    uint32_t log_id;  // Marked delivered on a late ACK
    int64_t  until_ms; // Grace window end (uptime ms)
    uint8_t  ack[MC_DM_ATTEMPTS][MC_WIRE_ACK_SIZE]; // Expected ACKs of the aired attempts
} mc_dm_late_t;

// Recently stored inbound DM (retries of it are ACKed but not logged again)
typedef struct {
    uint32_t peer;      // Sender roster key
    uint32_t ts;        // Sender timestamp
    uint32_t text_hash; // FNV-1a of the text
} mc_dm_seen_t;

// Own send remembered for heard-repeat counting
typedef struct {
    uint8_t  hash[MC_WIRE_MAX_HASH_SIZE]; // Packet hash of our frame
    uint32_t log_id;                      // Log entry to credit (0 = none)
} mc_echo_t;

// Channel candidate for one GRP_TXT
typedef struct {
    uint8_t           slot; // s_chans index
    mc_wire_channel_t ch;   // Key copy
    char              name[MC_NAME_MAX + 1];
} mc_rx_chan_t;

// TX outcome of mc_radio_tx
typedef enum {
    MC_TX_OK = 0, // Radio TX started
    MC_TX_FAIL,   // Session closed or radio error; this attempt is final
    MC_TX_DEFER,  // A received packet is still in the radio buffer; retry shortly
} mc_tx_status_t;

// ── State ──────────────────────────────────────────────────────────────────

// Config (s_cfg_mtx). Written by the HTTP task (and contacts by lora_task)
static SemaphoreHandle_t s_cfg_mtx = NULL;
static bool              s_cfg_loaded = false;           // mc_cfg_load_nvs has run
static bool              s_restored = false;             // Contacts pushed into the roster
static lora_region_t     s_region = LORA_REGION_DEFAULT; // Region the config is checked against
static mc_radio_t        s_radio;      // Radio config in effect
static sx126x_mod_params_lora_t s_mod; // Wanted modem params
static uint32_t          s_freq_hz = 0; // Wanted RF frequency
static bool              s_scope_on = false; // Our floods carry a region transport code
static uint8_t           s_scope_key[16];    // Region key of s_radio.scope
static char              s_name[MC_NAME_MAX + 1];  // User-set name, "" = default
static char              s_name_default[9];        // Uppercase hex of pub[0..4), "" until the identity exists
POLYCAST5_USE_PSRAM_BSS static mc_chan_t    s_chans[LORA_MESH_CHANNEL_MAX];
POLYCAST5_USE_PSRAM_BSS static mc_chan_t    s_chans_new[LORA_MESH_CHANNEL_MAX]; // Edit scratch
POLYCAST5_USE_PSRAM_BSS static mc_contact_t s_contacts[LORA_MESH_NODE_MAX];     // Stored contacts (slot = ECDH cache index)
POLYCAST5_USE_PSRAM_BSS static union {
    mc_chans_nvs_t    chans;
    mc_contacts_nvs_t contacts;
} s_blob; // NVS staging (load: lora_task before the HTTP task exists; save: under s_cfg_mtx)

static volatile bool s_retune_pending = false; // Set by config changes, applied by the run loop
static volatile bool s_contacts_dirty = false; // Contacts changed: mc_flush_nvs saves them. Set before giving s_cfg_mtx

// Identity (lora_task; s_node_id is read by every task)
static uint8_t s_pub[MC_WIRE_PUB_KEY_SIZE]; // Our Ed25519 public key
static uint8_t s_prv[MC_WIRE_PRV_KEY_SIZE]; // Our 64-byte expanded private key
static bool    s_id_loaded = false; // Blob read from NVS, not yet checked
static bool    s_id_ok = false;     // Identity usable and published
static bool    s_id_saved = true;   // False: mc_flush_nvs retries the save
static char    s_node_id[LORA_MESH_ID_MAX + 1]; // "" until the identity exists
// Keypair seeds: drawn by listen_start (SoftAP RF on), consumed by the run loop
POLYCAST5_USE_PSRAM_BSS static uint8_t s_id_seeds[MC_ID_TRIES][MC_WIRE_SEED_SIZE];
static volatile bool s_id_seeds_ready = false; // Seeds drawn, not yet consumed

// Serializes multi-command radio state transitions so the higher-priority event task can't reconfigure mid-TX-build
static SemaphoreHandle_t s_radio_mtx = NULL;

// Set while a TX is on air so we don't start a second one (half-duplex radio)
static volatile bool s_tx_busy = false;

// True only while the mesh portal page is open
// Continuous RX (the radio's main current draw) and all TX are gated on this
static volatile bool s_listening = false;
static volatile uint32_t s_session_gen = 0; // Bumped by listen_start / listen_stop

// Modem params / frequency / preamble actually on the radio (lora_task; read by the event task under s_radio_mtx)
static sx126x_mod_params_lora_t s_mod_active;
static uint32_t                 s_freq_active = 0; // Unset until bring-up or a retune
static uint16_t                 s_preamble_active = 16;
static uint32_t                 s_tx_watchdog_ms = MC_TX_WATCHDOG_MS; // Watchdog limit for the frame on air

// Advert requests (portal / session start -> run loop)
static volatile bool s_announce_pending = false; // Zero-hop at session start
static volatile bool s_advert_zero_req = false;  // Portal asked for a zero-hop advert
static volatile bool s_advert_flood_req = false; // Portal asked for a flood advert
static bool    s_advert_have = false;           // An advert went on air this boot
static int64_t s_advert_ms = 0;                 // When the last one went on air
static bool    s_zero_req_have = false;         // Portal rate limits
static int64_t s_zero_req_ms = 0;               // Last accepted zero-hop request
static bool    s_flood_req_have = false;
static int64_t s_flood_req_ms = 0; // Last accepted flood request

// RX queue (static storage in PSRAM)
static QueueHandle_t s_rx_q = NULL; // Frames from the event task
POLYCAST5_USE_PSRAM_BSS static StaticQueue_t s_rx_q_struct;
POLYCAST5_USE_PSRAM_BSS static uint8_t s_rx_q_storage[MC_RX_QUEUE_LEN * sizeof(mc_rx_frame_t)];

// Event task only (SPI read target, internal RAM)
static mc_rx_frame_t s_irq_frame;

// Run loop only
POLYCAST5_USE_PSRAM_BSS static mc_rx_frame_t s_rx_item; // Frame being processed
POLYCAST5_USE_PSRAM_BSS static uint8_t s_seen[MC_SEEN_MAX][MC_WIRE_MAX_HASH_SIZE]; // Packet hashes already seen, ours included (ring)
static uint8_t s_seen_next = 0; // Next slot to overwrite
static uint8_t s_seen_count = 0;
POLYCAST5_USE_PSRAM_BSS static mc_echo_t s_echo[MC_ECHO_MAX]; // Our recent sends (ring)
static uint8_t s_echo_next = 0;
static uint8_t s_echo_count = 0;
POLYCAST5_USE_PSRAM_BSS static mc_out_t s_out[MC_OUTBOX_MAX];          // Outbox
POLYCAST5_USE_PSRAM_BSS static mc_dm_t s_dms[MC_DM_MAX];               // DMs awaiting an ACK
POLYCAST5_USE_PSRAM_BSS static mc_dm_late_t s_dm_late[MC_DM_LATE_MAX]; // Given-up DMs (ring)
static uint8_t s_dm_late_next = 0;
POLYCAST5_USE_PSRAM_BSS static mc_dm_seen_t s_dm_seen[MC_DM_DEDUP_MAX]; // Inbound DM dedup (ring)
static uint8_t s_dm_seen_next = 0;
static uint8_t s_dm_seen_count = 0;
POLYCAST5_USE_PSRAM_BSS static uint8_t s_secret[LORA_MESH_NODE_MAX][32]; // ECDH cache per contact slot
static uint32_t s_secret_ok = 0;                                         // Bit per contact slot
POLYCAST5_USE_PSRAM_BSS static uint8_t s_scratch[MC_WIRE_SCRATCH_SIZE];  // Decrypted plaintext
POLYCAST5_USE_PSRAM_BSS static uint8_t s_payload[MC_WIRE_MAX_PACKET_PAYLOAD]; // Payload being built
POLYCAST5_USE_PSRAM_BSS static uint8_t s_text[MC_WIRE_MAX_TEXT_LEN];     // "name: text"
POLYCAST5_USE_PSRAM_BSS static mc_rx_chan_t s_rx_chans[MC_GRP_SEARCH];   // Channel candidates of one GRP_TXT
POLYCAST5_USE_PSRAM_BSS static lora_mesh_tx_item_t s_tx_item;            // Portal text being sent
static uint8_t s_tx_frame[MC_WIRE_MAX_TRANS_UNIT]; // TX frame (internal RAM, SPI source)

// Clock (lora_task)
static uint32_t s_clk_last = 0;  // Highest timestamp emitted
static uint32_t s_clk_saved = 0; // Value persisted as "clk"
static uint32_t s_clk_base = MC_WIRE_RTC_TIME_MIN; // Fallback clock at s_clk_base_ms
static int64_t  s_clk_base_ms = 0;                 // Uptime when s_clk_base applies
static bool     s_clk_rebase = false; // Roster restored on the fallback clock: redo once the wall clock is set

// Listen-before-talk (lora_task)
static uint32_t s_lbt_preamble_ms = 0; // CustomSX1262 _preambleMillis
static uint32_t s_lbt_payload_ms = 0;  // CustomSX1262 _maxPayloadMillis
static bool     s_lbt_active = false;  // A latched preamble / header is being timed
static bool     s_lbt_header = false;  // HEADER_VALID latched for this reception
static int64_t  s_lbt_at_ms = 0;       // When it was first seen
static bool     s_lbt_busy = false;    // Channel was busy at the last check
static int64_t  s_lbt_busy_ms = 0;     // Start of the busy streak
static int64_t  s_lbt_next_ms = 0;     // No TX attempt before this (busy backoff)

// ── Small helpers ──────────────────────────────────────────────────────────

// Uptime in ms
static int64_t mc_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

// Copy a string into dst[cap] (truncating; callers pass strings that fit)
static void mc_copy_str(char *dst, size_t cap, const char *src)
{
    size_t n = (src != NULL) ? strnlen(src, cap - 1) : 0;
    if (n > 0) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

// Big-endian u32
static uint32_t mc_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// Roster key of a contact: first 4 pub bytes, big-endian
static uint32_t mc_key_of(const uint8_t *pub)
{
    return mc_be32(pub);
}

// Roster id: 8 lowercase hex chars
static void mc_id_of(const uint8_t *pub, char out[LORA_MESH_ID_MAX + 1])
{
    mc_wire_hex(out, LORA_MESH_ID_MAX + 1, pub, 4);
}

// Log id of a received packet: its hash prefix (never 0)
static uint32_t mc_hash_id(const uint8_t hash[MC_WIRE_MAX_HASH_SIZE])
{
    uint32_t id = mc_be32(hash);
    return (id != 0) ? id : 1;
}

// Log id for an outbound message: hash prefix, bumped past ids already in the log
static uint32_t mc_log_id_new(const uint8_t hash[MC_WIRE_MAX_HASH_SIZE])
{
    uint32_t id = mc_be32(hash);
    for (int i = 0; i < 8 && (id == 0 || lora_mesh_log_has_outbound(id)); i++) {
        id++;
    }
    return (id != 0) ? id : 1;
}

// 32-bit FNV-1a (DM dedup key)
static uint32_t mc_fnv1a(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u; // Offset basis
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u; // FNV prime
    }
    return h;
}

// Role label shown as the roster short name
static const char *mc_role_label(uint8_t type)
{
    switch (type) {
    case MC_WIRE_ADV_TYPE_CHAT:
        return "Chat";
    case MC_WIRE_ADV_TYPE_REPEATER:
        return "Rptr";
    case MC_WIRE_ADV_TYPE_ROOM:
        return "Room";
    case MC_WIRE_ADV_TYPE_SENSOR:
        return "Sens";
    default:
        return "";
    }
}

// 1..MC_NAME_MAX bytes of valid UTF-8 without control chars; node names also
// refuse the companion CLI's [ ] \ : , ? *
static bool mc_name_ok(const char *s, bool node)
{
    size_t n = strnlen(s, MC_NAME_MAX + 1);
    if (n == 0 || n > MC_NAME_MAX || mc_wire_utf8_prefix_len((const uint8_t *)s, n, n) != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x20 || c == 0x7F || (node && strchr("[]\\:,?*", (int)c) != NULL)) {
            return false;
        }
    }
    return true;
}

// "" or a region name MeshCore derives a key for (<= MC_SCOPE_MAX bytes, no '$')
// Characters as repeaters accept them (RegionMap::is_name_char); any other name tags
// floods with a code no repeater holds, so nothing forwards them
static bool mc_scope_ok(const char *s)
{
    size_t n = strnlen(s, MC_SCOPE_MAX + 1);
    if (n == 0) {
        return true; // Empty: unscoped
    }
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        if (!(c == '-' || c == '#' || (c >= '0' && c <= '9') || c >= 'A')) {
            return false;
        }
    }
    // Length, no private '$' region, whole UTF-8, derivable key
    uint8_t key[16];
    bool ok = n <= MC_SCOPE_MAX && s[0] != '$' &&
              mc_wire_utf8_prefix_len((const uint8_t *)s, n, n) == n && mc_wire_region_key(s, key);
    memset(key, 0, sizeof(key)); // Key was only probed
    return ok;
}

// Channel centre +- bw/2 inside the region's mesh band
static bool mc_band_ok(uint32_t freq_hz, uint32_t bw_hz, lora_region_t region)
{
    const lora_region_params_t *rp = lora_region_get_params(region);
    uint64_t half = bw_hz / 2u;
    return (uint64_t)freq_hz >= (uint64_t)rp->band_lo_hz + half &&
           (uint64_t)freq_hz + half <= (uint64_t)rp->band_hi_hz;
}

// LoRa bandwidths a custom channel may use
static bool mc_bw_ok(uint32_t bw_hz)
{
    return bw_hz == 62500 || bw_hz == 125000 || bw_hz == 250000 || bw_hz == 500000;
}

// Preset id exists, belongs to region and fits its band
static bool mc_preset_legal(int id, lora_region_t region)
{
    return id >= 0 && id < MC_PRESET_COUNT && k_presets[id].region == region &&
           mc_band_ok(k_presets[id].freq_hz, k_presets[id].bw_hz, region);
}

// Same SF, BW, CR and LDRO
static bool mc_mod_equal(const sx126x_mod_params_lora_t *a, const sx126x_mod_params_lora_t *b)
{
    return a->sf == b->sf && a->bw == b->bw && a->cr == b->cr && a->ldro == b->ldro;
}

// Packet params for a frame of len bytes (RX uses the 255-byte maximum)
static sx126x_pkt_params_lora_t mc_pkt_params(uint8_t len, uint16_t preamble)
{
    sx126x_pkt_params_lora_t pkt = {
        .preamble_len_in_symb = preamble,                 // MC_WIRE_PREAMBLE symbols
        .header_type          = SX126X_LORA_PKT_EXPLICIT, // Explicit header
        .pld_len_in_bytes     = len,                      // Frame length (RX: the maximum)
        .crc_is_on            = true,                     // Payload CRC on
        .invert_iq_is_on      = false,                    // Standard IQ
    };
    return pkt;
}

// ── Clock ──────────────────────────────────────────────────────────────────

// Fallback clock: s_clk_base advanced by uptime
static uint32_t mc_clock_fallback(void)
{
    int64_t up = (mc_now_ms() - s_clk_base_ms) / 1000; // Seconds since the base
    uint64_t v = (uint64_t)s_clk_base + (uint64_t)((up > 0) ? up : 0);
    return (v >= UINT32_MAX) ? UINT32_MAX : (uint32_t)v; // Saturate
}

// Wall clock when set, else the fallback clock
static uint32_t mc_clock_now(void)
{
    if (lora_mesh_time_valid()) {
        time_t t = time(NULL);
        return (t <= 0) ? 0 : (t >= (time_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)t; // Clamp to u32
    }
    return mc_clock_fallback();
}

// ── NVS ────────────────────────────────────────────────────────────────────

// Operation for mc_nvs_put
typedef enum {
    MC_NVS_OP_BLOB,  // nvs_set_blob
    MC_NVS_OP_STR,   // nvs_set_str (len unused)
    MC_NVS_OP_U32,   // nvs_set_u32 of *data
    MC_NVS_OP_ERASE, // Erase the key
} mc_nvs_op_t;

// One write or erase in ns mc_cfg, then commit; a failure is logged
static esp_err_t mc_nvs_put(const char *key, mc_nvs_op_t op, const void *data, size_t len)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(MC_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        switch (op) {
        case MC_NVS_OP_BLOB:
            err = nvs_set_blob(h, key, data, len);
            break;
        case MC_NVS_OP_STR:
            err = nvs_set_str(h, key, (const char *)data);
            break;
        case MC_NVS_OP_U32:
            err = nvs_set_u32(h, key, *(const uint32_t *)data);
            break;
        default:
            err = nvs_erase_key(h, key);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK; // Already absent counts as erased
            }
            break;
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mc_cfg/%s save failed: %s", key, esp_err_to_name(err));
    }
    return err;
}

// Strictly increasing across calls and reboots (getCurrentTimeUnique + persisted high water).
// lora_task only
static uint32_t mc_clock_unique(void)
{
    uint32_t t = mc_clock_now();
    // Never repeat or go back: at least one past the last emitted
    if (t <= s_clk_last) {
        t = (s_clk_last < UINT32_MAX) ? s_clk_last + 1 : UINT32_MAX;
    }
    s_clk_last = t;
    // Persist the high water: after a reboot the clock resumes past it
    if (t > s_clk_saved && mc_nvs_put(MC_NVS_CLK, MC_NVS_OP_U32, &t, sizeof(t)) == ESP_OK) {
        s_clk_saved = t;
    }
    return t;
}

// Persist the identity blob
static esp_err_t mc_identity_save(void)
{
    uint8_t blob[MC_WIRE_PRV_KEY_SIZE + MC_WIRE_PUB_KEY_SIZE]; // prv64 || pub32
    memcpy(blob, s_prv, MC_WIRE_PRV_KEY_SIZE);
    memcpy(blob + MC_WIRE_PRV_KEY_SIZE, s_pub, MC_WIRE_PUB_KEY_SIZE);
    esp_err_t err = mc_nvs_put(MC_NVS_ID, MC_NVS_OP_BLOB, blob, sizeof(blob));
    memset(blob, 0, sizeof(blob)); // Wipe the private key copy
    return err;
}

// Write the contacts blob if they changed. Gives up if s_cfg_mtx is not free within wait
static void mc_contacts_save(TickType_t wait)
{
    if (xSemaphoreTake(s_cfg_mtx, wait) != pdTRUE) {
        return;
    }
    if (s_contacts_dirty) {
        s_contacts_dirty = false;
        memset(&s_blob.contacts, 0, sizeof(s_blob.contacts));
        s_blob.contacts.ver = MC_NVS_VER;
        // Pack used contacts from slot 0
        int n = 0;
        for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
            const mc_contact_t *c = &s_contacts[i];
            if (!c->used) {
                continue;
            }
            mc_contact_nvs_t *e = &s_blob.contacts.c[n++];
            memcpy(e->pub, c->pub, sizeof(e->pub));
            memcpy(e->name, c->name, sizeof(e->name));
            e->type         = c->type;
            e->last_adv_ts  = c->last_adv_ts;
            e->last_heard   = c->last_heard;
            e->out_path_len = c->out_path_len;
            memcpy(e->out_path, c->out_path, sizeof(e->out_path));
        }
        s_blob.contacts.count = (uint8_t)n;
        if (mc_nvs_put(MC_NVS_CONTACTS, MC_NVS_OP_BLOB, &s_blob.contacts, sizeof(s_blob.contacts)) != ESP_OK) {
            s_contacts_dirty = true; // Retried after MC_SAVE_MS
        }
    }
    xSemaphoreGive(s_cfg_mtx);
}

// esp_restart shutdown handler (restarting task, scheduler running): writes what the
// MC_SAVE_MS debounce still holds. Bounded wait: a restart never hangs on s_cfg_mtx
static void mc_shutdown_flush(void)
{
    if (s_cfg_mtx == NULL || !s_cfg_loaded) {
        return; // Never initialised
    }
    // Even if clean: waiting on s_cfg_mtx lets a save or contact change in flight finish first
    mc_contacts_save(pdMS_TO_TICKS(MC_SHUTDOWN_WAIT_MS));
    if (s_id_ok && !s_id_saved) {
        s_id_saved = mc_identity_save() == ESP_OK;
    }
}

// ── Config (s_cfg_mtx) ─────────────────────────────────────────────────────

// Preset values into r (scope untouched)
static void mc_radio_from_preset(int id, mc_radio_t *r)
{
    const mc_preset_t *p = &k_presets[id];
    r->preset    = (int8_t)id;
    r->freq_hz   = p->freq_hz;
    r->bw_hz     = p->bw_hz;
    r->sf        = p->sf;
    r->cr        = p->cr;
    r->path_hash = p->path_hash;
}

// Region default: its default preset, or a custom channel on the PCP carrier where MeshCore has none
static void mc_radio_default(lora_region_t region, mc_radio_t *r)
{
    memset(r, 0, sizeof(*r));
    for (int i = 0; i < MC_PRESET_COUNT; i++) {
        if (k_presets[i].region == region && k_presets[i].dflt && mc_preset_legal(i, region)) {
            mc_radio_from_preset(i, r);
            return;
        }
    }
    // No MeshCore preset here: SF7 / BW62.5 / CR4/5 on the PCP frequency
    r->preset    = -1;
    r->freq_hz   = lora_region_get_params(region)->pcp_freq_hz;
    r->bw_hz     = 62500;
    r->sf        = 7;
    r->cr        = 5;
    r->path_hash = 1;
}

// True if r is usable in region: path hash 1..3, scope, then preset or custom channel
static bool mc_radio_valid(const mc_radio_t *r, lora_region_t region)
{
    if (r->path_hash < 1 || r->path_hash > 3 || memchr(r->scope, '\0', sizeof(r->scope)) == NULL ||
            !mc_scope_ok(r->scope)) {
        return false;
    }
    // Preset: legal in this region
    if (r->preset >= 0) {
        return mc_preset_legal(r->preset, region);
    }
    // Custom (-1): allowed BW, SF 5..12, CR 5..8, inside the band
    return r->preset == -1 && mc_bw_ok(r->bw_hz) && r->sf >= 5 && r->sf <= 12 && r->cr >= 5 && r->cr <= 8 &&
           mc_band_ok(r->freq_hz, r->bw_hz, region);
}

// Make r live: modem params, frequency, scope key. Caller holds s_cfg_mtx
static void mc_radio_set_locked(const mc_radio_t *r)
{
    s_radio = *r;
    s_mod.sf = (sx126x_lora_sf_t)r->sf;
    if (!lora_mesh_bw_to_sx126x(r->bw_hz, &s_mod.bw)) {
        s_mod.bw = SX126X_LORA_BW_062; // Unreachable: bandwidths are validated
    }
    s_mod.cr   = (sx126x_lora_cr_t)(r->cr - 4); // Denominator 5..8 -> SX126X_LORA_CR_4_5..4_8
    s_mod.ldro = lora_mesh_ldro(r->sf, r->bw_hz); // RadioLib auto LDRO rule
    s_freq_hz  = r->freq_hz;
    s_scope_on = r->scope[0] != '\0' && mc_wire_region_key(r->scope, s_scope_key); // Scoped only if the region key derives
    if (!s_scope_on) {
        memset(s_scope_key, 0, sizeof(s_scope_key));
    }
}

// Radio config into its NVS blob
static void mc_radio_to_nvs(const mc_radio_t *r, mc_radio_nvs_t *b)
{
    memset(b, 0, sizeof(*b));
    b->ver       = MC_NVS_VER;
    b->preset    = r->preset;
    b->sf        = r->sf;
    b->cr        = r->cr;
    b->path_hash = r->path_hash;
    b->freq_hz   = r->freq_hz;
    b->bw_hz     = r->bw_hz;
    memcpy(b->scope, r->scope, sizeof(b->scope));
}

// Slot 0 is always Public
static void mc_chan_public(mc_chan_t *c)
{
    memset(c, 0, sizeof(*c));
    c->used = mc_wire_channel_public(&c->ch);
    mc_copy_str(c->name, sizeof(c->name), "Public");
}

// Channel table into its NVS blob (unused slots stay zero)
static void mc_chans_to_nvs(const mc_chan_t *chans, mc_chans_nvs_t *b)
{
    memset(b, 0, sizeof(*b));
    b->ver = MC_NVS_VER;
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        if (!chans[i].used) {
            continue;
        }
        b->ch[i].used    = 1;
        b->ch[i].key_len = chans[i].ch.key_len;
        memcpy(b->ch[i].name, chans[i].name, sizeof(b->ch[i].name));
        memcpy(b->ch[i].secret, chans[i].ch.secret, sizeof(b->ch[i].secret));
    }
}

// Effective node name into out[MC_NAME_MAX + 1]. Caller holds s_cfg_mtx
static void mc_name_get_locked(char *out)
{
    mc_copy_str(out, MC_NAME_MAX + 1, (s_name[0] != '\0') ? s_name : s_name_default);
}

// Effective node name (takes s_cfg_mtx)
static void mc_name_get(char *out)
{
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    mc_name_get_locked(out);
    xSemaphoreGive(s_cfg_mtx);
}

// Group text budget after "name: " (the default name is 8 chars once the identity exists)
static size_t mc_text_max_locked(void)
{
    char name[MC_NAME_MAX + 1];
    mc_name_get_locked(name);
    return (name[0] != '\0') ? mc_wire_grp_text_max(name) : mc_wire_grp_text_max("00000000");
}

// Load everything from NVS; anything unreadable becomes the default. Caller holds s_cfg_mtx (lora_task, at init)
static void mc_cfg_load_nvs(void)
{
    mc_radio_nvs_t radio;
    memset(&radio, 0, sizeof(radio));
    uint8_t idblob[MC_WIRE_PRV_KEY_SIZE + MC_WIRE_PUB_KEY_SIZE];
    bool radio_ok = false;
    bool chans_ok = false;
    bool id_ok = false;
    uint32_t clk = 0;

    // Read-only: a missing namespace leaves everything at its default
    nvs_handle_t h;
    bool open = nvs_open(MC_NVS_NS, NVS_READONLY, &h) == ESP_OK;
    if (open) {
        size_t sz = sizeof(radio);
        radio_ok = nvs_get_blob(h, MC_NVS_RADIO, &radio, &sz) == ESP_OK && sz == sizeof(radio) &&
                   radio.ver == MC_NVS_VER;
        // Name: an invalid one means the default
        sz = sizeof(s_name);
        if (nvs_get_str(h, MC_NVS_NAME, s_name, &sz) != ESP_OK || !mc_name_ok(s_name, true)) {
            s_name[0] = '\0';
        }
        // Identity: prv64 || pub32 (verified later)
        sz = sizeof(idblob);
        id_ok = nvs_get_blob(h, MC_NVS_ID, idblob, &sz) == ESP_OK && sz == sizeof(idblob);
        // Emitted-timestamp high water
        if (nvs_get_u32(h, MC_NVS_CLK, &clk) != ESP_OK) {
            clk = 0;
        }
        // Channels, into the shared staging buffer
        sz = sizeof(s_blob.chans);
        chans_ok = nvs_get_blob(h, MC_NVS_CHANS, &s_blob.chans, &sz) == ESP_OK && sz == sizeof(s_blob.chans) &&
                   s_blob.chans.ver == MC_NVS_VER;
    } else {
        s_name[0] = '\0'; // No namespace yet: default name
    }

    // Radio: stored config if legal in this region, else the region default
    mc_radio_t r;
    memset(&r, 0, sizeof(r));
    if (radio_ok) {
        r.preset    = radio.preset;
        r.sf        = radio.sf;
        r.cr        = radio.cr;
        r.path_hash = radio.path_hash;
        r.freq_hz   = radio.freq_hz;
        r.bw_hz     = radio.bw_hz;
        memcpy(r.scope, radio.scope, sizeof(r.scope));
        if (memchr(r.scope, '\0', sizeof(r.scope)) == NULL || !mc_scope_ok(r.scope)) {
            r.scope[0] = '\0'; // Scope no repeater accepts: send unscoped, keep the rest
        }
        // Stored preset: values come from k_presets
        if (r.preset >= 0 && r.preset < MC_PRESET_COUNT) {
            uint8_t ph = r.path_hash;
            mc_radio_from_preset(r.preset, &r);
            r.path_hash = ph; // The user's override
        }
    }
    if (!radio_ok || !mc_radio_valid(&r, s_region)) {
        mc_radio_default(s_region, &r);
    }
    mc_radio_set_locked(&r);

    // Channels: a bad entry is dropped; slot 0 is Public whatever is stored
    memset(s_chans, 0, sizeof(s_chans));
    mc_chan_public(&s_chans[0]);
    for (int i = 1; chans_ok && i < LORA_MESH_CHANNEL_MAX; i++) {
        const mc_chan_nvs_t *e = &s_blob.chans.ch[i];
        mc_chan_t *c = &s_chans[i];
        if (e->used != 1 || (e->key_len != 16 && e->key_len != 32) ||
                memchr(e->name, '\0', sizeof(e->name)) == NULL || !mc_name_ok(e->name, false) ||
                !mc_wire_channel_set(&c->ch, e->secret, e->key_len)) {
            memset(c, 0, sizeof(*c));
            continue;
        }
        c->used = true;
        mc_copy_str(c->name, sizeof(c->name), e->name);
    }
    memset(&s_blob, 0, sizeof(s_blob)); // Wipe keys from the staging buffer

    // Contacts
    memset(s_contacts, 0, sizeof(s_contacts));
    uint32_t newest = 0;
    if (open) {
        size_t sz = sizeof(s_blob.contacts);
        // Size and version must match, count in range; kept entries pack from slot 0
        if (nvs_get_blob(h, MC_NVS_CONTACTS, &s_blob.contacts, &sz) == ESP_OK && sz == sizeof(s_blob.contacts) &&
                s_blob.contacts.ver == MC_NVS_VER && s_blob.contacts.count <= LORA_MESH_NODE_MAX) {
            int n = 0;
            for (int i = 0; i < s_blob.contacts.count; i++) {
                const mc_contact_nvs_t *e = &s_blob.contacts.c[i];
                // A reserved pub[0] only bars our own identity: peers keep it (upstream addContact)
                if (memchr(e->name, '\0', sizeof(e->name)) == NULL || e->name[0] == '\0') {
                    continue;
                }
                mc_contact_t *c = &s_contacts[n++];
                c->used        = true;
                memcpy(c->pub, e->pub, sizeof(c->pub));
                memcpy(c->name, e->name, sizeof(c->name));
                c->type        = e->type;
                c->last_adv_ts = e->last_adv_ts;
                c->last_heard  = e->last_heard;
                // A corrupt stored path means flood
                c->out_path_len = mc_wire_path_len_valid(e->out_path_len) ? e->out_path_len : MC_WIRE_OUT_PATH_UNKNOWN;
                if (c->out_path_len != MC_WIRE_OUT_PATH_UNKNOWN) {
                    memcpy(c->out_path, e->out_path, mc_wire_path_byte_len(c->out_path_len));
                }
                // Newest last_heard seeds the fallback clock
                if (c->last_heard > newest) {
                    newest = c->last_heard;
                }
            }
        }
        memset(&s_blob, 0, sizeof(s_blob)); // Clear the staging buffer
        nvs_close(h);
    }

    // Identity: checked by the run loop (verify needs lora_task's stack)
    if (id_ok) {
        memcpy(s_prv, idblob, MC_WIRE_PRV_KEY_SIZE);
        memcpy(s_pub, idblob + MC_WIRE_PRV_KEY_SIZE, MC_WIRE_PUB_KEY_SIZE);
        s_id_loaded = true;
    }
    memset(idblob, 0, sizeof(idblob)); // Wipe the key copy

    // Fallback clock starts past every timestamp we emitted or heard (bootstrapRTCfromContacts)
    uint64_t base = MC_WIRE_RTC_TIME_MIN;
    if ((uint64_t)clk + 1u > base) {
        base = (uint64_t)clk + 1u;
    }
    if ((uint64_t)newest + 1u > base) {
        base = (uint64_t)newest + 1u;
    }
    s_clk_base    = (base > UINT32_MAX) ? UINT32_MAX : (uint32_t)base;
    s_clk_base_ms = mc_now_ms();
    s_clk_last    = clk; // Uniqueness resumes past the persisted high water
    s_clk_saved   = clk;
}

// Contacts into the portal roster, aged on the clock now. all = false: only those not heard
// since boot (stamps below s_clk_base). lora_task only
static void mc_roster_restore(bool all)
{
    uint32_t now = mc_clock_now();
    for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
        const mc_contact_t *c = &s_contacts[i];
        uint32_t key = c->used ? mc_key_of(c->pub) : 0;
        if (key == 0 || (!all && c->last_heard >= s_clk_base)) {
            continue;
        }
        char id[LORA_MESH_ID_MAX + 1];
        mc_id_of(c->pub, id);
        // Role label as short name, DM only to chat nodes, age from last_heard
        lora_mesh_node_restore(key, id, c->name, mc_role_label(c->type), c->type == MC_WIRE_ADV_TYPE_CHAT,
                               (now > c->last_heard) ? now - c->last_heard : 0);
    }
}

// Create the config mutex, load the config once and restore the roster. Idempotent; lora_task only
static void mc_cfg_init(lora_region_t region)
{
    lora_mesh_store_init(); // The roster restore below needs the store

    if (s_cfg_mtx == NULL) {
        s_cfg_mtx = xSemaphoreCreateMutex();
    }
    configASSERT(s_cfg_mtx);

    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    if (!s_cfg_loaded) {
        s_region = ((unsigned)region < LORA_REGION_COUNT) ? region : LORA_REGION_DEFAULT; // Unknown region: the default
        mc_cfg_load_nvs();
        s_cfg_loaded = true;
    }
    xSemaphoreGive(s_cfg_mtx);

    // Contacts back into the portal roster (lora_task is their only writer). Fallback-clock ages
    // leave out the power-off time: redone by mc_clock_rebase once the wall clock is set
    if (!s_restored) {
        s_restored = true;
        s_clk_rebase = !lora_mesh_time_valid(); // Rebase once the wall clock is set
        mc_roster_restore(true);
    }
}

// Wall clock just set: this boot's fallback stamps move onto it, older contacts are re-aged
// (restore only ever ages an entry). lora_task only
static void mc_clock_rebase(void)
{
    s_clk_rebase = false;
    uint32_t now = mc_clock_now();
    uint32_t fb  = mc_clock_fallback();
    if (now > fb) {
        uint32_t shift = now - fb; // Wall clock minus fallback clock
        bool moved = false;
        xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
        for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
            mc_contact_t *c = &s_contacts[i];
            // Heard this boot before the wall clock (a wall stamp is past fb)
            if (c->used && c->last_heard >= s_clk_base && c->last_heard <= fb) {
                c->last_heard = (c->last_heard > UINT32_MAX - shift) ? UINT32_MAX : c->last_heard + shift;
                moved = true;
            }
        }
        if (moved) {
            s_contacts_dirty = true; // Persist the shifted stamps
        }
        xSemaphoreGive(s_cfg_mtx);
    }
    mc_roster_restore(false); // Re-age contacts not heard this boot
}

// Copy channel slot's key and name. False if the slot is not configured
static bool mc_chan_get(uint8_t slot, mc_wire_channel_t *ch, char *name)
{
    if (slot >= LORA_MESH_CHANNEL_MAX) {
        return false;
    }
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    const mc_chan_t *c = &s_chans[slot];
    bool used = c->used;
    if (used) {
        *ch = c->ch;
        mc_copy_str(name, MC_NAME_MAX + 1, c->name);
    }
    xSemaphoreGive(s_cfg_mtx);
    return used;
}

// ── Contacts (lora_task writes under s_cfg_mtx, reads without it) ──────────

// Contact slot holding pub, -1 if none
static int mc_contact_find(const uint8_t *pub)
{
    for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
        if (s_contacts[i].used && memcmp(s_contacts[i].pub, pub, MC_WIRE_PUB_KEY_SIZE) == 0) {
            return i;
        }
    }
    return -1;
}

// Contact slot whose roster key is key, -1 if none
static int mc_contact_by_key(uint32_t key)
{
    for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
        if (s_contacts[i].used && mc_key_of(s_contacts[i].pub) == key) {
            return i;
        }
    }
    return -1;
}

// Free slot, else the least recently heard contact, non-chat ones first (DM peers stay).
// Its key goes to *evicted. Caller holds s_cfg_mtx
static int mc_contact_alloc_locked(uint32_t *evicted)
{
    *evicted = 0;
    int oldest = -1;
    int oldest_other = -1;
    for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
        const mc_contact_t *c = &s_contacts[i];
        if (!c->used) {
            return i;
        }
        if (oldest < 0 || c->last_heard < s_contacts[oldest].last_heard) {
            oldest = i;
        }
        if (c->type != MC_WIRE_ADV_TYPE_CHAT &&
                (oldest_other < 0 || c->last_heard < s_contacts[oldest_other].last_heard)) {
            oldest_other = i;
        }
    }
    // Full: the oldest non-chat node, else the oldest contact
    int victim = (oldest_other >= 0) ? oldest_other : oldest;
    *evicted = mc_key_of(s_contacts[victim].pub);
    return victim;
}

// Shared secret with contact slot ci (ECDH once, then cached). NULL if unusable
static const uint8_t *mc_contact_secret(int ci)
{
    uint32_t bit = 1u << ci; // Slot's bit in s_secret_ok
    if (!(s_secret_ok & bit)) {
        if (!s_id_ok || !mc_wire_dm_secret(s_secret[ci], s_contacts[ci].pub, s_prv)) {
            return NULL;
        }
        s_secret_ok |= bit; // Cached until the slot is reused
    }
    return s_secret[ci];
}

// Stamp contact ci as heard now
static void mc_contact_heard(int ci)
{
    uint32_t now = mc_clock_now();
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    s_contacts[ci].last_heard = now;
    xSemaphoreGive(s_cfg_mtx);
}

// Set contact ci's out path (MC_WIRE_OUT_PATH_UNKNOWN = flood); saved later
static void mc_contact_set_path(int ci, uint8_t path_len, const uint8_t *path)
{
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    mc_contact_t *c = &s_contacts[ci];
    c->out_path_len = path_len;
    memset(c->out_path, 0, sizeof(c->out_path));
    if (path_len != MC_WIRE_OUT_PATH_UNKNOWN && path != NULL) {
        memcpy(c->out_path, path, mc_wire_path_byte_len(path_len));
    }
    s_contacts_dirty = true;
    xSemaphoreGive(s_cfg_mtx);
}

// Roster entry for a contact we just heard from (names + DM flag too: the entry may be new)
static void mc_roster_seen(int ci, int8_t rssi, int8_t snr, uint8_t hops)
{
    const mc_contact_t *c = &s_contacts[ci];
    uint32_t key = mc_key_of(c->pub);
    char id[LORA_MESH_ID_MAX + 1];
    mc_id_of(c->pub, id);
    lora_mesh_node_seen(key, id, rssi, snr, hops);
    lora_mesh_node_set_names(key, c->name, mc_role_label(c->type));
    lora_mesh_node_set_dm(key, c->type == MC_WIRE_ADV_TYPE_CHAT);
}

// Contact key was evicted: its roster entry becomes the oldest (no DM), so the roster's own
// LRU drops it next instead of a contact still stored. No-op if the entry is gone
static void mc_roster_evicted(uint32_t key)
{
    char name[LORA_MESH_NAME_MAX + 1];
    if (lora_mesh_node_get_name(key, name, sizeof(name))) {
        lora_mesh_node_restore(key, NULL, NULL, NULL, false, UINT32_MAX);
    }
}

// ── Seen / echo tables (lora_task) ─────────────────────────────────────────

// True the first time hash is seen (then remembered)
static bool mc_seen_first(const uint8_t hash[MC_WIRE_MAX_HASH_SIZE])
{
    for (int i = 0; i < s_seen_count; i++) {
        if (memcmp(s_seen[i], hash, MC_WIRE_MAX_HASH_SIZE) == 0) {
            return false;
        }
    }
    // New: remember it (oldest overwritten)
    memcpy(s_seen[s_seen_next], hash, MC_WIRE_MAX_HASH_SIZE);
    s_seen_next = (uint8_t)((s_seen_next + 1) % MC_SEEN_MAX);
    if (s_seen_count < MC_SEEN_MAX) {
        s_seen_count++;
    }
    return true;
}

// Remember one of our sends and its log entry (oldest overwritten)
static void mc_echo_add(const uint8_t hash[MC_WIRE_MAX_HASH_SIZE], uint32_t log_id)
{
    memcpy(s_echo[s_echo_next].hash, hash, MC_WIRE_MAX_HASH_SIZE);
    s_echo[s_echo_next].log_id = log_id;
    s_echo_next = (uint8_t)((s_echo_next + 1) % MC_ECHO_MAX);
    if (s_echo_count < MC_ECHO_MAX) {
        s_echo_count++;
    }
}

// True if hash is one of our recent sends; *log_id = its log entry
static bool mc_echo_find(const uint8_t hash[MC_WIRE_MAX_HASH_SIZE], uint32_t *log_id)
{
    for (int i = 0; i < s_echo_count; i++) {
        if (memcmp(s_echo[i].hash, hash, MC_WIRE_MAX_HASH_SIZE) == 0) {
            *log_id = s_echo[i].log_id;
            return true;
        }
    }
    return false;
}

// True if (peer, ts, text) was already stored; remembers it otherwise
static bool mc_dm_dup(uint32_t peer, uint32_t ts, const char *text, size_t len)
{
    uint32_t th = mc_fnv1a((const uint8_t *)text, len);
    for (int i = 0; i < s_dm_seen_count; i++) {
        if (s_dm_seen[i].peer == peer && s_dm_seen[i].ts == ts && s_dm_seen[i].text_hash == th) {
            return true;
        }
    }
    // New: remember it (oldest overwritten)
    s_dm_seen[s_dm_seen_next].peer      = peer;
    s_dm_seen[s_dm_seen_next].ts        = ts;
    s_dm_seen[s_dm_seen_next].text_hash = th;
    s_dm_seen_next = (uint8_t)((s_dm_seen_next + 1) % MC_DM_DEDUP_MAX);
    if (s_dm_seen_count < MC_DM_DEDUP_MAX) {
        s_dm_seen_count++;
    }
    return false;
}

// ── Radio ──────────────────────────────────────────────────────────────────

void lora_meshcore_get_radio_params(sx126x_mod_params_lora_t *mod,
                                    sx126x_pkt_params_lora_t *pkt,
                                    uint32_t *freq_hz, uint8_t *sync_word,
                                    lora_region_t region)
{
    // Runs before lora_meshcore_init(): load the persisted config here
    mc_cfg_init(region);

    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    *mod     = s_mod;
    *freq_hz = s_freq_hz;
    uint16_t preamble = MC_WIRE_PREAMBLE(s_radio.sf); // 32 symbols at SF <= 8, else 16
    xSemaphoreGive(s_cfg_mtx);

    *pkt       = mc_pkt_params(MC_WIRE_MAX_TRANS_UNIT, preamble); // RX max; real length set per TX
    *sync_word = MC_WIRE_SYNC_WORD;                              // 0x12 -> reg 0x1424

    // lora_task applies exactly these at bring-up
    s_mod_active      = *mod;
    s_freq_active     = *freq_hz;
    s_preamble_active = preamble;
}

// Put the radio into continuous RX (keeps listening after each packet).
// Caller MUST hold s_radio_mtx (it mutates radio mode vs the TX sequence).
static void mc_enter_rx(void)
{
    // Restore the full RX payload length first (frames up to 255 bytes)
    sx126x_pkt_params_lora_t pkt = mc_pkt_params(MC_WIRE_MAX_TRANS_UNIT, s_preamble_active);
    if (sx126x_set_lora_pkt_params(NULL, &pkt) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "RX: set pkt params failed");
    }

    // No timeout: RX stays on after each packet
    sx126x_status_t status = sx126x_set_rx_with_timeout_in_rtc_step(NULL, SX126X_RX_CONTINUOUS);
    if (status != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "Failed to enter continuous RX");
    }
}

// LBT windows for the modem params on the radio (RadioLibWrapper::calcMaxPacketMillis)
static void mc_lbt_windows(void)
{
    uint32_t sf = (uint32_t)s_mod_active.sf;
    // Active BW enum back to Hz
    uint32_t bw_hz = 62500;
    for (uint32_t b = 62500; b <= 500000; b *= 2) {
        sx126x_lora_bw_t e;
        if (lora_mesh_bw_to_sx126x(b, &e) && e == s_mod_active.bw) {
            bw_hz = b;
        }
    }
    uint64_t tsym_us = ((uint64_t)1000000u << sf) / bw_hz; // Symbol time 2^SF / BW
    uint64_t coeff_x4 = (sf == 5 || sf == 6) ? 25 : 17; // Extra preamble symbols x4: 6.25 (SF5/6) or 4.25
    uint64_t preamble_us = (((uint64_t)s_preamble_active + 8u) * 4u + coeff_x4) * tsym_us / 4u; // Preamble + 8 + coeff symbols
    // Payload window: airtime of a max-length frame minus the preamble
    sx126x_pkt_params_lora_t pkt = mc_pkt_params(MC_WIRE_MAX_TRANS_UNIT, s_preamble_active);
    uint64_t total_us = (uint64_t)sx126x_get_lora_time_on_air_in_ms(&pkt, &s_mod_active) * 1000u;
    uint64_t payload_us = (total_us > preamble_us) ? total_us - preamble_us : 4000000u; // 4 s if the estimate is unusable
    uint32_t cr = (uint32_t)s_mod_active.cr + 4u;
    if (cr >= 5 && cr < 8) {
        payload_us = payload_us * 8u / cr; // Rescaled for the slowest coding rate
    }
    // Both windows rounded up to whole ms
    s_lbt_preamble_ms = (uint32_t)((preamble_us + 999u) / 1000u);
    s_lbt_payload_ms  = (uint32_t)((payload_us + 999u) / 1000u);
}

// Clear LBT tracking and backoff
static void mc_lbt_reset(void)
{
    s_lbt_active  = false;
    s_lbt_header  = false;
    s_lbt_busy    = false;
    s_lbt_next_ms = 0;
}

// CustomSX1262::isReceiving: busy while PREAMBLE_DETECTED / HEADER_VALID are latched
// within their windows (stale latches are cleared). Neither IRQ reaches DIO1, so they
// are polled here; the event task's clear-all on RX_DONE ends a reception
static bool mc_lbt_busy(int64_t now)
{
    uint16_t irq = 0;
    bool busy = false;
    uint16_t clear = 0;

    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    if (sx126x_get_irq_status(NULL, &irq) != SX126X_STATUS_OK) {
        xSemaphoreGive(s_radio_mtx);
        return false; // Unreadable: treat as clear
    }
    // Latched RX progress flags
    bool preamble = (irq & SX126X_IRQ_PREAMBLE_DETECTED) != 0;
    bool header   = (irq & SX126X_IRQ_HEADER_VALID) != 0;
    if (irq & SX126X_IRQ_HEADER_ERROR) {
        s_lbt_active = false; // The event task clears it with the rest
        s_lbt_header = false;
    } else if (!header && s_lbt_header) {
        s_lbt_active = false; // Something cleared the header flag
        s_lbt_header = false;
    } else if (header) {
        // Header just seen: time the payload window
        if (!s_lbt_header) {
            s_lbt_header = true;
            s_lbt_active = true;
            s_lbt_at_ms  = now;
        }
        // Latched past a max-length payload: stale, clear it
        if (now - s_lbt_at_ms > (int64_t)s_lbt_payload_ms) {
            clear = SX126X_IRQ_PREAMBLE_DETECTED | SX126X_IRQ_HEADER_VALID | SX126X_IRQ_SYNC_WORD_VALID;
            s_lbt_active = false;
            s_lbt_header = false;
        } else {
            busy = true;
        }
    } else if (preamble) {
        // Preamble just seen: time the preamble window
        if (!s_lbt_active) {
            s_lbt_active = true;
            s_lbt_at_ms  = now;
        }
        // No header within the preamble window: stale
        if (now - s_lbt_at_ms > (int64_t)s_lbt_preamble_ms) {
            clear = SX126X_IRQ_PREAMBLE_DETECTED;
            s_lbt_active = false;
        } else {
            busy = true;
        }
    } else {
        // Nothing latched: clear
        s_lbt_active = false;
        s_lbt_header = false;
    }
    if (clear != 0) {
        sx126x_clear_irq_status(NULL, clear); // Neither is on DIO1: no edge is lost
    }
    xSemaphoreGive(s_radio_mtx);
    return busy;
}

// Apply a pending preset / custom change to the radio. Run loop only, never mid-TX
static void mc_retune(void)
{
    sx126x_mod_params_lora_t mod;
    uint32_t freq;
    uint16_t preamble;
    // Snapshot the wanted params (a later change sets the flag again)
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    s_retune_pending = false;
    mod      = s_mod;
    freq     = s_freq_hz;
    preamble = MC_WIRE_PREAMBLE(s_radio.sf);
    xSemaphoreGive(s_cfg_mtx);

    if (freq == s_freq_active && preamble == s_preamble_active && mc_mod_equal(&mod, &s_mod_active)) {
        return; // Config change that does not move the radio
    }

    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    if (s_tx_busy) {
        xSemaphoreGive(s_radio_mtx);
        s_retune_pending = true; // Retry after TX_DONE
        return;
    }

    // Config belongs in standby (SX1261-2 DS §13.4.6)
    if (sx126x_set_standby(NULL, SX126X_STANDBY_CFG_RC) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "Retune: set standby failed");
    }

    // A good packet already finished arriving: let the event task read it first
    uint16_t pending_irq = 0;
    if (s_listening && sx126x_get_irq_status(NULL, &pending_irq) == SX126X_STATUS_OK &&
            (pending_irq & SX126X_IRQ_RX_DONE) && !(pending_irq & SX126X_IRQ_CRC_ERROR)) {
        xSemaphoreGive(s_radio_mtx);
        s_retune_pending = true; // The event task re-arms RX; retune next tick
        return;
    }

    // New frequency + modem params; taken as active even if a command failed
    bool ok = sx126x_set_rf_freq(NULL, freq) == SX126X_STATUS_OK;
    ok = (sx126x_set_lora_mod_params(NULL, &mod) == SX126X_STATUS_OK) && ok;
    if (!ok) {
        ESP_LOGE(TAG, "Retune failed");
    }
    s_mod_active      = mod;
    s_freq_active     = freq;
    s_preamble_active = preamble;
    // Image calibration stays the region's band: every legal channel lies inside it
    if (s_listening) {
        mc_enter_rx();
    } else {
        sx126x_pkt_params_lora_t pkt = mc_pkt_params(MC_WIRE_MAX_TRANS_UNIT, preamble);
        sx126x_set_lora_pkt_params(NULL, &pkt); // Idle: new preamble only, stay in standby
    }
    xSemaphoreGive(s_radio_mtx);
    mc_lbt_windows(); // LBT windows follow the new params

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "Retuned: %u Hz SF%u BW#%u CR4/%u LDRO %u preamble %u", (unsigned)freq, (unsigned)mod.sf,
             (unsigned)mod.bw, (unsigned)mod.cr + 4u, (unsigned)mod.ldro, (unsigned)preamble);
#endif
}

// Set packet params with the real length, then write + transmit.
// IRQ task can't re-arm RX between steps.
static mc_tx_status_t mc_radio_tx(const uint8_t *data, uint8_t len)
{
    sx126x_pkt_params_lora_t pkt = mc_pkt_params(len, s_preamble_active); // Real frame length for this TX

    bool ok = true;
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);

    // Nothing transmits after the session closed
    if (!s_listening) {
        xSemaphoreGive(s_radio_mtx);
        return MC_TX_FAIL;
    }

    // Config belongs in standby (SX1261-2 DS §13.4.6);
    // leaving continuous RX here also stops a new packet from landing mid-sequence
    if (sx126x_set_standby(NULL, SX126X_STANDBY_CFG_RC) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "TX: set standby failed"); // Degrades to configuring in RX; later steps have their own checks
    }

    // Then defer if a good packet already finished arriving
    uint16_t pending_irq = 0;
    if (sx126x_get_irq_status(NULL, &pending_irq) == SX126X_STATUS_OK &&
            (pending_irq & SX126X_IRQ_RX_DONE) && !(pending_irq & SX126X_IRQ_CRC_ERROR)) {
        xSemaphoreGive(s_radio_mtx);
        return MC_TX_DEFER;
    }

    // Not deferring: any RX flag still latched is a CRC/header-error frame the event task will drop
    // Clear it so DIO1 is low entering TX - else TX_DONE rides an already-high DIO1, raises no rising edge, and s_tx_busy sticks
    sx126x_clear_irq_status(NULL, SX126X_IRQ_RX_DONE | SX126X_IRQ_CRC_ERROR | SX126X_IRQ_HEADER_ERROR |
                                  SX126X_IRQ_PREAMBLE_DETECTED | SX126X_IRQ_HEADER_VALID);

    if (sx126x_set_lora_pkt_params(NULL, &pkt) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "TX: set pkt params failed");
        ok = false;
    }
    // Frame into the radio buffer at offset 0
    if (ok && sx126x_write_buffer(NULL, 0, data, len) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "TX: write buffer failed");
        ok = false;
    }
    if (ok) {
        s_tx_busy = true; // Set before set_tx so a preempting IRQ sees it
        if (sx126x_set_tx(NULL, SX126X_MAX_TIMEOUT_IN_MS) != SX126X_STATUS_OK) {
            s_tx_busy = false;
            ESP_LOGE(TAG, "TX: set_tx failed");
            ok = false;
        }
    }
    if (!ok) {
        // We left continuous RX for standby above and no TX IRQ will ever come
        // to re-arm it, so restore RX here or the node goes deaf
        mc_enter_rx();
    }
    xSemaphoreGive(s_radio_mtx);
    return ok ? MC_TX_OK : MC_TX_FAIL;
}

// ── Outbox (lora_task) ─────────────────────────────────────────────────────

// Dispatcher priority (Mesh::sendFlood / sendDirect / sendZeroHop)
static uint8_t mc_prio(uint8_t route, uint8_t type)
{
    if (MC_WIRE_ROUTE_IS_FLOOD(route)) {
        return (type == MC_WIRE_PAYLOAD_PATH) ? 2 : (type == MC_WIRE_PAYLOAD_ADVERT) ? 3 : 1; // Flood: PATH 2, ADVERT 3, rest 1
    }
    return (type == MC_WIRE_PAYLOAD_PATH) ? 1 : 0; // Direct / zero-hop: PATH 1, rest 0
}

// Free outbox slots
static int mc_out_free_count(void)
{
    int n = 0;
    for (int i = 0; i < MC_OUTBOX_MAX; i++) {
        n += s_out[i].used ? 0 : 1;
    }
    return n;
}

// user: a portal text is queued; !user: an entry of type is queued
static bool mc_out_has(bool user, uint8_t type)
{
    for (int i = 0; i < MC_OUTBOX_MAX; i++) {
        if (s_out[i].used && (user ? s_out[i].user : s_out[i].type == type)) {
            return true;
        }
    }
    return false;
}

// Frame a payload into a free outbox slot, mark it seen and remember it for echo counting.
// ROUTE_FLOOD originates a flood (path hash size from the radio config) and becomes
// TRANSPORT_FLOOD when a region scope is set (MyMesh::sendFloodScoped).
// Returns the slot, -1 if the outbox is full or the frame is invalid
static int mc_out_add(uint8_t route, uint8_t type, uint8_t path_len, const uint8_t *path,
                      const uint8_t *payload, size_t payload_len, uint32_t delay_ms, uint32_t log_id)
{
    // First free slot
    int slot = -1;
    for (int i = 0; i < MC_OUTBOX_MAX; i++) {
        if (!s_out[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGW(TAG, "TX outbox full, dropping type %u", (unsigned)type);
#endif
        return -1;
    }

    // Originated flood: empty path at the configured hash size; scoped floods carry a region transport code
    uint16_t tc[2] = { 0, 0 };
    if (route == MC_WIRE_ROUTE_FLOOD) {
        uint8_t key[16];
        // Snapshot under the config lock
        xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
        uint8_t hash_size = s_radio.path_hash;
        bool scoped = s_scope_on;
        memcpy(key, s_scope_key, sizeof(key));
        xSemaphoreGive(s_cfg_mtx);
        path_len = mc_wire_path_len_encode(hash_size, 0);
        path = NULL;
        if (scoped) {
            tc[0] = mc_wire_transport_code(key, type, payload, payload_len); // tc[1] stays 0 (MyMesh)
            if (tc[0] != 0) { // 0 = crypto failure: unscoped flood
                route = MC_WIRE_ROUTE_TRANSPORT_FLOOD;
            }
        }
        memset(key, 0, sizeof(key));
    }

    // Serialize, and hash for the seen / echo tables
    mc_out_t *o = &s_out[slot];
    size_t n = mc_wire_pkt_serialize(o->frame, sizeof(o->frame), route, type, tc, path_len, path,
                                     payload, payload_len);
    uint8_t hash[MC_WIRE_MAX_HASH_SIZE];
    if (n == 0 || !mc_wire_pkt_hash(type, path_len, payload, payload_len, hash)) {
        return -1; // Slot stays free
    }
    o->used    = true;
    o->user    = false; // Callers flag portal text
    o->prio    = mc_prio(route, type);
    o->type    = type;
    o->route   = route;
    o->len     = (uint8_t)n;
    o->dm      = -1; // mc_dm_attempt links a DM
    o->dm_path = MC_WIRE_OUT_PATH_UNKNOWN;
    o->log_id  = log_id;
    o->due_ms  = mc_now_ms() + delay_ms; // Reply delays hold it back
    mc_seen_first(hash); // Relayed copies of our own packet are duplicates
    mc_echo_add(hash, log_id);
    return slot;
}

// Due entry with the best priority (earliest due among equals), -1 if none
static int mc_out_next(int64_t now)
{
    int best = -1;
    for (int i = 0; i < MC_OUTBOX_MAX; i++) {
        const mc_out_t *o = &s_out[i];
        if (!o->used || o->due_ms > now) {
            continue;
        }
        if (best < 0 || o->prio < s_out[best].prio ||
                (o->prio == s_out[best].prio && o->due_ms < s_out[best].due_ms)) {
            best = i;
        }
    }
    return best;
}

// Drop DM slot d (its queued attempts too)
static void mc_dm_free(int d)
{
    for (int i = 0; i < MC_OUTBOX_MAX; i++) {
        if (s_out[i].used && s_out[i].dm == d) {
            s_out[i].used = false;
        }
    }
    memset(&s_dms[d], 0, sizeof(s_dms[d]));
}

// DM d failed: mark it, keep the ACKs of its first on_air attempts matchable for
// MC_DM_LATE_MS (a long round trip can outlast the retries), drop the slot
static void mc_dm_give_up(int d, uint8_t on_air)
{
    mc_dm_t *dm = &s_dms[d];
    lora_mesh_log_set_delivery(dm->log_id, false, true); // Shown as failed
    // Park the aired attempts' ACKs in the late ring (oldest overwritten)
    if (on_air > 0 && on_air <= dm->n_ack && dm->log_id != 0) {
        mc_dm_late_t *l = &s_dm_late[s_dm_late_next];
        s_dm_late_next = (uint8_t)((s_dm_late_next + 1) % MC_DM_LATE_MAX);
        memcpy(l->pub, dm->pub, sizeof(l->pub));
        memcpy(l->ack, dm->ack, sizeof(l->ack));
        l->n_ack    = on_air;
        l->log_id   = dm->log_id;
        l->until_ms = mc_now_ms() + MC_DM_LATE_MS;
    }
    mc_dm_free(d);
}

// Entry i never went on air
static void mc_out_failed(int i)
{
    mc_out_t *o = &s_out[i];
    // A logged portal text is marked failed
    if (o->log_id != 0 && o->user) {
        lora_mesh_log_set_delivery(o->log_id, false, true);
    }
    if (o->type == MC_WIRE_PAYLOAD_ADVERT && MC_WIRE_ROUTE_IS_FLOOD(o->route)) {
        s_flood_req_have = false; // The portal may ask again
    }
    // A DM whose attempt never aired gives up; earlier aired attempts stay matchable
    int d = o->dm;
    o->used = false;
    if (d >= 0 && s_dms[d].used) {
        mc_dm_give_up(d, (uint8_t)(s_dms[d].n_ack - 1u)); // This entry was the last attempt
    }
}

// Entry i started on air
static void mc_out_sent(int i, uint32_t toa_ms, int64_t now)
{
    mc_out_t *o = &s_out[i];
    // DM attempt: its ACK deadline starts now (airtime + companion timeout)
    if (o->dm >= 0 && s_dms[o->dm].used) {
        mc_dm_t *dm = &s_dms[o->dm];
        dm->waiting     = true;
        dm->deadline_ms = now + toa_ms + mc_wire_dm_timeout_ms(toa_ms, o->dm_path);
    }
    // Session-start adverts are rate-limited from this send
    if (o->type == MC_WIRE_PAYLOAD_ADVERT) {
        s_advert_have = true;
        s_advert_ms   = now;
    }
    o->used = false;
}

// True if any outbox entry or DM is pending
static bool mc_pending_any(void)
{
    for (int i = 0; i < MC_OUTBOX_MAX; i++) {
        if (s_out[i].used) {
            return true;
        }
    }
    for (int i = 0; i < MC_DM_MAX; i++) {
        if (s_dms[i].used) {
            return true;
        }
    }
    return false;
}

// Session over: nothing queued goes on air, unACKed DMs are failed
static void mc_drop_pending(void)
{
    for (int i = 0; i < MC_OUTBOX_MAX; i++) {
        if (s_out[i].used && s_out[i].user && s_out[i].log_id != 0) {
            lora_mesh_log_set_delivery(s_out[i].log_id, false, true);
        }
        s_out[i].used = false;
    }
    for (int i = 0; i < MC_DM_MAX; i++) {
        if (s_dms[i].used) {
            lora_mesh_log_set_delivery(s_dms[i].log_id, false, true);
        }
        memset(&s_dms[i], 0, sizeof(s_dms[i]));
    }
}

// ── TX builders (lora_task) ────────────────────────────────────────────────

// Our advert: zero-hop (header 0x12) or flood, always with a fresh timestamp
static void mc_send_advert(bool flood)
{
    char name[MC_NAME_MAX + 1];
    mc_name_get(name);
    uint8_t app[MC_WIRE_MAX_ADVERT_DATA_SIZE];
    // app_data: chat node, our name, no location
    size_t app_len = mc_wire_advert_app_data(app, MC_WIRE_ADV_TYPE_CHAT, name, false, 0, 0);
    // Signed, with a unique timestamp
    size_t n = mc_wire_advert_build(s_payload, sizeof(s_payload), s_pub, s_prv, mc_clock_unique(), app, app_len);
    // Zero-hop = direct with an empty path
    int slot = (n == 0) ? -1
               : mc_out_add(flood ? MC_WIRE_ROUTE_FLOOD : MC_WIRE_ROUTE_DIRECT, MC_WIRE_PAYLOAD_ADVERT, 0, NULL,
                            s_payload, n, 0, 0);
    if (slot < 0 && flood) {
        s_flood_req_have = false; // Portal may ask again
    }
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "TX advert (%s): \"%s\"%s", flood ? "flood" : "zero-hop", name, (slot < 0) ? " FAILED" : "");
#endif
}

// Portal channel text -> GRP_TXT "name: text" flood; logged once (failed if it never airs)
static void mc_send_chan_text(const lora_mesh_tx_item_t *item)
{
    char name[MC_NAME_MAX + 1];
    char ch_name[MC_NAME_MAX + 1] = "";
    mc_wire_channel_t ch;
    size_t len = strnlen(item->text, sizeof(item->text) - 1);
    uint32_t log_id = 0;
    bool failed = true;

    mc_name_get(name);
    if (mc_chan_get(item->channel, &ch, ch_name)) {
        // "name: text", encrypted as GRP_TXT with a unique timestamp
        size_t tl = mc_wire_grp_text_compose(s_text, sizeof(s_text), name, (const uint8_t *)item->text, len);
        size_t n = (tl == 0) ? 0 : mc_wire_grp_txt_build(s_payload, sizeof(s_payload), &ch, mc_clock_unique(), 0,
                                                         s_text, tl);
        uint8_t hash[MC_WIRE_MAX_HASH_SIZE];
        // Log id from the packet hash prefix
        if (n > 0 && mc_wire_pkt_hash(MC_WIRE_PAYLOAD_GRP_TXT, 0, s_payload, n, hash)) {
            log_id = mc_log_id_new(hash);
            int slot = mc_out_add(MC_WIRE_ROUTE_FLOOD, MC_WIRE_PAYLOAD_GRP_TXT, 0, NULL, s_payload, n, 0, log_id);
            if (slot >= 0) {
                s_out[slot].user = true; // Marked failed if it never airs
                failed = false;
            }
        }
        memset(&ch, 0, sizeof(ch)); // Wipe the key copy
    }
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "TX text -> ch %u (%s): \"%s\"%s", (unsigned)item->channel, ch_name, item->text,
             failed ? " FAILED" : "");
#endif
    // Logged either way; a failed entry gets no id
    lora_mesh_log_append(true, 0, NULL, item->channel, ch_name, 0, 0, 0, (const uint8_t *)item->text, len,
                         failed ? 0 : log_id, failed);
}

// Queue attempt dm->sent of DM d: direct along the contact's out path if known, else flood.
// False if it cannot be built (contact gone, crypto, outbox full)
static bool mc_dm_attempt(int d)
{
    mc_dm_t *dm = &s_dms[d];
    int ci = mc_contact_find(dm->pub);
    if (ci < 0 || dm->sent >= MC_DM_ATTEMPTS || dm->n_ack >= MC_DM_ATTEMPTS) {
        return false;
    }
    // ECDH secret with the contact (cached)
    const uint8_t *secret = mc_contact_secret(ci);
    if (secret == NULL) {
        return false;
    }
    const mc_contact_t *c = &s_contacts[ci];
    uint8_t ack[MC_WIRE_ACK_SIZE];
    // Attempt number rides in the flags; ack = the value the peer returns
    size_t n = mc_wire_txt_msg_build(s_payload, sizeof(s_payload), secret, c->pub[0], s_pub[0], dm->ts, dm->sent,
                                     (const uint8_t *)dm->text, dm->text_len, s_pub, ack);
    if (n == 0) {
        return false;
    }
    if (dm->log_id == 0) {
        uint8_t hash[MC_WIRE_MAX_HASH_SIZE];
        if (!mc_wire_pkt_hash(MC_WIRE_PAYLOAD_TXT_MSG, 0, s_payload, n, hash)) {
            return false;
        }
        dm->log_id = mc_log_id_new(hash); // Stable: every retry's echo maps to it
    }
    // Direct along the known out path, else flood
    bool direct = c->out_path_len != MC_WIRE_OUT_PATH_UNKNOWN;
    int slot = direct ? mc_out_add(MC_WIRE_ROUTE_DIRECT, MC_WIRE_PAYLOAD_TXT_MSG, c->out_path_len, c->out_path,
                                   s_payload, n, 0, dm->log_id)
                      : mc_out_add(MC_WIRE_ROUTE_FLOOD, MC_WIRE_PAYLOAD_TXT_MSG, 0, NULL, s_payload, n, 0, dm->log_id);
    if (slot < 0) {
        return false;
    }
    s_out[slot].user    = true;
    s_out[slot].dm      = (int8_t)d;
    s_out[slot].dm_path = direct ? c->out_path_len : MC_WIRE_OUT_PATH_UNKNOWN;
    memcpy(dm->ack[dm->n_ack++], ack, MC_WIRE_ACK_SIZE); // This attempt's expected ACK
    dm->sent++;
    dm->waiting = false; // Deadline starts when it airs
    dm->direct  = direct;
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "TX DM -> %s attempt %u (%s)", c->name, (unsigned)(dm->sent - 1u), direct ? "direct" : "flood");
#endif
    return true;
}

// Portal DM: first attempt + one log entry. False = no DM slot free (keep it queued)
static bool mc_send_dm(const lora_mesh_tx_item_t *item)
{
    // Free DM slot
    int d = -1;
    for (int i = 0; i < MC_DM_MAX; i++) {
        if (!s_dms[i].used) {
            d = i;
            break;
        }
    }
    if (d < 0) {
        return false;
    }

    size_t len = strnlen(item->text, sizeof(item->text) - 1);
    char name[MC_NAME_MAX + 1] = "";
    bool ok = false;
    int ci = mc_contact_by_key(item->peer_key);
    mc_dm_t *dm = &s_dms[d];
    // Known contact and text that fits: queue attempt 0
    if (ci >= 0 && len > 0 && len <= MC_WIRE_MAX_TEXT_LEN) {
        mc_copy_str(name, sizeof(name), s_contacts[ci].name);
        memset(dm, 0, sizeof(*dm));
        dm->used     = true;
        memcpy(dm->pub, s_contacts[ci].pub, sizeof(dm->pub));
        dm->ts       = mc_clock_unique();
        dm->text_len = (uint8_t)len;
        memcpy(dm->text, item->text, len);
        ok = mc_dm_attempt(d);
    }
    uint32_t log_id = ok ? dm->log_id : 0;
    if (!ok) {
        memset(dm, 0, sizeof(*dm));
#ifdef POLYCAST5_DEBUG
        ESP_LOGW(TAG, "TX DM -> %08x failed (%s)", (unsigned)item->peer_key, (ci < 0) ? "unknown contact" : "build");
#endif
    }
    // One log entry, failed at once if nothing was queued
    lora_mesh_log_append(true, item->peer_key, name, LORA_MESH_DM_CHANNEL, NULL, 0, 0, 0,
                         (const uint8_t *)item->text, len, log_id, !ok);
    return true; // Item consumed either way
}

// Retries / give-ups of DMs whose ACK did not arrive in time
static void mc_dm_timeouts(int64_t now)
{
    for (int d = 0; d < MC_DM_MAX; d++) {
        mc_dm_t *dm = &s_dms[d];
        if (!dm->used || !dm->waiting || now < dm->deadline_ms) {
            continue;
        }
        // Out of attempts: fail it; late ACKs still count
        if (dm->sent >= MC_DM_ATTEMPTS) {
#ifdef POLYCAST5_DEBUG
            ESP_LOGW(TAG, "DM 0x%08x: no ACK after %u attempts", (unsigned)dm->log_id, (unsigned)dm->sent);
#endif
            mc_dm_give_up(d, dm->n_ack);
            continue;
        }
        if (mc_out_free_count() == 0) {
            dm->deadline_ms = now + 100; // Outbox full: try again shortly
            continue;
        }
        // A failed direct attempt drops the route; the retry floods (companion reset-path flow)
        int ci = mc_contact_find(dm->pub);
        if (dm->direct && ci >= 0) {
            mc_contact_set_path(ci, MC_WIRE_OUT_PATH_UNKNOWN, NULL);
        }
        if (!mc_dm_attempt(d)) {
            mc_dm_give_up(d, dm->n_ack);
        }
    }
}

// An ACK value arrived: settle the pending (or given-up) DM it answers. *ci_out = its contact slot (-1 if none)
static bool mc_dm_acked(const uint8_t ack[MC_WIRE_ACK_SIZE], int *ci_out)
{
    *ci_out = -1;
    // Pending DMs: an ACK of any attempt settles it
    for (int d = 0; d < MC_DM_MAX; d++) {
        mc_dm_t *dm = &s_dms[d];
        if (!dm->used) {
            continue;
        }
        for (int k = 0; k < dm->n_ack; k++) {
            if (memcmp(dm->ack[k], ack, MC_WIRE_ACK_SIZE) == 0) {
#ifdef POLYCAST5_DEBUG
                ESP_LOGI(TAG, "DM 0x%08x ACKed (attempt %d)", (unsigned)dm->log_id, k);
#endif
                lora_mesh_log_set_delivery(dm->log_id, true, false);
                *ci_out = mc_contact_find(dm->pub);
                mc_dm_free(d);
                return true;
            }
        }
    }
    // Given-up DMs still in their grace window
    int64_t now = mc_now_ms();
    for (int i = 0; i < MC_DM_LATE_MAX; i++) {
        mc_dm_late_t *l = &s_dm_late[i];
        if (l->n_ack == 0 || now >= l->until_ms) {
            continue;
        }
        for (int k = 0; k < l->n_ack; k++) {
            if (memcmp(l->ack[k], ack, MC_WIRE_ACK_SIZE) == 0) {
#ifdef POLYCAST5_DEBUG
                ESP_LOGI(TAG, "DM 0x%08x ACKed late (attempt %d)", (unsigned)l->log_id, k);
#endif
                lora_mesh_log_set_delivery(l->log_id, true, false);
                *ci_out = mc_contact_find(l->pub);
                memset(l, 0, sizeof(*l));
                return true;
            }
        }
    }
    return false;
}

// ACK from an ACK / multipart-ACK packet (BaseChatMesh::onAckRecv). A flooded ACK while
// we hold a direct route means the peer lacks ours: send it the return path again
static void mc_ack_recv(const mc_wire_pkt_t *pkt, const uint8_t ack[MC_WIRE_ACK_SIZE])
{
    int ci = -1;
    if (!mc_dm_acked(ack, &ci) || ci < 0 || !MC_WIRE_ROUTE_IS_FLOOD(pkt->route) ||
            s_contacts[ci].out_path_len == MC_WIRE_OUT_PATH_UNKNOWN) {
        return;
    }
    // PATH with the route this ACK flooded along, direct along our out path after MC_PATH_RETRY_MS
    const uint8_t *secret = mc_contact_secret(ci);
    const mc_contact_t *c = &s_contacts[ci];
    size_t n = (secret == NULL) ? 0
               : mc_wire_path_build(s_payload, sizeof(s_payload), secret, c->pub[0], s_pub[0], pkt->path_len,
                                    pkt->path, 0, NULL, 0);
    if (n > 0) {
        mc_out_add(MC_WIRE_ROUTE_DIRECT, MC_WIRE_PAYLOAD_PATH, c->out_path_len, c->out_path, s_payload, n,
                   MC_PATH_RETRY_MS, 0);
    }
}

// ── RX (lora_task) ─────────────────────────────────────────────────────────

// ADVERT (Mesh.cpp + BaseChatMesh::onAdvertRecv): named, signature-checked, newer than
// the contact's last advert; adds or refreshes the contact and its roster entry
static void mc_rx_advert(const mc_wire_pkt_t *pkt, const uint8_t hash[MC_WIRE_MAX_HASH_SIZE],
                         int8_t rssi, int8_t snr)
{
    POLYCAST5_USE_PSRAM_BSS static mc_wire_advert_t adv; // Run loop only; keeps the verify chain's caller frame small
    mc_wire_adv_result_t res = mc_wire_advert_parse(pkt->payload, pkt->payload_len, &adv);
    if (res == MC_WIRE_ADV_SHORT) {
        return;
    }
    if (s_id_ok && memcmp(adv.pub, s_pub, MC_WIRE_PUB_KEY_SIZE) == 0) {
        return; // Our own advert relayed back
    }
    if (!mc_seen_first(hash)) {
        return;
    }
    if (res != MC_WIRE_ADV_OK) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   advert ignored (%s)", (res == MC_WIRE_ADV_NO_NAME) ? "no name" : "bad app_data");
#endif
        return;
    }
    // Replay guard: must be newer than the contact's last advert
    int ci = mc_contact_find(adv.pub);
    if (ci >= 0 && adv.timestamp <= s_contacts[ci].last_adv_ts) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   advert from \"%s\" not newer (%u <= %u): replay", s_contacts[ci].name,
                 (unsigned)adv.timestamp, (unsigned)s_contacts[ci].last_adv_ts);
#endif
        return;
    }
    // Signature last: Ed25519 verify is the costly check
    if (!mc_wire_advert_verify(&adv)) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGW(TAG, "   advert signature INVALID");
#endif
        return;
    }
#ifdef POLYCAST5_DEBUG
    static bool s_hwm_logged = false;
    if (!s_hwm_logged) {
        s_hwm_logged = true; // Deepest call chain (Ed25519 verify) has run
        ESP_LOGI(TAG, "lora_task stack high-water after advert verify: %u bytes free",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
#endif

    // Add or refresh the contact; a new one may evict another
    uint32_t evicted = 0;
    uint32_t now = mc_clock_now();
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    bool fresh = ci < 0;
    if (fresh) {
        ci = mc_contact_alloc_locked(&evicted);
        memset(&s_contacts[ci], 0, sizeof(s_contacts[ci]));
        s_contacts[ci].used = true;
        memcpy(s_contacts[ci].pub, adv.pub, MC_WIRE_PUB_KEY_SIZE);
        s_contacts[ci].out_path_len = MC_WIRE_OUT_PATH_UNKNOWN;
    }
    mc_contact_t *c = &s_contacts[ci];
    mc_copy_str(c->name, sizeof(c->name), adv.name);
    c->type        = adv.adv_type;
    c->last_adv_ts = adv.timestamp;
    c->last_heard  = now;
    s_contacts_dirty = true; // Saved by mc_flush_nvs
    xSemaphoreGive(s_cfg_mtx);
    if (fresh) {
        // New occupant: drop the slot's cached ECDH secret
        s_secret_ok &= ~(1u << ci);
        memset(s_secret[ci], 0, sizeof(s_secret[ci]));
    }

    uint32_t key = mc_key_of(adv.pub);
    if (evicted != 0 && evicted != key) {
        mc_roster_evicted(evicted); // Its roster slot goes to this contact
    }
    uint8_t hops = MC_WIRE_ROUTE_IS_FLOOD(pkt->route) ? pkt->hash_count : 0; // Zero-hop: 0
    mc_roster_seen(ci, rssi, snr, hops);
    lora_mesh_node_stamp_newer(key, adv.timestamp); // Keep the roster's replay stamp in step
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "   advert %s \"%s\" (%s) ts=%u%s", s_node_id[0] ? "from" : "(no identity yet) from", c->name,
             mc_role_label(c->type), (unsigned)adv.timestamp, fresh ? " NEW contact" : "");
#endif
}

// GRP_TXT: up to 4 hash-matching channels in slot order, the first MAC-valid one wins
static void mc_rx_grp(const mc_wire_pkt_t *pkt, const uint8_t hash[MC_WIRE_MAX_HASH_SIZE],
                      int8_t rssi, int8_t snr)
{
    // Named channels whose 1-byte hash matches, copied out under the lock
    int n = 0;
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX && n < MC_GRP_SEARCH; i++) {
        const mc_chan_t *c = &s_chans[i];
        if (c->used && c->name[0] != '\0' && c->ch.hash == pkt->payload[0]) {
            s_rx_chans[n].slot = (uint8_t)i;
            s_rx_chans[n].ch   = c->ch;
            mc_copy_str(s_rx_chans[n].name, sizeof(s_rx_chans[n].name), c->name);
            n++;
        }
    }
    xSemaphoreGive(s_cfg_mtx);

    // First candidate whose MAC verifies takes the packet
    for (int j = 0; j < n; j++) {
        size_t len = mc_wire_grp_open(&s_rx_chans[j].ch, pkt->payload, pkt->payload_len, s_scratch, sizeof(s_scratch));
        if (len == 0) { // Wrong key or bad MAC
            continue;
        }
        mc_wire_grp_msg_t m;
        if (!mc_wire_grp_txt_parse(s_scratch, len, &m)) {
            break; // MAC-valid but not plain text: dropped (BaseChatMesh)
        }
        // Split "sender: text"; no sender = all text
        size_t sender_len = 0;
        size_t ofs = 0;
        char from[LORA_MESH_NAME_MAX + 1] = "";
        const char *text = m.text;
        size_t text_len = m.text_len;
        if (mc_wire_split_sender(m.text, m.text_len, &sender_len, &ofs)) {
            size_t fl = mc_wire_utf8_clamp((const uint8_t *)m.text, sender_len, LORA_MESH_NAME_MAX); // Clamped to the store's name size
            memcpy(from, m.text, fl);
            from[fl] = '\0';
            text     = m.text + ofs;
            text_len = m.text_len - ofs;
        }
        uint8_t hops = MC_WIRE_ROUTE_IS_FLOOD(pkt->route) ? pkt->hash_count : 0;
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   TEXT ch %u (%s) from \"%s\": \"%.*s\"", (unsigned)s_rx_chans[j].slot, s_rx_chans[j].name,
                 from, (int)text_len, text);
#endif
        lora_mesh_log_append(false, 0, from, s_rx_chans[j].slot, s_rx_chans[j].name, rssi, snr, hops,
                             (const uint8_t *)text, text_len, mc_hash_id(hash), false);
        break;
    }
    memset(s_rx_chans, 0, sizeof(s_rx_chans)); // Wipe the key copies
}

// Reply to a DM: PATH(+ACK) by flood when it arrived by flood, else a bare ACK, direct
// along the contact's out path if known (BaseChatMesh::onPeerDataRecv / sendAckTo)
static void mc_reply_ack(int ci, const mc_wire_pkt_t *pkt, const uint8_t *secret,
                         const uint8_t *ack, uint8_t ack_len)
{
    const mc_contact_t *c = &s_contacts[ci];
    if (MC_WIRE_ROUTE_IS_FLOOD(pkt->route)) { // Flooded DM: return path with the ACK inside, flooded
        size_t n = mc_wire_path_build(s_payload, sizeof(s_payload), secret, c->pub[0], s_pub[0], pkt->path_len,
                                      pkt->path, MC_WIRE_PAYLOAD_ACK, ack, ack_len);
        if (n > 0) {
            mc_out_add(MC_WIRE_ROUTE_FLOOD, MC_WIRE_PAYLOAD_PATH, 0, NULL, s_payload, n, MC_WIRE_ACK_DELAY_MS, 0);
        }
    } else if (c->out_path_len == MC_WIRE_OUT_PATH_UNKNOWN) { // No route to them: flood a bare ACK
        mc_out_add(MC_WIRE_ROUTE_FLOOD, MC_WIRE_PAYLOAD_ACK, 0, NULL, ack, ack_len, MC_WIRE_ACK_DELAY_MS, 0);
    } else { // Bare ACK along their out path
        mc_out_add(MC_WIRE_ROUTE_DIRECT, MC_WIRE_PAYLOAD_ACK, c->out_path_len, c->out_path, ack, ack_len,
                   MC_WIRE_ACK_DELAY_MS, 0);
    }
}

// Decrypted TXT_MSG from contact ci: log once per (peer, ts, text), ACK every attempt
static void mc_rx_txt(int ci, const mc_wire_pkt_t *pkt, const uint8_t hash[MC_WIRE_MAX_HASH_SIZE],
                      const uint8_t *secret, size_t len, int8_t rssi, int8_t snr)
{
    mc_wire_dm_msg_t msg;
    if (!mc_wire_txt_msg_parse(s_scratch, len, s_contacts[ci].pub, s_pub, &msg)) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   DM from \"%s\": invalid or unsupported text type", s_contacts[ci].name);
#endif
        return;
    }
    uint8_t hops = MC_WIRE_ROUTE_IS_FLOOD(pkt->route) ? pkt->hash_count : 0;
    uint32_t key = mc_key_of(s_contacts[ci].pub);
    mc_contact_heard(ci);
    mc_roster_seen(ci, rssi, snr, hops);
    bool dup = mc_dm_dup(key, msg.timestamp, msg.text, msg.text_len); // Retries reuse ts and text
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "   DM from \"%s\" attempt %u%s: \"%.*s\"", s_contacts[ci].name, (unsigned)msg.attempt,
             dup ? " (retry, already stored)" : "", (int)msg.text_len, msg.text);
#endif
    if (!dup) {
        lora_mesh_log_append(false, key, s_contacts[ci].name, LORA_MESH_DM_CHANNEL, NULL, rssi, snr, hops,
                             (const uint8_t *)msg.text, msg.text_len, mc_hash_id(hash), false);
    }
    mc_reply_ack(ci, pkt, secret, msg.ack, msg.ack_len); // Every attempt is ACKed, duplicates too
    memset(&msg, 0, sizeof(msg));
}

// Decrypted PATH from contact ci: learn our out path, take an embedded ACK, and answer a
// flooded PATH with our return path sent direct along it (Mesh.cpp + onContactPathRecv)
static void mc_rx_path(int ci, const mc_wire_pkt_t *pkt, const uint8_t *secret, size_t len,
                       int8_t rssi, int8_t snr)
{
    mc_wire_path_t p;
    if (!mc_wire_path_parse(s_scratch, len, &p)) {
        return;
    }
    mc_contact_set_path(ci, p.path_len, p.path); // Learn our out path to them
    mc_contact_heard(ci);
    mc_roster_seen(ci, rssi, snr, MC_WIRE_ROUTE_IS_FLOOD(pkt->route) ? pkt->hash_count : 0);
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "   PATH from \"%s\": %u hop(s) x %uB%s", s_contacts[ci].name,
             (unsigned)mc_wire_path_hash_count(p.path_len), (unsigned)mc_wire_path_hash_size(p.path_len),
             (p.extra_type == MC_WIRE_PAYLOAD_ACK) ? " + ACK" : "");
#endif

    // ACK carried as the PATH's extra
    uint8_t ack[MC_WIRE_ACK_SIZE];
    if (mc_wire_path_ack(&p, ack)) {
        int unused;
        mc_dm_acked(ack, &unused);
    }

    // Flooded PATH: answer with ours, direct along the path just learned
    if (MC_WIRE_ROUTE_IS_FLOOD(pkt->route)) {
        const mc_contact_t *c = &s_contacts[ci];
        size_t n = mc_wire_path_build(s_payload, sizeof(s_payload), secret, c->pub[0], s_pub[0], pkt->path_len,
                                      pkt->path, 0, NULL, 0);
        if (n > 0) {
            mc_out_add(MC_WIRE_ROUTE_DIRECT, MC_WIRE_PAYLOAD_PATH, c->out_path_len, c->out_path, s_payload, n,
                       MC_PATH_RETURN_MS, 0);
        }
    }
}

// TXT_MSG / PATH addressed to us: try every contact whose pub[0] matches the source hash
static void mc_rx_dm(const mc_wire_pkt_t *pkt, const uint8_t hash[MC_WIRE_MAX_HASH_SIZE],
                     int8_t rssi, int8_t snr)
{
    uint8_t dest = 0;
    uint8_t src = 0;
    // Needs our identity, and our hash as destination
    if (!s_id_ok || !mc_wire_dm_hashes(pkt->payload, pkt->payload_len, &dest, &src) || dest != s_pub[0]) {
        return;
    }
    // Contacts sharing the 1-byte source hash: the first whose MAC verifies wins
    int tried = 0;
    for (int ci = 0; ci < LORA_MESH_NODE_MAX && tried < MC_PEER_SEARCH; ci++) {
        if (!s_contacts[ci].used || s_contacts[ci].pub[0] != src) {
            continue;
        }
        tried++;
        const uint8_t *secret = mc_contact_secret(ci);
        size_t len = (secret == NULL) ? 0
                     : mc_wire_dm_open(secret, pkt->payload, pkt->payload_len, s_scratch, sizeof(s_scratch));
        if (len == 0) {
            continue;
        }
        if (pkt->type == MC_WIRE_PAYLOAD_PATH) {
            mc_rx_path(ci, pkt, secret, len, rssi, snr);
        } else {
            mc_rx_txt(ci, pkt, hash, secret, len, rssi, snr);
        }
        memset(s_scratch, 0, sizeof(s_scratch)); // Wipe the plaintext
        return;
    }
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "   %s for us from unknown peer %02x", (pkt->type == MC_WIRE_PAYLOAD_PATH) ? "PATH" : "DM",
             (unsigned)src);
#endif
}

#ifdef POLYCAST5_DEBUG
// Payload type name for logs
static const char *mc_type_name(uint8_t type)
{
    static const char *const names[16] = {
        "REQ", "RESPONSE", "TXT_MSG", "ACK", "ADVERT", "GRP_TXT", "GRP_DATA", "ANON_REQ",
        "PATH", "TRACE", "MULTIPART", "CONTROL", "?", "?", "?", "RAW",
    };
    return names[type & 15];
}
#endif

// One received frame: parse -> own echo -> seen table -> per-type handler (spec §12)
static void mc_process_rx(const mc_rx_frame_t *f)
{
    mc_wire_pkt_t pkt;
    uint8_t hash[MC_WIRE_MAX_HASH_SIZE];
    if (!mc_wire_pkt_parse(f->data, f->len, &pkt) ||
            !mc_wire_pkt_hash(pkt.type, pkt.path_len, pkt.payload, pkt.payload_len, hash)) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "RX malformed frame (%u bytes, header 0x%02x)", (unsigned)f->len, (unsigned)f->data[0]);
#endif
        return;
    }
    bool flood = MC_WIRE_ROUTE_IS_FLOOD(pkt.route);

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "RX %s %s%s hops=%u payload=%u rssi=%d snr=%d", mc_type_name(pkt.type),
             flood ? "flood" : (pkt.hash_count == 0) ? "zero-hop" : "direct",
             MC_WIRE_ROUTE_HAS_TC(pkt.route) ? "+scope" : "", (unsigned)pkt.hash_count,
             (unsigned)pkt.payload_len, f->rssi, f->snr);
#endif

    // Our own packet relayed back: count the repeat (no-op unless it is a logged text)
    uint32_t echo_id = 0;
    if (mc_echo_find(hash, &echo_id)) {
        if (flood) {
            lora_mesh_log_mark_heard(echo_id);
        }
        return;
    }

    // Direct packet in transit to someone else: only an ACK is peeked (Mesh.cpp early ACK)
    if (!flood && pkt.hash_count > 0) {
        uint8_t ack[MC_WIRE_ACK_SIZE];
        if (pkt.type == MC_WIRE_PAYLOAD_ACK && mc_wire_ack_parse(pkt.payload, pkt.payload_len, ack)) {
            mc_ack_recv(&pkt, ack);
        }
        return;
    }

    switch (pkt.type) {
    case MC_WIRE_PAYLOAD_ADVERT:
        mc_rx_advert(&pkt, hash, f->rssi, f->snr); // Dedups after its own-advert check
        break;
    case MC_WIRE_PAYLOAD_GRP_TXT:
        if (pkt.payload_len > 1 + MC_WIRE_CIPHER_MAC_SIZE && mc_seen_first(hash)) { // Data past hash + MAC; first copy only
            mc_rx_grp(&pkt, hash, f->rssi, f->snr);
        }
        break;
    case MC_WIRE_PAYLOAD_TXT_MSG:
    case MC_WIRE_PAYLOAD_PATH:
        if (mc_wire_dm_hashes(pkt.payload, pkt.payload_len, NULL, NULL) && mc_seen_first(hash)) { // Long enough; first copy only
            mc_rx_dm(&pkt, hash, f->rssi, f->snr);
        }
        break;
    case MC_WIRE_PAYLOAD_ACK: {
        uint8_t ack[MC_WIRE_ACK_SIZE];
        if (mc_wire_ack_parse(pkt.payload, pkt.payload_len, ack) && mc_seen_first(hash)) { // First copy only
            mc_ack_recv(&pkt, ack);
        }
        break;
    }
    case MC_WIRE_PAYLOAD_MULTIPART: {
        // Only the multipart ACK; it dedups on the hash of the inner ACK payload
        uint8_t ack[MC_WIRE_ACK_SIZE];
        uint8_t inner[MC_WIRE_MAX_HASH_SIZE];
        if (mc_wire_multi_ack_parse(pkt.payload, pkt.payload_len, ack) &&
                mc_wire_pkt_hash(pkt.type, pkt.path_len, pkt.payload + 1, pkt.payload_len - 1u, inner) &&
                mc_seen_first(inner)) {
            mc_ack_recv(&pkt, ack);
        }
        break;
    }
    default:
        break; // REQ / RESPONSE / ANON_REQ / GRP_DATA / TRACE / CONTROL / RAW: unsupported
    }
}

// ── IRQ handling + session ─────────────────────────────────────────────────

void lora_meshcore_handle_irq(uint16_t irq_flags)
{
    _Static_assert(sizeof(s_irq_frame.data) >= 255, "frame buffer must hold any uint8_t LoRa length");

    if (s_radio_mtx == NULL || s_rx_q == NULL) {
        return; // a stray IRQ before init: radio isn't ours yet
    }

    uint8_t rx_size = 0;
    int8_t  rssi = 0, snr = 0;
    bool    have_pkt = false;
    bool    crc_present = true;

    // The DIO1 ISR is edge-triggered, so we must consume every latched event in
    // one pass (TX_DONE and RX_DONE can co-latch) and clear IRQ_ALL — otherwise
    // a leftover flag keeps DIO1 high and no future edge is generated.
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);

    if (irq_flags & SX126X_IRQ_RX_DONE) {
        sx126x_rx_buffer_status_t rx_status = {0};
        if (sx126x_get_rx_buffer_status(NULL, &rx_status) == SX126X_STATUS_OK) {
            rx_size = rx_status.pld_len_in_bytes;
            sx126x_pkt_status_lora_t st = {0};
            sx126x_get_lora_pkt_status(NULL, &st); // Packet RSSI / SNR
            rssi = st.rssi_pkt_in_dbm;
            snr  = st.snr_pkt_in_db;
            // MeshCore drops frames whose LoRa header says no payload CRC
            uint8_t hdr = 0;
            if (sx126x_read_register(NULL, MC_REG_RX_HDR_CRC, &hdr, 1) == SX126X_STATUS_OK) {
                crc_present = (hdr & 0x10) != 0;
            }
            // CRC errors co-latch with RX_DONE; reject those and empty frames.
            if (!(irq_flags & SX126X_IRQ_CRC_ERROR) && crc_present && rx_size > 0 &&
                sx126x_read_buffer(NULL, rx_status.buffer_start_pointer, s_irq_frame.data, rx_size) == SX126X_STATUS_OK) {
                have_pkt = true;
            }
        }
    }

    // A TX ends on completion OR its watchdog timeout. Continuous RX never raises
    // TIMEOUT, so this only fires for the TX path — and clearing s_tx_busy here is
    // what lets RX re-arm again after a wedged/aborted TX.
    if (irq_flags & (SX126X_IRQ_TX_DONE | SX126X_IRQ_TIMEOUT)) {
        s_tx_busy = false;
    }

    sx126x_clear_irq_status(NULL, SX126X_IRQ_ALL);

    // Re-arm continuous RX, but never while a TX we started is still on air, and
    // only while a portal session is active
    if (!s_tx_busy && s_listening) {
        mc_enter_rx();
    }
    xSemaphoreGive(s_radio_mtx);

    // All decoding happens on lora_task
    if (have_pkt) {
        s_irq_frame.len  = rx_size;
        s_irq_frame.rssi = rssi;
        s_irq_frame.snr  = snr;
        if (xQueueSend(s_rx_q, &s_irq_frame, 0) != pdTRUE) { // Never blocks the event task
            ESP_LOGW(TAG, "RX queue full, frame dropped (%u bytes)", (unsigned)rx_size);
        }
    } else if (irq_flags & SX126X_IRQ_RX_DONE) { // RX_DONE but rejected or unread
        ESP_LOGW(TAG, "RX dropped (size=%u crc_err=%d no_crc=%d rssi=%d snr=%d)", rx_size,
                 (irq_flags & SX126X_IRQ_CRC_ERROR) ? 1 : 0, crc_present ? 0 : 1, rssi, snr);
    }
}

void lora_meshcore_resume_rx(void)
{
    // Only re-arm if a portal session is active; otherwise the radio should stay in the standby it woke into
    if (s_radio_mtx == NULL || !s_listening) {
        return;
    }
    // A light-sleep entry idled the radio while a TX may have been in flight; that TX is gone
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    s_tx_busy = false;
    mc_enter_rx();
    xSemaphoreGive(s_radio_mtx);
}

void lora_meshcore_listen_start(void)
{
    // Portal page opened: start listening for the mesh and announce ourselves
    if (g_lora_mesh_mode != LORA_MESH_MESHCORE || s_radio_mtx == NULL) {
        return;
    }

    // No identity yet: draw its seeds here. The caller just brought the SoftAP up (RF on, true
    // TRNG) and can't stop it before this returns; lora_task may run after RF is already off
    if (!s_id_ok && !s_id_seeds_ready) {
        lora_mesh_random(&s_id_seeds[0][0], sizeof(s_id_seeds)); // All MC_ID_TRIES seeds at once
        __atomic_thread_fence(__ATOMIC_SEQ_CST);                 // Seeds visible before the flag
        s_id_seeds_ready = true;
    }

    // Start each session with an empty TX queue so a message that somehow survived
    // a previous session's close (a send racing the reset) can never go out now
    lora_mesh_tx_reset();

    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    s_tx_busy   = false;
    s_listening = true;
    mc_enter_rx();
    xSemaphoreGive(s_radio_mtx);

    // The run loop (sole TX producer) drops the last session's leftovers and sends a zero-hop advert
    s_session_gen++;
    s_advert_zero_req  = false;
    s_advert_flood_req = false;
    s_announce_pending = true; // Session-start advert (rate-limited)
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "MeshCore: listening (portal open)");
#endif
}

void lora_meshcore_listen_stop(void)
{
    // Portal page closed: idle the radio to standby to stop draining the battery
    if (s_radio_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    s_listening        = false;
    s_announce_pending = false;
    s_advert_zero_req  = false;
    s_advert_flood_req = false;
    s_tx_busy          = false;
    sx126x_set_standby(NULL, SX126X_STANDBY_CFG_RC); // RX off
    sx126x_clear_irq_status(NULL, SX126X_IRQ_ALL);   // Drop latched events
    xSemaphoreGive(s_radio_mtx);

    // Drop text queued but not yet sent; the run loop drops its outbox and DM retries
    lora_mesh_tx_reset();
    s_session_gen++;

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "MeshCore: idle (portal closed)");
#endif
}

bool lora_meshcore_session_active(void)
{
    return s_listening;
}

// ── Identity ───────────────────────────────────────────────────────────────

// Publish the identity: node id, default name (uppercase hex of pub[0..4))
static void mc_identity_publish(void)
{
    char id[LORA_MESH_ID_MAX + 1] = { 0 };
    char def[sizeof(s_name_default)];
    mc_wire_hex(id, sizeof(id), s_pub, 4); // 8 lowercase hex chars
    // Default name: the same 8 hex chars in uppercase
    for (size_t i = 0; i < sizeof(def); i++) {
        char c = id[i];
        def[i] = (c >= 'a' && c <= 'f') ? (char)(c - 'a' + 'A') : c;
    }
    def[sizeof(def) - 1] = '\0';
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    memcpy(s_name_default, def, sizeof(s_name_default));
    xSemaphoreGive(s_cfg_mtx);

    // Lock-free readers see "" until the first char lands
    memcpy(s_node_id + 1, id + 1, sizeof(s_node_id) - 1);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    s_node_id[0] = id[0];
    s_id_ok = true;
}

// Check the stored identity (MeshCore validatePrivateKey + sign/verify; lora_task stack).
// One that fails is replaced on the next portal session
static void mc_identity_boot(void)
{
    if (!s_id_loaded || s_id_ok) {
        return;
    }
    s_id_loaded = false; // Checked once
    if (mc_wire_identity_check(s_pub, s_prv)) {
        mc_identity_publish();
        return;
    }
    ESP_LOGE(TAG, "Stored identity is invalid: a new one is made on the next portal session");
    memset(s_prv, 0, sizeof(s_prv));
    memset(s_pub, 0, sizeof(s_pub));
}

// First session: make the keypair from the seeds listen_start drew with RF on, persist it once
static void mc_identity_generate(void)
{
    if (!s_id_seeds_ready) {
        return;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // Pairs with listen_start's fence
    bool ok = false;
    for (int i = 0; i < MC_ID_TRIES && !ok; i++) {
        ok = mc_wire_identity_from_seed(s_id_seeds[i], s_pub, s_prv); // false: reserved pub[0], next seed
    }
    memset(s_id_seeds, 0, sizeof(s_id_seeds)); // Seeds are single use
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   // Wipe lands before the flag clears
    s_id_seeds_ready = false;
    if (!ok) {
        memset(s_prv, 0, sizeof(s_prv));
        return; // Next session draws again
    }
    s_id_saved = mc_identity_save() == ESP_OK; // Retried from the run loop if it failed
    mc_identity_publish();
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "Identity created: %s", s_node_id);
#endif
}

void lora_meshcore_init(void)
{
    mc_cfg_init(lora_pcp_load_region_nvs()); // No-op if get_radio_params already loaded it

    // Radio mutex and RX queue (static storage), once
    if (s_radio_mtx == NULL) {
        s_radio_mtx = xSemaphoreCreateMutex();
    }
    if (s_rx_q == NULL) {
        s_rx_q = xQueueCreateStatic(MC_RX_QUEUE_LEN, sizeof(mc_rx_frame_t), s_rx_q_storage, &s_rx_q_struct);
    }
    // Fail loudly at boot rather than NULL-dereference later in the run loop / IRQ path (matches lora_task)
    configASSERT(s_radio_mtx);
    configASSERT(s_rx_q);

    // Registered once: every esp_restart then writes the contacts / identity the debounce still holds
    static bool s_shutdown_reg = false;
    if (!s_shutdown_reg) {
        s_shutdown_reg = true;
        esp_err_t err = esp_register_shutdown_handler(mc_shutdown_flush);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Shutdown handler not registered: %s", esp_err_to_name(err));
        }
    }

    if (s_freq_active == 0) {
        s_retune_pending = true; // Radio not brought up from get_radio_params: let the run loop configure it
        return;
    }

    // Sync word 0x12 must read back as 0x14 0x24 (RadioLib "private", what MeshCore uses)
    static bool s_sync_checked = false;
    if (!s_sync_checked) {
        s_sync_checked = true;
        const uint8_t want[2] = { 0x14, 0x24 };
        uint8_t got[2] = { 0, 0 };
        xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
        sx126x_write_register(NULL, MC_REG_SYNC_WORD, want, sizeof(want));
        bool ok = sx126x_read_register(NULL, MC_REG_SYNC_WORD, got, sizeof(got)) == SX126X_STATUS_OK &&
                  memcmp(got, want, sizeof(want)) == 0;
        xSemaphoreGive(s_radio_mtx);
        if (!ok) {
            ESP_LOGE(TAG, "Sync word reads 0x%02x%02x, want 0x1424", (unsigned)got[0], (unsigned)got[1]);
        }
    }
}

const char *lora_meshcore_node_id(void)
{
    return s_node_id;
}

// ── Main loop ──────────────────────────────────────────────────────────────

// Adverts and one portal text into the outbox
static void mc_tx_produce(int64_t now)
{
    // One advert queued at a time: portal flood, portal zero-hop, then the session-start one
    if (!mc_out_has(false, MC_WIRE_PAYLOAD_ADVERT)) {
        if (s_advert_flood_req) {
            s_advert_flood_req = false;
            mc_send_advert(true);
        } else if (s_advert_zero_req) {
            s_advert_zero_req  = false;
            s_announce_pending = false;
            mc_send_advert(false);
        } else if (s_announce_pending) {
            s_announce_pending = false;
            if (!s_advert_have || now - s_advert_ms >= MC_ADVERT_SESSION_MS) {
                mc_send_advert(false); // Session start: nearby nodes learn us
            }
        }
    }

    // One portal text at a time keeps FIFO order and leaves outbox room for replies
    if (mc_out_has(true, 0) || mc_out_free_count() < 2) {
        return;
    }
    uint32_t gen = s_session_gen; // Detects a session change during the send
    if (!lora_mesh_tx_peek(&s_tx_item)) {
        return;
    }
    // Peek (don't pop) so an item that must wait for a DM slot stays queued
    bool done = true;
    if (s_tx_item.channel == LORA_MESH_DM_CHANNEL) {
        done = mc_send_dm(&s_tx_item); // False: no DM slot, keep it queued
    } else {
        mc_send_chan_text(&s_tx_item);
    }
    if (gen != s_session_gen) {
        mc_drop_pending(); // Session closed meanwhile: the queue was reset, nothing to pop
    } else if (done) {
        lora_mesh_tx_pop(); // Sole consumer
    }
}

// Put the best due outbox entry on air after listen-before-talk. True if the radio was touched
static bool mc_tx_service(int64_t now)
{
    int i = mc_out_next(now);
    if (i < 0) {
        // Nothing due (an ACK can drop a DM retry mid-backoff): the next frame must not inherit
        // this busy streak or latch timing
        s_lbt_busy   = false;
        s_lbt_active = false;
        s_lbt_header = false;
        return false;
    }
    if (now < s_lbt_next_ms) {
        return false;
    }
    // Listen before talk: back off 120..360 ms while busy, transmit anyway after MC_LBT_GIVEUP_MS
    if (mc_lbt_busy(now)) {
        if (!s_lbt_busy) {
            s_lbt_busy    = true;
            s_lbt_busy_ms = now;
        }
        if (now - s_lbt_busy_ms <= MC_LBT_GIVEUP_MS) {
            uint8_t r = 0;
            lora_mesh_random(&r, 1);
            s_lbt_next_ms = now + MC_LBT_RETRY_MS * (1 + r % 3);
            return false;
        }
#ifdef POLYCAST5_DEBUG
        ESP_LOGW(TAG, "Channel busy for %u ms: transmitting anyway", (unsigned)MC_LBT_GIVEUP_MS);
#endif
    }
    s_lbt_busy = false; // Busy streak over

    mc_out_t *o = &s_out[i];
    // Copy to internal RAM for SPI; airtime for the duty-cycle guard
    memcpy(s_tx_frame, o->frame, o->len);
    sx126x_pkt_params_lora_t pkt = mc_pkt_params(o->len, s_preamble_active);
    uint32_t toa = sx126x_get_lora_time_on_air_in_ms(&pkt, &s_mod_active);
    if (!lora_mesh_airtime_ok(toa)) {
        ESP_LOGW(TAG, "TX refused: duty cycle (%u ms, type %u)", (unsigned)toa, (unsigned)o->type);
        mc_out_failed(i);
        return false;
    }

    // DEFER leaves the entry queued for the next pass
    mc_tx_status_t st = mc_radio_tx(s_tx_frame, o->len);
    if (st == MC_TX_OK) {
        lora_mesh_airtime_used(toa);
        s_tx_watchdog_ms = toa + MC_TX_WATCHDOG_MS; // Slow presets run past 10 s on air
        mc_out_sent(i, toa, now);
    } else if (st == MC_TX_FAIL) {
        mc_out_failed(i);
    }
    return true;
}

// Debounced NVS writes: contacts, and an identity whose first save failed
static void mc_flush_nvs(int64_t now)
{
    static int64_t s_contacts_ms = 0;
    static int64_t s_id_ms = 0;
    static bool    s_contacts_once = false;

    // Contacts: first save at once, then at most every MC_SAVE_MS
    if (s_contacts_dirty && (!s_contacts_once || now - s_contacts_ms >= MC_SAVE_MS)) {
        s_contacts_once = true;
        s_contacts_ms   = now;
        mc_contacts_save(portMAX_DELAY);
    }

    // Identity whose save failed: retry every MC_SAVE_MS
    if (s_id_ok && !s_id_saved && now - s_id_ms >= MC_SAVE_MS) {
        s_id_ms = now;
        s_id_saved = mc_identity_save() == ESP_OK;
    }
}

// Run-loop state
typedef struct {
    TickType_t tx_busy_since; // Tick when s_tx_busy was first seen set
    bool       tx_busy_seen;  // Watchdog armed
    uint32_t   seen_session;  // s_session_gen last acted on
} mc_loop_t;

// One run-loop pass: at most one RX frame, then housekeeping and at most one TX
static void mc_loop_once(mc_loop_t *st)
{
    // Block on the RX queue instead of sleeping: frames are handled as they land
    if (xQueueReceive(s_rx_q, &s_rx_item, pdMS_TO_TICKS(MC_RX_WAIT_MS)) == pdTRUE) {
        mc_process_rx(&s_rx_item);
    }
    int64_t now = mc_now_ms();
    TickType_t tick = xTaskGetTickCount();

    // Session opened or closed: nothing from before goes on air
    if (s_session_gen != st->seen_session) {
        st->seen_session = s_session_gen;
        mc_drop_pending();
        mc_lbt_reset();
    } else if (!s_listening && mc_pending_any()) { // Not listening: drop anything queued since
        mc_drop_pending();
    }

    // Watchdog: If no DIO1 event ever arrives it would stay set forever and gate every future TX with zero logs
    if (s_tx_busy) {
        if (!st->tx_busy_seen) {
            st->tx_busy_seen  = true;
            st->tx_busy_since = tick;
        } else if ((tick - st->tx_busy_since) > pdMS_TO_TICKS(s_tx_watchdog_ms)) {
            xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
            // Re-check under the lock
            if (s_tx_busy) {
                lora_radio_log_health("TX watchdog: TX_DONE never arrived");
                sx126x_clear_device_errors(NULL);
                sx126x_clear_irq_status(NULL, SX126X_IRQ_ALL);
                s_tx_busy = false;
                if (s_listening) {
                    mc_enter_rx(); // Back to listening for the session
                } else {
                    sx126x_set_standby(NULL, SX126X_STANDBY_CFG_RC);
                }
            }
            xSemaphoreGive(s_radio_mtx);
            st->tx_busy_seen = false;
        }
    } else {
        st->tx_busy_seen = false;
    }

    // Config changed the preset / custom channel: move the radio (never mid-TX)
    if (s_retune_pending && !s_tx_busy) {
        mc_retune();
    }

    // Identity: from seeds listen_start drew while the SoftAP had RF on (true TRNG)
    if (!s_id_ok) {
        mc_identity_generate();
    }

    // DM ACK deadlines: retry or give up
    if (s_listening) {
        mc_dm_timeouts(now);
    }
    // Wall clock arrived (portal hint / SNTP): roster ages restored at boot were short
    if (s_clk_rebase && lora_mesh_time_valid()) {
        mc_clock_rebase();
    }
    mc_flush_nvs(now); // Debounced contacts / identity saves

    // Only touch the radio while a portal session is active
    if (s_listening && !s_tx_busy && s_id_ok) {
        mc_tx_produce(now);
        if (mc_tx_service(mc_now_ms())) { // Fresh clock: what was just queued is due
            // A TX may have just started: re-base the watchdog so back-to-back
            // TXs can't inherit the previous TX's timer
            st->tx_busy_seen = false;
        }
    }
}

void lora_meshcore_run(void)
{
    lora_meshcore_init(); // Mutex, queue, config (idempotent)
    mc_identity_boot();   // Verify the stored identity
    mc_lbt_windows();     // For the params on the radio

#ifdef POLYCAST5_DEBUG
    {
        // Boot summary: node, radio, channels, contacts
        char name[MC_NAME_MAX + 1];
        xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
        const lora_region_params_t *rp = lora_region_get_params(s_region);
        mc_name_get_locked(name);
        ESP_LOGI(TAG, "=== MeshCore mode ENABLED (radio idle until portal opens) ===");
        ESP_LOGI(TAG, "Node %s \"%s\"  %s/%s  %u.%06u MHz  SF%u BW%u CR4/%u  path %uB%s%s", s_node_id[0] ? s_node_id : "(none yet)",
                 name, (s_radio.preset >= 0) ? k_presets[s_radio.preset].name : "Custom", rp->name,
                 (unsigned)(s_radio.freq_hz / 1000000u), (unsigned)(s_radio.freq_hz % 1000000u), (unsigned)s_radio.sf,
                 (unsigned)s_radio.bw_hz, (unsigned)s_radio.cr, (unsigned)s_radio.path_hash,
                 s_scope_on ? "  scope " : "", s_radio.scope);
        for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
            if (s_chans[i].used) {
                ESP_LOGI(TAG, "  ch %d %-16s hash 0x%02x  %u-byte key", i, s_chans[i].name, (unsigned)s_chans[i].ch.hash,
                         (unsigned)s_chans[i].ch.key_len);
#ifdef POLYCAST5_DEBUG_PASSWORDS
                ESP_LOG_BUFFER_HEX(TAG, s_chans[i].ch.secret, s_chans[i].ch.key_len);
#endif
            }
        }
        int contacts = 0;
        for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
            contacts += s_contacts[i].used ? 1 : 0;
        }
        ESP_LOGI(TAG, "  %d contact(s), LBT windows %u/%u ms", contacts, (unsigned)s_lbt_preamble_ms,
                 (unsigned)s_lbt_payload_ms);
        xSemaphoreGive(s_cfg_mtx);
    }
#endif

    // Run-loop state, then loop forever
    mc_loop_t loop = { .tx_busy_since = 0, .tx_busy_seen = false, .seen_session = s_session_gen };
    while (1) {
        mc_loop_once(&loop);
    }
}

// ── Portal surface ─────────────────────────────────────────────────────────

size_t lora_meshcore_text_max(uint8_t channel)
{
    if (s_cfg_mtx == NULL) {
        return 0;
    }
    if (channel == LORA_MESH_DM_CHANNEL) {
        return MC_WIRE_MAX_TEXT_LEN; // DM text carries no name prefix
    }
    if (channel >= LORA_MESH_CHANNEL_MAX) {
        return 0;
    }
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    size_t max = s_chans[channel].used ? mc_text_max_locked() : 0; // Budget after "name: "
    xSemaphoreGive(s_cfg_mtx);
    return max;
}

bool lora_meshcore_dm_peer_valid(uint32_t peer_key)
{
    if (s_cfg_mtx == NULL || peer_key == 0) {
        return false;
    }
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    int ci = mc_contact_by_key(peer_key);
    bool ok = ci >= 0 && s_contacts[ci].type == MC_WIRE_ADV_TYPE_CHAT; // Only chat nodes take DMs
    xSemaphoreGive(s_cfg_mtx);
    return ok;
}

// Bounded JSON writer: any overflow poisons the whole document
typedef struct {
    char  *buf;
    size_t cap; // Bytes in buf
    size_t len; // Bytes written, excluding NUL
    bool   ok;  // False after any overflow
} mc_json_t;

// printf-style append; the first overflow stops all further output
static void mc_json_put(mc_json_t *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void mc_json_put(mc_json_t *j, const char *fmt, ...)
{
    if (!j->ok) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->buf + j->len, j->cap - j->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= j->cap - j->len) {
        j->ok = false;
        j->buf[j->len] = '\0'; // Cut back to the last complete write
        return;
    }
    j->len += (size_t)n;
}

// Quoted, escaped JSON string of at most MC_JSON_STR_MAX bytes (6x escape room: never cut).
// cap: size of the buffer holding s (MC_JSON_STR_MAX + 1 for a plain pointer)
static void mc_json_str(mc_json_t *j, const char *s, size_t cap)
{
    char esc[MC_JSON_STR_MAX * 6 + 1];
    if (s == NULL) {
        s = "";
        cap = 1;
    }
    size_t bound = (cap < MC_JSON_STR_MAX + 1) ? cap : MC_JSON_STR_MAX + 1;
    if (strnlen(s, bound) >= bound) {
        j->ok = false; // Unterminated or too long
        return;
    }
    lora_mesh_json_escape(s, esc, sizeof(esc));
    mc_json_put(j, "\"%s\"", esc);
}

// Hz as MHz with trailing zeros trimmed, e.g. 910525000 -> "910.525"
static void mc_fmt_mhz(char *out, size_t cap, uint32_t hz)
{
    int n = snprintf(out, cap, "%u.%06u", (unsigned)(hz / 1000000u), (unsigned)(hz % 1000000u));
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return;
    }
    // Trim trailing zeros, then a bare '.'
    while (out[n - 1] == '0') {
        out[--n] = '\0';
    }
    if (out[n - 1] == '.') {
        out[--n] = '\0';
    }
}

// Modem summary, e.g. "SF7/BW62.5/CR4/5"
static void mc_fmt_modem(char *out, size_t cap, uint8_t sf, uint32_t bw_hz, uint8_t cr)
{
    unsigned khz = (unsigned)(bw_hz / 1000u);
    unsigned frac = (unsigned)((bw_hz % 1000u) / 100u); // 62500 -> 62.5
    int n = (frac != 0) ? snprintf(out, cap, "SF%u/BW%u.%u/CR4/%u", (unsigned)sf, khz, frac, (unsigned)cr)
                        : snprintf(out, cap, "SF%u/BW%u/CR4/%u", (unsigned)sf, khz, (unsigned)cr);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
    }
}

// GET /api/config body (lora_mesh.h). Caller holds s_cfg_mtx
static void mc_config_json_locked(mc_json_t *j)
{
    const lora_region_params_t *rp = lora_region_get_params(s_region);
    const mc_radio_t *r = &s_radio;
    char name[MC_NAME_MAX + 1];
    char mhz[16];
    char modem[32];
    char label[MC_JSON_STR_MAX + 1];
    mc_name_get_locked(name);
    mc_fmt_mhz(mhz, sizeof(mhz), r->freq_hz);
    mc_fmt_modem(modem, sizeof(modem), r->sf, r->bw_hz, r->cr);
    // Radio label: preset, region, MHz, modem (UTF-8 middle dots)
    int n = snprintf(label, sizeof(label), "%s \xC2\xB7 %s \xC2\xB7 %s MHz \xC2\xB7 %s",
                     (r->preset >= 0) ? k_presets[r->preset].name : "Custom", rp->name, mhz, modem);
    if (n < 0 || (size_t)n >= sizeof(label)) {
        label[0] = '\0';
    } else if (r->path_hash > 1) { // Non-default path hashes: pre-1.14 repeaters drop them
        int m = snprintf(label + n, sizeof(label) - (size_t)n, " \xC2\xB7 %u-byte paths", (unsigned)r->path_hash);
        if (m < 0 || (size_t)m >= sizeof(label) - (size_t)n) {
            label[n] = '\0'; // Keep the base label
        }
    }

    // Identity, name and text limits
    mc_json_put(j, "{\"proto\":\"meshcore\",\"node\":");
    mc_json_str(j, s_node_id, sizeof(s_node_id));
    mc_json_put(j, ",\"name\":");
    mc_json_str(j, name, sizeof(name));
    mc_json_put(j, ",\"short\":\"\",\"nameEditable\":true,\"nameMax\":%u,\"region\":", (unsigned)MC_NAME_MAX);
    mc_json_str(j, rp->name, MC_JSON_STR_MAX + 1);
    mc_json_put(j, ",\"regionName\":");
    mc_json_str(j, rp->full_name, MC_JSON_STR_MAX + 1);
    mc_json_put(j, ",\"textMax\":%u,\"dmMax\":%u,\"canAdvert\":true,\"advertFlood\":true",
                (unsigned)mc_text_max_locked(), (unsigned)MC_WIRE_MAX_TEXT_LEN);

    // Radio: config in effect + the presets legal here
    mc_json_put(j, ",\"radio\":{\"label\":");
    mc_json_str(j, label, sizeof(label));
    mc_json_put(j, ",\"preset\":%d,\"presets\":[", (int)r->preset);
    bool first = true;
    for (int p = 0; p < MC_PRESET_COUNT; p++) {
        if (!mc_preset_legal(p, s_region)) {
            continue;
        }
        const mc_preset_t *pp = &k_presets[p];
        char desc[64];
        mc_fmt_mhz(mhz, sizeof(mhz), pp->freq_hz);
        mc_fmt_modem(modem, sizeof(modem), pp->sf, pp->bw_hz, pp->cr);
        n = (pp->path_hash > 1) ? snprintf(desc, sizeof(desc), "%s MHz \xC2\xB7 %s \xC2\xB7 %u-byte path", mhz, modem,
                                           (unsigned)pp->path_hash)
                                : snprintf(desc, sizeof(desc), "%s MHz \xC2\xB7 %s", mhz, modem);
        if (n < 0 || (size_t)n >= sizeof(desc)) {
            desc[0] = '\0';
        }
        mc_json_put(j, "%s{\"id\":%d,\"name\":", first ? "" : ",", p);
        mc_json_str(j, pp->name, MC_JSON_STR_MAX + 1);
        mc_json_put(j, ",\"desc\":");
        mc_json_str(j, desc, sizeof(desc));
        mc_json_put(j, "}");
        first = false;
    }
    // Current radio values, scope, band edges and duty cycle
    mc_json_put(j, "],\"customAllowed\":true,\"freq\":%u,\"bw\":%u,\"sf\":%u,\"cr\":%u,\"pathHash\":%u,\"scope\":",
                (unsigned)r->freq_hz, (unsigned)r->bw_hz, (unsigned)r->sf, (unsigned)r->cr, (unsigned)r->path_hash);
    mc_json_str(j, r->scope, sizeof(r->scope));
    mc_json_put(j, ",\"freqSlot\":0,\"numSlots\":0,\"slot\":0,\"bandLo\":%u,\"bandHi\":%u,\"dutyPct\":%u}",
                (unsigned)rp->band_lo_hz, (unsigned)rp->band_hi_hz, (unsigned)rp->duty_pct);

    // Configured channels; slot 0 (Public) is fixed and primary
    mc_json_put(j, ",\"chanMax\":%d,\"chanNameMax\":%d,\"keyHint\":\"%s\",\"channels\":[",
                LORA_MESH_CHANNEL_MAX, MC_NAME_MAX, MC_KEY_HINT);
    first = true;
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        const mc_chan_t *c = &s_chans[i];
        if (!c->used) {
            continue;
        }
        char key_hex[65]; // Up to 64 hex chars + NUL
        mc_wire_channel_key_hex(&c->ch, key_hex, sizeof(key_hex));
        mc_json_put(j, "%s{\"slot\":%d,\"name\":", first ? "" : ",", i);
        mc_json_str(j, c->name, sizeof(c->name));
        mc_json_put(j, ",\"label\":");
        mc_json_str(j, c->name, sizeof(c->name));
        mc_json_put(j, ",\"key\":\"%s\",\"hash\":%u,\"fixed\":%s,\"primary\":%s}", key_hex, (unsigned)c->ch.hash,
                    (i == 0) ? "true" : "false", (i == 0) ? "true" : "false");
        memset(key_hex, 0, sizeof(key_hex)); // Wipe the key text
        first = false;
    }
    mc_json_put(j, "]}");
}

size_t lora_meshcore_config_json(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    if (s_cfg_mtx == NULL) {
        return 0;
    }

    mc_json_t j = { .buf = buf, .cap = cap, .len = 0, .ok = true };
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    mc_config_json_locked(&j);
    xSemaphoreGive(s_cfg_mtx);

    if (!j.ok) { // Overflow: send nothing rather than cut JSON
        buf[0] = '\0';
        return 0;
    }
    return j.len;
}

// Number member: 0 = absent, 1 = integral and in [min, max], -1 = present but invalid
static int mc_json_num(const cJSON *obj, const char *name, double min, double max, double *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, name);
    if (it == NULL || cJSON_IsNull(it)) {
        return 0;
    }
    if (!cJSON_IsNumber(it)) {
        return -1;
    }
    double v = it->valuedouble;
    if (!(v >= min && v <= max) || v != (double)(int64_t)v) { // In range (NaN fails) and integral
        return -1;
    }
    *out = v;
    return 1;
}

// String member: 0 = absent, 1 = string, -1 = present but not a string
static int mc_json_text(const cJSON *obj, const char *name, const char **out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, name);
    if (it == NULL || cJSON_IsNull(it)) {
        return 0;
    }
    if (!cJSON_IsString(it) || it->valuestring == NULL) {
        return -1;
    }
    *out = it->valuestring;
    return 1;
}

// {"action":"set_name","name":".."}; "" restores the default. Caller holds s_cfg_mtx
static const char *mc_act_set_name(const cJSON *root)
{
    const char *name = NULL;
    if (mc_json_text(root, "name", &name) != 1) {
        return "bad name";
    }
    if (name[0] == '\0') { // Empty: erase, back to the default
        if (mc_nvs_put(MC_NVS_NAME, MC_NVS_OP_ERASE, NULL, 0) != ESP_OK) {
            return "save failed";
        }
        s_name[0] = '\0';
        return NULL;
    }
    if (!mc_name_ok(name, true)) {
        return "bad name";
    }
    if (mc_nvs_put(MC_NVS_NAME, MC_NVS_OP_STR, name, 0) != ESP_OK) {
        return "save failed";
    }
    mc_copy_str(s_name, sizeof(s_name), name);
    return NULL;
}

// {"action":"set_radio","preset":n[,"pathHash":n][,"scope":".."]} or preset -1 with
// freq/bw/sf/cr. Absent pathHash: the preset's (custom: unchanged); absent scope: unchanged.
// Caller holds s_cfg_mtx
static const char *mc_act_set_radio(const cJSON *root)
{
    double v = 0;
    if (mc_json_num(root, "preset", -1, MC_PRESET_COUNT - 1, &v) != 1) {
        return "bad preset";
    }
    int preset = (int)v;
    mc_radio_t r = s_radio; // Starts from the live config (scope kept unless given)
    if (preset >= 0) {
        if (!mc_preset_legal(preset, s_region)) {
            return "bad preset";
        }
        mc_radio_from_preset(preset, &r);
    } else {
        // Custom: freq, bw, sf and cr all required
        double f = 0, bw = 0, sf = 0, cr = 0;
        if (mc_json_num(root, "freq", 1, UINT32_MAX, &f) != 1) {
            return "bad freq";
        }
        if (mc_json_num(root, "bw", 1, UINT32_MAX, &bw) != 1 || !mc_bw_ok((uint32_t)bw)) {
            return "bad bw";
        }
        if (mc_json_num(root, "sf", 5, 12, &sf) != 1) {
            return "bad sf";
        }
        if (mc_json_num(root, "cr", 5, 8, &cr) != 1) {
            return "bad cr";
        }
        r.preset  = -1;
        r.freq_hz = (uint32_t)f;
        r.bw_hz   = (uint32_t)bw;
        r.sf      = (uint8_t)sf;
        r.cr      = (uint8_t)cr;
        if (!mc_band_ok(r.freq_hz, r.bw_hz, s_region)) {
            return "out of band";
        }
    }

    // Optional path hash and scope
    int got = mc_json_num(root, "pathHash", 1, 3, &v);
    if (got < 0) {
        return "bad path hash";
    }
    if (got > 0) {
        r.path_hash = (uint8_t)v;
    }
    const char *scope = NULL;
    got = mc_json_text(root, "scope", &scope);
    if (got < 0 || (got > 0 && !mc_scope_ok(scope))) {
        return "bad scope";
    }
    if (got > 0) {
        mc_copy_str(r.scope, sizeof(r.scope), scope);
    }
    if (!mc_radio_valid(&r, s_region)) {
        return "bad radio";
    }

    // Persist, then make it live; the run loop retunes
    mc_radio_nvs_t blob;
    mc_radio_to_nvs(&r, &blob);
    if (mc_nvs_put(MC_NVS_RADIO, MC_NVS_OP_BLOB, &blob, sizeof(blob)) != ESP_OK) {
        return "save failed";
    }
    mc_radio_set_locked(&r);
    s_retune_pending = true; // Run loop moves the radio
    return NULL;
}

// Wire key result -> portal reason
static const char *mc_key_err(mc_wire_key_result_t res)
{
    switch (res) {
    case MC_WIRE_KEY_OK:
        return NULL;
    case MC_WIRE_KEY_BAD_FORMAT:
        return "bad key";
    case MC_WIRE_KEY_ZERO:
        return "zero key";
    case MC_WIRE_KEY_MISSING:
        return "key required";
    default:
        return "key failed";
    }
}

// Apply "name" / "key" members to channel c (a #name with an empty key is a hashtag channel).
// NULL = OK. Caller holds s_cfg_mtx
static const char *mc_chan_edit(mc_chan_t *c, const cJSON *root, bool adding)
{
    const char *name = NULL;
    const char *key = NULL;
    int has_name = mc_json_text(root, "name", &name);
    int has_key  = mc_json_text(root, "key", &key);
    if (has_name < 0 || (has_name > 0 && !mc_name_ok(name, false)) || (adding && has_name == 0)) {
        return "bad name";
    }
    if (has_key < 0) {
        return "bad key";
    }
    if (has_name > 0) {
        mc_copy_str(c->name, sizeof(c->name), name);
    }
    // Key given, or adding: an empty key needs a #name (hashtag key)
    if (has_key > 0 || adding) {
        mc_wire_channel_t ch;
        const char *err = mc_key_err(mc_wire_channel_from_input(&ch, c->name, (has_key > 0) ? key : ""));
        if (err != NULL) {
            return err;
        }
        c->ch = ch;
        memset(&ch, 0, sizeof(ch)); // Wipe the key copy
    }
    return NULL;
}

// Persist s_chans_new and make it live. Refuses a key another slot already uses. Caller holds s_cfg_mtx
static const char *mc_chans_commit(int edited)
{
    const mc_chan_t *e = &s_chans_new[edited];
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        const mc_chan_t *o = &s_chans_new[i];
        if (i != edited && o->used && o->ch.key_len == e->ch.key_len &&
                memcmp(o->ch.secret, e->ch.secret, sizeof(o->ch.secret)) == 0) {
            return "duplicate key";
        }
    }
    // Persist, then swap in
    mc_chans_to_nvs(s_chans_new, &s_blob.chans);
    esp_err_t err = mc_nvs_put(MC_NVS_CHANS, MC_NVS_OP_BLOB, &s_blob.chans, sizeof(s_blob.chans));
    memset(&s_blob, 0, sizeof(s_blob)); // Wipe keys from the staging buffer
    if (err != ESP_OK) {
        return "save failed";
    }
    memcpy(s_chans, s_chans_new, sizeof(s_chans));
    return NULL;
}

// {"action":"set_channel","slot":n,"name":"..","key":".."}; slot 0 (Public) is fixed. Caller holds s_cfg_mtx
static const char *mc_act_set_channel(const cJSON *root)
{
    double v = 0;
    if (mc_json_num(root, "slot", 0, LORA_MESH_CHANNEL_MAX - 1, &v) != 1) {
        return "bad slot";
    }
    int slot = (int)v;
    if (slot == 0) {
        return "fixed channel";
    }
    if (!s_chans[slot].used) {
        return "no channel";
    }
    memcpy(s_chans_new, s_chans, sizeof(s_chans_new)); // Edit a copy: the live table is untouched on error
    const char *err = mc_chan_edit(&s_chans_new[slot], root, false);
    if (err == NULL) {
        err = mc_chans_commit(slot);
    }
    memset(s_chans_new, 0, sizeof(s_chans_new)); // Wipe the scratch keys
    return err;
}

// {"action":"add_channel","name":"..","key":".."} -> first free slot. Caller holds s_cfg_mtx
static const char *mc_act_add_channel(const cJSON *root, int *slot_out)
{
    // First free slot after Public
    int slot = -1;
    for (int i = 1; i < LORA_MESH_CHANNEL_MAX; i++) {
        if (!s_chans[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return "no free slot";
    }
    memcpy(s_chans_new, s_chans, sizeof(s_chans_new));
    mc_chan_t *c = &s_chans_new[slot];
    memset(c, 0, sizeof(*c));
    const char *err = mc_chan_edit(c, root, true);
    if (err == NULL) {
        c->used = true;
        err = mc_chans_commit(slot);
    }
    memset(s_chans_new, 0, sizeof(s_chans_new));
    if (err == NULL) {
        *slot_out = slot;
    }
    return err;
}

// {"action":"del_channel","slot":n}; Public stays. Caller holds s_cfg_mtx
static const char *mc_act_del_channel(const cJSON *root)
{
    double v = 0;
    if (mc_json_num(root, "slot", 0, LORA_MESH_CHANNEL_MAX - 1, &v) != 1) {
        return "bad slot";
    }
    int slot = (int)v;
    if (slot == 0) {
        return "fixed channel";
    }
    if (!s_chans[slot].used) {
        return "no channel";
    }
    memcpy(s_chans_new, s_chans, sizeof(s_chans_new));
    memset(&s_chans_new[slot], 0, sizeof(s_chans_new[slot]));
    const char *err = mc_chans_commit(slot);
    memset(s_chans_new, 0, sizeof(s_chans_new));
    return err;
}

// {"action":"advert","flood":bool}: zero-hop at most once a minute, flood once per 30 min.
// Caller holds s_cfg_mtx (rate-limit state)
static const char *mc_act_advert(const cJSON *root, char *err_buf, size_t err_cap)
{
    if (!s_listening) {
        return "not listening";
    }
    bool flood = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "flood"));
    int64_t now = mc_now_ms();
    int64_t limit = flood ? MC_ADVERT_FLOOD_MS : MC_ADVERT_ZERO_MS;
    bool have = flood ? s_flood_req_have : s_zero_req_have;
    int64_t last = flood ? s_flood_req_ms : s_zero_req_ms;
    // Rate limited: minutes left, rounded up
    if (have && now - last < limit) {
        unsigned mins = (unsigned)((limit - (now - last) + 59999) / 60000);
        int n = snprintf(err_buf, err_cap, "wait %u min", mins);
        return (n > 0 && (size_t)n < err_cap) ? err_buf : "wait";
    }
    // Accepted: the run loop sends it
    if (flood) {
        s_flood_req_have   = true;
        s_flood_req_ms     = now;
        s_advert_flood_req = true;
    } else {
        s_zero_req_have   = true;
        s_zero_req_ms     = now;
        s_advert_zero_req = true;
    }
    return NULL;
}

bool lora_meshcore_config_apply(const char *json, size_t len, char *resp, size_t resp_cap)
{
    if (resp == NULL || resp_cap == 0) {
        return false;
    }

    const char *err = NULL;
    char err_buf[24]; // Advert wait message
    int slot_out = -1;
    cJSON *root = NULL;

    if (s_cfg_mtx == NULL || json == NULL || len == 0) {
        err = "not ready";
    } else {
        root = cJSON_ParseWithLength(json, len);
        const cJSON *act = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "action") : NULL;
        if (root == NULL || !cJSON_IsObject(root)) {
            err = "bad json";
        } else if (!cJSON_IsString(act) || act->valuestring == NULL) {
            err = "bad action";
        } else {
            // Actions run under the config lock
            xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
            if (strcmp(act->valuestring, "set_name") == 0) {
                err = mc_act_set_name(root);
            } else if (strcmp(act->valuestring, "set_radio") == 0) {
                err = mc_act_set_radio(root);
            } else if (strcmp(act->valuestring, "set_channel") == 0) {
                err = mc_act_set_channel(root);
            } else if (strcmp(act->valuestring, "add_channel") == 0) {
                err = mc_act_add_channel(root, &slot_out);
            } else if (strcmp(act->valuestring, "del_channel") == 0) {
                err = mc_act_del_channel(root);
            } else if (strcmp(act->valuestring, "advert") == 0) {
                err = mc_act_advert(root, err_buf, sizeof(err_buf));
            } else {
                err = "bad action";
            }
            xSemaphoreGive(s_cfg_mtx);
        }
    }
    cJSON_Delete(root);

#ifdef POLYCAST5_DEBUG
    if (err != NULL) {
        ESP_LOGW(TAG, "Config action refused: %s", err);
    }
#endif
    // Reply: the error, the new slot (add_channel) or plain ok
    if (err != NULL) {
        snprintf(resp, resp_cap, "{\"ok\":false,\"err\":\"%s\"}", err);
    } else if (slot_out >= 0) {
        snprintf(resp, resp_cap, "{\"ok\":true,\"slot\":%d}", slot_out);
    } else {
        snprintf(resp, resp_cap, "{\"ok\":true}");
    }
    return err == NULL;
}
