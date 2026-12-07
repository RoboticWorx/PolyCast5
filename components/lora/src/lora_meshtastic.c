// Meshtastic interop layer for PolyCast5.
//
// Speaks the Meshtastic wire protocol directly on the SX1262: continuous RX that
// tries every configured channel, broadcast text on any channel, and NodeInfo
// announces / replies. The modem preset, frequency-slot pin and up to 8 channels
// (slot 0 = PRIMARY) are persisted in NVS and edited from the web portal. Messages,
// the node roster and the portal TX queue live in the shared store (lora_mesh.c);
// framing, keys, hashes and protobufs in lora_meshtastic_wire.c.
//
// Threading:
//   lora_task      lora_meshtastic_run(): sole TX producer, RF retunes, TX watchdog
//   event handler  lora_meshtastic_handle_irq(): RX read, decode, log, roster
//   HTTP task      config_json / config_apply / text_max: config only, never the radio
// s_radio_mtx serialises radio command sequences; s_cfg_mtx guards the config and
// the per-channel keys/hashes derived from it.
//
// On air: [16-byte header][AES-CTR(Data protobuf)], key and header hash per channel.

#include "polycast5_macros.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_mac.h" // esp_read_mac, ESP_MAC_WIFI_STA
#include "nvs.h"

#include "cJSON.h"

#include "sx126x.h"

#include "lora_mesh.h"
#include "lora_meshtastic.h"
#include "lora_meshtastic_wire.h"
#include "lora_pcp.h"   // Region NVS load + region table (band edges, duty cycle)
#include "lora_radio.h" // lora_radio_log_health (TX watchdog diagnostics)

static const char *TAG = "MESH";

// How we advertise ourselves (fixed; short_name <= 4 bytes, Meshtastic convention)
#define MT_LONG_NAME  "PolyCast5"
#define MT_SHORT_NAME "PC5"

// Periodic NodeInfo on the primary: FW default interval (Default.h)
#define MESHTASTIC_NODEINFO_PERIOD_MS (3UL * 60 * 60 * 1000)

// Portal "Announce": at most one per minute
#define MT_ADVERT_MIN_MS 60000

// NodeInfo replies to want_response: one per minute overall, one per requester per 12 h.
// 12 h in ticks directly: pdMS_TO_TICKS multiplies in 32 bits and wraps past ~11.9 h
#define MT_REPLY_MIN_MS     60000UL
#define MT_REPLY_PEER_TICKS ((TickType_t)(12UL * 60 * 60 * configTICK_RATE_HZ))
#define MT_REPLY_PEERS      8

// TX watchdog: margin past a frame's airtime before TX_DONE counts as never coming
#define MT_TX_WATCHDOG_MS 10000

#define MT_LOOP_MS 100 // Run-loop tick

// Persistence (one versioned blob per record; nvs_set_* hits flash immediately)
#define MT_NVS_NS    "mt_cfg"
#define MT_NVS_RADIO "radio"
#define MT_NVS_CHANS "chans"
#define MT_NVS_VER   1

#define MT_JSON_STR_MAX 64 // Longest string mt_json_str() escapes

// Portal key-box help text (config JSON "keyHint")
#define MT_KEY_HINT "Base64 key. AQ== is the default public key. For a private channel use Random key " \
                    "(16 random bytes) or a 32-byte key. Empty = no encryption on the primary, or the " \
                    "primary's key on a secondary. Renaming the primary moves the frequency slot."

// Store and wire limits must agree
_Static_assert(LORA_MESH_TEXT_MAX <= MT_WIRE_TEXT_MAX, "store text cap must fit one Meshtastic Data");
_Static_assert(LORA_MESH_CHAN_NAME_MAX >= MT_WIRE_CHAN_NAME_MAX, "store channel name too short");

// NVS "radio" blob
typedef struct __attribute__((packed)) {
    uint8_t  ver;      // MT_NVS_VER
    uint8_t  preset;   // mt_wire_preset_t
    uint16_t slot_pin; // 1-based frequency slot, 0 = from the primary name
} mt_radio_nvs_t;

// One channel slot (slot 0 = PRIMARY, always used)
typedef struct __attribute__((packed)) {
    uint8_t used; // 0 = free, 1 = configured
    uint8_t psk_len; // 0..32, expanded per Channels::getKey on use
    char    name[MT_WIRE_CHAN_NAME_MAX + 1]; // NUL-terminated; "" = preset display name
    uint8_t psk[MT_WIRE_PSK_MAX]; // First psk_len bytes valid
} mt_chan_nvs_t;

// NVS "chans" blob
typedef struct __attribute__((packed)) {
    uint8_t       ver; // MT_NVS_VER
    mt_chan_nvs_t ch[LORA_MESH_CHANNEL_MAX];
} mt_chans_nvs_t;

// Pin the stored layouts: a blob of another size loads as defaults
_Static_assert(sizeof(mt_radio_nvs_t) == 4, "mt_cfg/radio blob layout");
_Static_assert(sizeof(mt_chans_nvs_t) == 1 + LORA_MESH_CHANNEL_MAX * 46, "mt_cfg/chans blob layout");

// Per-channel state derived from the config
typedef struct {
    bool          used;  // Configured and its key expanded
    uint8_t       hash;  // PacketHeader.channel
    mt_wire_key_t key;   // Effective key (secondary borrow applied)
    char          label[MT_WIRE_CHAN_NAME_MAX + 1]; // Effective name (preset name when unnamed)
} mt_chan_rt_t;

// ── State ──────────────────────────────────────────────────────────────────

static uint32_t s_node_num = 0; // From the MAC (lora_meshtastic_init)
static char     s_node_id[LORA_MESH_ID_MAX + 1] = "!00000000"; // "!%08x"

// Config + derived state (s_cfg_mtx). Written by the HTTP task, read by every task
static SemaphoreHandle_t s_cfg_mtx = NULL;
static bool              s_cfg_loaded = false; // NVS config read once
static lora_region_t     s_region = LORA_REGION_DEFAULT; // Set by the first mt_cfg_init()
static mt_wire_preset_t  s_preset = MT_WIRE_PRESET_DEFAULT; // Modem preset
static uint16_t          s_slot_pin = 0; // 1-based frequency-slot pin, 0 = automatic
static mt_wire_rf_t      s_rf; // Resolved slot / frequency of the primary
static sx126x_mod_params_lora_t s_mod; // Wanted modem params
static uint32_t          s_freq_hz = 0; // Wanted RF frequency
POLYCAST5_USE_PSRAM_BSS static mt_chans_nvs_t s_chans; // Channel table as loaded / last saved
POLYCAST5_USE_PSRAM_BSS static mt_chans_nvs_t s_chans_new; // Edit scratch, under s_cfg_mtx
POLYCAST5_USE_PSRAM_BSS static mt_chan_rt_t   s_rt[LORA_MESH_CHANNEL_MAX]; // Derived key / hash / label per slot

static volatile bool     s_retune_pending = false; // Set by config changes, applied by the run loop
static volatile uint32_t s_cfg_gen = 0;            // Bumped on every channel change

// Serializes multi-command radio state transitions so the higher-priority event task can't reconfigure mid-TX-build
static SemaphoreHandle_t s_radio_mtx = NULL;

// Set while a TX is on air so we don't start a second one (half-duplex radio)
static volatile bool s_tx_busy = false;

// True only while the mesh portal page is open
// Continuous RX (the radio's main current draw) and all TX are gated on this
static volatile bool s_listening = false;

// Modem params / frequency actually on the radio (lora_task only: bring-up, retune, airtime)
static sx126x_mod_params_lora_t s_mod_active;
static uint32_t                 s_freq_active = 0;
static uint32_t                 s_tx_watchdog_ms = MT_TX_WATCHDOG_MS; // Airtime + margin of the latest TX

// Run-loop TX requests
static volatile bool       s_announce_pending = false; // Primary NodeInfo at session start
static volatile bool       s_advert_pending = false;   // Primary NodeInfo asked for by the portal
static volatile uint32_t   s_session_gen = 0;          // Bumped by listen_start
static volatile bool       s_have_announced = false;   // s_last_announce_tick is valid
static volatile TickType_t s_last_announce_tick = 0;   // Last primary NodeInfo put on air

// NodeInfo reply requested by the RX path for the run loop
typedef struct {
    bool     pending;    // A reply is queued
    uint8_t  slot;       // Channel the request arrived on
    uint32_t to;         // Requester
    uint32_t request_id; // Request packet id
} mt_reply_t;
static portMUX_TYPE s_reply_mux = portMUX_INITIALIZER_UNLOCKED; // Guards s_reply across tasks
static mt_reply_t   s_reply;

// RX event task only
POLYCAST5_USE_PSRAM_BSS static mt_chan_rt_t s_rx_rt[LORA_MESH_CHANNEL_MAX]; // Config snapshot per frame
POLYCAST5_USE_PSRAM_BSS static uint8_t s_rx_scratch[2][MT_WIRE_DATA_MAX];   // First decode / later tries
// Recent text (sender, id) pairs for relay dedup
POLYCAST5_USE_PSRAM_BSS static struct {
    uint32_t from, id;
} s_seen_ids[LORA_MESH_MSG_LOG_CAP];
static uint8_t s_seen_pos = 0; // Next s_seen_ids entry to overwrite
// Last NodeInfo reply per requester (12 h throttle)
POLYCAST5_USE_PSRAM_BSS static struct {
    uint32_t   node; // Requester node number (0 = free)
    TickType_t at; // Tick of the last reply to this node
} s_reply_peers[MT_REPLY_PEERS];
static bool       s_reply_any = false; // s_reply_last is valid
static TickType_t s_reply_last = 0;    // Tick of the last queued reply (1/min throttle)

// Run loop only: TX frame (internal RAM, SPI source)
static uint8_t s_tx_frame[MT_WIRE_FRAME_MAX];

// ── Small helpers ──────────────────────────────────────────────────────────

// Copy a string into dst[cap] (truncating; callers pass strings that fit)
static void mt_copy_str(char *dst, size_t cap, const char *src)
{
    size_t n = (src != NULL) ? strnlen(src, cap - 1) : 0;
    if (n > 0) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

// SX126x modem params of a preset (LDRO by the RadioLib rule)
static void mt_mod_from_preset(const mt_wire_preset_info_t *pi, sx126x_mod_params_lora_t *mod)
{
    mod->sf = (sx126x_lora_sf_t)pi->sf;
    if (!lora_mesh_bw_to_sx126x(pi->bw_hz, &mod->bw)) {
        mod->bw = SX126X_LORA_BW_250; // Only never-legal presets (TINY) land here
    }
    mod->cr   = (sx126x_lora_cr_t)(pi->cr - 4); // Denominator 5..8 -> SX126X_LORA_CR_4_5..4_8
    mod->ldro = lora_mesh_ldro(pi->sf, pi->bw_hz);
}

// True if two modem param sets are identical
static bool mt_mod_equal(const sx126x_mod_params_lora_t *a, const sx126x_mod_params_lora_t *b)
{
    return a->sf == b->sf && a->bw == b->bw && a->cr == b->cr && a->ldro == b->ldro;
}

// Packet params for a frame of len bytes (RX uses the 255-byte maximum)
static sx126x_pkt_params_lora_t mt_pkt_params(uint8_t len)
{
    sx126x_pkt_params_lora_t pkt = {
        .preamble_len_in_symb = MESHTASTIC_PREAMBLE_SYMB,
        .header_type          = SX126X_LORA_PKT_EXPLICIT, // Explicit header
        .pld_len_in_bytes     = len,
        .crc_is_on            = true, // Payload CRC on
        .invert_iq_is_on      = false, // Standard IQ
    };
    return pkt;
}

// ── Config (s_cfg_mtx) ─────────────────────────────────────────────────────

// Factory channel table: unnamed PRIMARY with the default key (AQ==)
static void mt_chans_default(mt_chans_nvs_t *c)
{
    memset(c, 0, sizeof(*c));
    c->ver = MT_NVS_VER;
    c->ch[0].used    = 1;
    c->ch[0].psk_len = 1;
    c->ch[0].psk[0]  = MT_WIRE_PSK_DEFAULT; // 0x01 = default key
}

// True if a stored entry can be used as is
static bool mt_chan_entry_valid(const mt_chan_nvs_t *e)
{
    return e->used <= 1 && e->psk_len <= MT_WIRE_PSK_MAX &&
           memchr(e->name, '\0', sizeof(e->name)) != NULL && mt_wire_channel_name_valid(e->name);
}

// Recompute radio + per-channel state from s_preset / s_slot_pin / s_chans. Caller holds s_cfg_mtx
static void mt_recompute(void)
{
    const lora_region_params_t *rp = lora_region_get_params(s_region);

    // Radio first: a fallback preset changes the unnamed channels' hashes
    if (!mt_wire_preset_legal(s_preset, s_region) ||
            !mt_wire_rf_resolve(s_preset, rp->band_lo_hz, rp->band_hi_hz, s_chans.ch[0].name,
                                s_slot_pin, &s_rf)) {
        s_preset = MT_WIRE_PRESET_DEFAULT; // Region default (LongFast in every region)
        if (!mt_wire_rf_resolve(s_preset, rp->band_lo_hz, rp->band_hi_hz, s_chans.ch[0].name,
                                s_slot_pin, &s_rf)) {
            // Default doesn't resolve either: region mesh frequency, no slots
            memset(&s_rf, 0, sizeof(s_rf));
            s_rf.freq_hz = rp->mesh_freq_hz;
        }
    }
    if (s_slot_pin > s_rf.num_slots) {
        s_slot_pin = 0; // FW clamps an out-of-range pin back to automatic
    }
    // Wanted radio state (applied at bring-up or by mt_retune())
    mt_mod_from_preset(mt_wire_preset_info(s_preset), &s_mod);
    s_freq_hz = s_rf.freq_hz;

    // Channels: primary first so an empty-PSK secondary can borrow its key
    mt_wire_key_t primary_key;
    memset(&primary_key, 0, sizeof(primary_key));
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        const mt_chan_nvs_t *e = &s_chans.ch[i];
        mt_chan_rt_t *r = &s_rt[i];
        memset(r, 0, sizeof(*r)); // Skipped slots stay unused
        if (!e->used || !mt_wire_psk_expand(e->psk, e->psk_len, i == 0, &primary_key, &r->key)) {
            continue;
        }
        if (i == 0) {
            primary_key = r->key; // Lent to secondaries with no PSK
        }
        r->used = true;
        r->hash = mt_wire_channel_hash(e->name, s_preset, &r->key);
        mt_copy_str(r->label, sizeof(r->label), mt_wire_effective_name(e->name, s_preset));
    }
    memset(&primary_key, 0, sizeof(primary_key)); // Wipe the key copy
}

// Load preset, pin and channels from NVS; anything unreadable becomes the default. Caller holds s_cfg_mtx
static void mt_cfg_load_nvs(void)
{
    mt_radio_nvs_t radio;
    memset(&radio, 0, sizeof(radio));
    bool radio_ok = false;
    bool chans_ok = false;

    // A missing blob, size or version mismatch counts as unreadable
    nvs_handle_t h;
    if (nvs_open(MT_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(radio);
        radio_ok = nvs_get_blob(h, MT_NVS_RADIO, &radio, &sz) == ESP_OK &&
                   sz == sizeof(radio) && radio.ver == MT_NVS_VER;
        sz = sizeof(s_chans);
        chans_ok = nvs_get_blob(h, MT_NVS_CHANS, &s_chans, &sz) == ESP_OK &&
                   sz == sizeof(s_chans) && s_chans.ver == MT_NVS_VER;
        nvs_close(h);
    }

    // Default preset when unreadable or unknown; automatic slot when unreadable
    s_preset   = (radio_ok && radio.preset < MT_WIRE_PRESET_COUNT) ? (mt_wire_preset_t)radio.preset
                                                                  : MT_WIRE_PRESET_DEFAULT;
    s_slot_pin = radio_ok ? radio.slot_pin : 0;

    if (!chans_ok) { // Factory channel table
        mt_chans_default(&s_chans);
    }
    // A bad entry is dropped (a bad primary reverts to the factory primary)
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        mt_chan_nvs_t *e = &s_chans.ch[i];
        if (!mt_chan_entry_valid(e) || (i == 0 && !e->used)) {
            memset(e, 0, sizeof(*e));
            if (i == 0) {
                e->used    = 1;
                e->psk_len = 1;
                e->psk[0]  = MT_WIRE_PSK_DEFAULT;
            }
        }
    }

    mt_recompute(); // Derive radio + channel state
}

// Create the config mutex and load the config once. Idempotent; lora_task only
static void mt_cfg_init(lora_region_t region)
{
    if (s_cfg_mtx == NULL) {
        s_cfg_mtx = xSemaphoreCreateMutex();
    }
    configASSERT(s_cfg_mtx);

    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    if (!s_cfg_loaded) { // Later calls keep the live config
        s_region = ((unsigned)region < LORA_REGION_COUNT) ? region : LORA_REGION_DEFAULT; // Out-of-range region -> default
        mt_cfg_load_nvs();
        s_cfg_loaded = true;
    }
    xSemaphoreGive(s_cfg_mtx);
}

// Write one blob to the mt_cfg namespace
static esp_err_t mt_nvs_save(const char *key, const void *blob, size_t len)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(MT_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, key, blob, len);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
#ifdef POLYCAST5_DEBUG
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mt_cfg/%s save failed: %s", key, esp_err_to_name(err));
    }
#endif
    return err;
}

// Copy channel slot's key, hash and label. False if the slot is not configured
static bool mt_chan_get(uint8_t slot, mt_wire_key_t *key, uint8_t *hash, char *label, size_t label_cap)
{
    if (slot >= LORA_MESH_CHANNEL_MAX || s_cfg_mtx == NULL) { // Bad slot or config not loaded
        return false;
    }
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    const mt_chan_rt_t *r = &s_rt[slot];
    bool used = r->used;
    if (used) {
        if (key != NULL) {
            *key = r->key;
        }
        if (hash != NULL) {
            *hash = r->hash;
        }
        if (label != NULL) {
            mt_copy_str(label, label_cap, r->label);
        }
    }
    xSemaphoreGive(s_cfg_mtx);
    return used;
}

// ── Radio ──────────────────────────────────────────────────────────────────

void lora_meshtastic_get_radio_params(sx126x_mod_params_lora_t *mod,
                                      sx126x_pkt_params_lora_t *pkt,
                                      uint32_t *freq_hz, uint8_t *sync_word,
                                      lora_region_t region)
{
    // Runs before lora_meshtastic_init(): load the persisted config here
    mt_cfg_init(region);

    // Wanted modem params + frequency from the loaded config
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    *mod     = s_mod;
    *freq_hz = s_freq_hz;
    xSemaphoreGive(s_cfg_mtx);

    *pkt       = mt_pkt_params(MT_WIRE_FRAME_MAX); // RX max; real length set per TX
    *sync_word = MESHTASTIC_SYNC_WORD;             // 0x2B -> reg 0x24B4

    // lora_task applies exactly these at bring-up
    s_mod_active  = *mod;
    s_freq_active = *freq_hz;
}

// Put the radio into continuous RX (keeps listening after each packet).
// Caller MUST hold s_radio_mtx (it mutates radio mode vs the TX sequence).
static void mt_enter_rx(void)
{
    // Restore the full RX payload length first
    sx126x_pkt_params_lora_t pkt = mt_pkt_params(MT_WIRE_FRAME_MAX);
    if (sx126x_set_lora_pkt_params(NULL, &pkt) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "RX: set pkt params failed");
    }

    sx126x_status_t status = sx126x_set_rx_with_timeout_in_rtc_step(NULL, SX126X_RX_CONTINUOUS);
    if (status != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "Failed to enter continuous RX");
    }
}

// Apply a pending preset / channel / pin change to the radio. Run loop only, never mid-TX
static void mt_retune(void)
{
    sx126x_mod_params_lora_t mod;
    uint32_t freq;
    // Take the wanted state and clear the request
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    s_retune_pending = false;
    mod  = s_mod;
    freq = s_freq_hz;
    xSemaphoreGive(s_cfg_mtx);

    if (freq == s_freq_active && mt_mod_equal(&mod, &s_mod_active)) {
        return; // Config change that does not move the radio
    }

    // Never retune while a TX is on air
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

    // Frequency + modem params; a failure is logged, not retried
    bool ok = sx126x_set_rf_freq(NULL, freq) == SX126X_STATUS_OK;
    ok = (sx126x_set_lora_mod_params(NULL, &mod) == SX126X_STATUS_OK) && ok;
    if (!ok) {
        ESP_LOGE(TAG, "Retune failed");
    }
    // Image calibration stays the region's band: every legal slot lies inside it
    if (s_listening) { // Session open: back to continuous RX
        mt_enter_rx();
    } else { // No session: stay in standby with the RX packet params restored
        sx126x_pkt_params_lora_t pkt = mt_pkt_params(MT_WIRE_FRAME_MAX);
        sx126x_set_lora_pkt_params(NULL, &pkt);
    }
    s_mod_active  = mod; // Recorded as applied (TX airtime uses these)
    s_freq_active = freq;
    xSemaphoreGive(s_radio_mtx);

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "Retuned: %u Hz SF%u BW#%u CR4/%u LDRO %u", (unsigned)freq, (unsigned)mod.sf,
             (unsigned)mod.bw, (unsigned)mod.cr + 4u, (unsigned)mod.ldro);
#endif
}

// TX outcome of the internal send helpers
typedef enum {
    MT_TX_OK = 0, // Radio TX started
    MT_TX_FAIL,   // Session closed, no channel, duty cycle or radio error; this attempt is final
    MT_TX_DEFER,  // A received packet is still in the radio buffer; retry shortly
} mt_tx_status_t;

// Set Meshtastic packet params with the real length, then write + transmit.
// IRQ task can't re-arm RX between steps.
static mt_tx_status_t mt_radio_tx(const uint8_t *data, uint8_t len)
{
    sx126x_pkt_params_lora_t pkt = mt_pkt_params(len); // Real frame length

    bool ok = true;
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);

    // Nothing transmits after the session closed
    if (!s_listening) {
        xSemaphoreGive(s_radio_mtx);
        return MT_TX_FAIL;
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
        return MT_TX_DEFER;
    }

    // Not deferring: any RX flag still latched is a CRC/header-error frame the event task will drop
    // Clear it so DIO1 is low entering TX - else TX_DONE rides an already-high DIO1, raises no rising edge, and s_tx_busy sticks
    sx126x_clear_irq_status(NULL, SX126X_IRQ_RX_DONE | SX126X_IRQ_CRC_ERROR | SX126X_IRQ_HEADER_ERROR);

    // Real length, frame into the buffer at offset 0, then TX
    if (sx126x_set_lora_pkt_params(NULL, &pkt) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "TX: set pkt params failed");
        ok = false;
    }
    if (ok && sx126x_write_buffer(NULL, 0, data, len) != SX126X_STATUS_OK) {
        ESP_LOGE(TAG, "TX: write buffer failed");
        ok = false;
    }
    if (ok) {
        s_tx_busy = true; // Set before set_tx so a preempting IRQ sees it
        if (sx126x_set_tx(NULL, SX126X_MAX_TIMEOUT_IN_MS) != SX126X_STATUS_OK) { // Radio's own TX timeout at its maximum
            s_tx_busy = false;
            ESP_LOGE(TAG, "TX: set_tx failed");
            ok = false;
        }
    }
    if (!ok) {
        // We left continuous RX for standby above and no TX IRQ will ever come
        // to re-arm it, so restore RX here or the node goes deaf
        mt_enter_rx();
    }
    xSemaphoreGive(s_radio_mtx);
    return ok ? MT_TX_OK : MT_TX_FAIL;
}

// Frame Data d for channel slot (header hash + key of that channel) and transmit.
// *out_id gets the packet id used (0 if none was assigned)
static mt_tx_status_t mt_send(uint8_t slot, uint32_t to, const mt_wire_data_t *d, uint32_t *out_id)
{
    if (out_id != NULL) {
        *out_id = 0;
    }
    // Previous TX still on air
    if (s_tx_busy) {
        ESP_LOGW(TAG, "TX still busy, dropping packet (port %u)", (unsigned)d->portnum);
        return MT_TX_FAIL;
    }

    // Channel's key and header hash
    mt_wire_key_t key;
    uint8_t hash = 0;
    if (!mt_chan_get(slot, &key, &hash, NULL, 0)) {
        ESP_LOGW(TAG, "TX: channel %u not configured", (unsigned)slot);
        return MT_TX_FAIL;
    }

    // Encode straight into the frame body, then encrypt in place
    size_t data_len = mt_wire_data_encode(d, s_tx_frame + MT_WIRE_HEADER_LEN,
                                          sizeof(s_tx_frame) - MT_WIRE_HEADER_LEN);
    uint32_t id = mt_wire_packet_id(); // Fresh per transmission (dedup keys on it)
    mt_wire_header_t hdr;
    mt_wire_header_originate(&hdr, to, s_node_num, id, hash); // hop_limit = hop_start = 3
    size_t len = (data_len == 0) ? 0 : mt_wire_frame_build(&hdr, &key, s_tx_frame + MT_WIRE_HEADER_LEN,
                                                           data_len, s_tx_frame, sizeof(s_tx_frame));
    memset(&key, 0, sizeof(key)); // Wipe the key copy
    if (len == 0) {
        ESP_LOGE(TAG, "TX: frame build failed (port %u)", (unsigned)d->portnum);
        return MT_TX_FAIL;
    }
    if (out_id != NULL) {
        *out_id = id;
    }

    // Duty cycle: airtime with the real length and the modem params on the radio
    sx126x_pkt_params_lora_t pkt = mt_pkt_params((uint8_t)len);
    uint32_t toa = sx126x_get_lora_time_on_air_in_ms(&pkt, &s_mod_active);
    if (!lora_mesh_airtime_ok(toa)) {
        ESP_LOGW(TAG, "TX refused: duty cycle (%u ms)", (unsigned)toa);
        return MT_TX_FAIL;
    }

    mt_tx_status_t st = mt_radio_tx(s_tx_frame, (uint8_t)len);
    if (st == MT_TX_OK) { // Charge airtime only for a TX that started
        lora_mesh_airtime_used(toa);
        s_tx_watchdog_ms = toa + MT_TX_WATCHDOG_MS; // Slow presets run past 10 s on air
    }
    return st;
}

// Broadcast queued user text on its channel; logs the outbound copy unless DEFER
static mt_tx_status_t mt_send_text(const lora_mesh_tx_item_t *item)
{
    size_t len = strnlen(item->text, sizeof(item->text) - 1);
    // Data on the text port; payload = the queued text
    mt_wire_data_t d;
    memset(&d, 0, sizeof(d));
    d.portnum     = MT_WIRE_PORT_TEXT;
    d.payload     = (const uint8_t *)item->text;
    d.payload_len = (uint16_t)len;

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "TX text -> ch %u: \"%s\"", (unsigned)item->channel, item->text);
#endif
    uint32_t id = 0;
    mt_tx_status_t st = mt_send(item->channel, MT_WIRE_BROADCAST, &d, &id); // Broadcast on the item's channel
    if (st != MT_TX_DEFER) {
        // Echo our own message into the log so the portal shows what the user sent,
        // flagged as failed when the radio never actually put it on air
        char label[MT_WIRE_CHAN_NAME_MAX + 1] = "";
        mt_chan_get(item->channel, NULL, NULL, label, sizeof(label)); // Stays "" if the channel is gone
        lora_mesh_log_append(true, 0, NULL, item->channel, label, 0, 0, 0,
                             (const uint8_t *)item->text, len, id, st != MT_TX_OK);
    }
    return st;
}

// Our User on channel slot: broadcast announce, or a reply to request_id
static mt_tx_status_t mt_send_nodeinfo(uint8_t slot, uint32_t to, uint32_t request_id)
{
    // id/long_name/short_name, role CLIENT_MUTE, is_unmessagable (no PKI). is_licensed is omitted,
    // so ham-licensed receivers drop it by design (is_licensed mismatch)
    uint8_t user[64];
    size_t user_len = mt_wire_user_encode(s_node_id, MT_LONG_NAME, MT_SHORT_NAME, user, sizeof(user));
    if (user_len == 0) {
        return MT_TX_FAIL;
    }

    // NodeInfo Data (request_id 0 = announce, not encoded)
    mt_wire_data_t d;
    memset(&d, 0, sizeof(d));
    d.portnum     = MT_WIRE_PORT_NODEINFO;
    d.payload     = user;
    d.payload_len = (uint16_t)user_len;
    d.request_id  = request_id;

#ifdef POLYCAST5_DEBUG
    if (to == MT_WIRE_BROADCAST) {
        ESP_LOGI(TAG, "TX nodeinfo -> ch %u: %s (%s / %s)", (unsigned)slot, s_node_id, MT_LONG_NAME, MT_SHORT_NAME);
    } else {
        ESP_LOGI(TAG, "TX nodeinfo reply -> !%08x ch %u (request 0x%08x)", (unsigned)to, (unsigned)slot,
                 (unsigned)request_id);
    }
#endif
    return mt_send(slot, to, &d, NULL);
}

// ── RX decode ──────────────────────────────────────────────────────────────

// Track (sender, id) pairs we've already stored so mesh relays of the same message don't appear twice in the portal.
// RX event task only, so no lock needed.
// Returns true if this pair was already seen (and thus should be dropped).
static bool mt_rx_is_duplicate(uint32_t from, uint32_t id)
{
    for (uint8_t i = 0; i < LORA_MESH_MSG_LOG_CAP; i++) {
        if (s_seen_ids[i].id == id && s_seen_ids[i].from == from) {
            return true;
        }
    }
    // New pair: overwrite the oldest entry
    s_seen_ids[s_seen_pos].from = from;
    s_seen_ids[s_seen_pos].id   = id;
    s_seen_pos = (uint8_t)((s_seen_pos + 1) % LORA_MESH_MSG_LOG_CAP);
    return false;
}

// Queue a NodeInfo reply for the run loop, within the reply throttles. RX event task only
static void mt_reply_request(uint32_t to, uint32_t request_id, uint8_t slot)
{
    taskENTER_CRITICAL(&s_reply_mux);
    bool busy = s_reply.pending;
    taskEXIT_CRITICAL(&s_reply_mux);
    if (busy) {
        return; // One reply in flight; this requester is not charged a throttle window
    }

    // Global throttle: one reply per MT_REPLY_MIN_MS
    TickType_t now = xTaskGetTickCount();
    if (s_reply_any && (now - s_reply_last) < pdMS_TO_TICKS(MT_REPLY_MIN_MS)) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   NodeInfo reply to !%08x throttled (1/min)", (unsigned)to);
#endif
        return;
    }

    // Find the requester's entry, else a slot to reuse
    int idx = -1;
    int victim = 0;
    for (int i = 0; i < MT_REPLY_PEERS; i++) {
        if (s_reply_peers[i].node == to) {
            idx = i;
            break;
        }
        // Free entry, else the one replied to longest ago (elapsed ticks: wrap-safe)
        if (s_reply_peers[victim].node != 0 &&
                (s_reply_peers[i].node == 0 ||
                 (TickType_t)(now - s_reply_peers[i].at) > (TickType_t)(now - s_reply_peers[victim].at))) {
            victim = i;
        }
    }
    // Per-requester throttle: one reply per 12 h
    if (idx >= 0 && (TickType_t)(now - s_reply_peers[idx].at) < MT_REPLY_PEER_TICKS) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   NodeInfo reply to !%08x throttled (12 h)", (unsigned)to);
#endif
        return;
    }
    if (idx < 0) { // New requester takes the victim slot
        idx = victim;
    }
    // Charge both throttles, then hand the reply to the run loop
    s_reply_peers[idx].node = to;
    s_reply_peers[idx].at   = now;
    s_reply_any  = true;
    s_reply_last = now;

    taskENTER_CRITICAL(&s_reply_mux);
    s_reply.pending    = true;
    s_reply.slot       = slot;
    s_reply.to         = to;
    s_reply.request_id = request_id;
    taskEXIT_CRITICAL(&s_reply_mux);
}

// NODEINFO_APP: names into the roster (also from overheard unicasts, as FW does),
// and answer want_response addressed to us (broadcast or our node number)
static void mt_rx_nodeinfo(const mt_wire_header_t *hdr, const mt_wire_data_t *d, uint8_t slot)
{
    mt_wire_user_t u;
    if (!mt_wire_user_decode(d->payload, d->payload_len, &u)) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGW(TAG, "   NodeInfo: malformed User (%u bytes)", (unsigned)d->payload_len);
#endif
        return;
    }
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "   NodeInfo: id=%s long=\"%s\" short=\"%s\"%s", u.id, u.long_name, u.short_name,
             d->want_response ? " (wants reply)" : "");
#endif
    // Empty names don't overwrite known ones
    lora_mesh_node_set_names(hdr->from, (u.long_name[0] != '\0') ? u.long_name : NULL,
                             (u.short_name[0] != '\0') ? u.short_name : NULL);

    // Replies only while a session is open
    if (d->want_response && s_listening &&
            (hdr->to == MT_WIRE_BROADCAST || hdr->to == s_node_num)) {
        mt_reply_request(hdr->from, hdr->id, slot);
    }
}

// Decode a Position payload and print lat / lon / alt (no floating point).
static void mt_rx_position(const mt_wire_data_t *d)
{
#ifdef POLYCAST5_DEBUG
    mt_wire_position_t pos;
    if (!mt_wire_position_decode(d->payload, d->payload_len, &pos)) {
        ESP_LOGI(TAG, "   Position: malformed (%u bytes)", (unsigned)d->payload_len);
        return;
    }
    if (pos.has_lat || pos.has_lon) {
        // Print scaled integer degrees (x1e7) as D.DDDDDDD without float printf.
        // Take magnitudes in uint32 (0u - x is well-defined and handles INT32_MIN,
        // which abs() would hit as undefined behavior on hostile input).
        uint32_t lat_mag = (pos.lat_i < 0) ? (0u - (uint32_t)pos.lat_i) : (uint32_t)pos.lat_i;
        uint32_t lon_mag = (pos.lon_i < 0) ? (0u - (uint32_t)pos.lon_i) : (uint32_t)pos.lon_i;
        ESP_LOGI(TAG, "   Position: lat=%s%u.%07u lon=%s%u.%07u alt=%dm time=%u",
                 (pos.lat_i < 0) ? "-" : "", (unsigned)(lat_mag / 10000000u), (unsigned)(lat_mag % 10000000u),
                 (pos.lon_i < 0) ? "-" : "", (unsigned)(lon_mag / 10000000u), (unsigned)(lon_mag % 10000000u),
                 (int)pos.alt_m, (unsigned)pos.time);
    } else {
        ESP_LOGI(TAG, "   Position: (no fix) alt=%dm time=%u", (int)pos.alt_m, (unsigned)pos.time);
    }
#else
    (void)d;
#endif
}

// One received frame: roster, then try every channel whose hash matches (FW order),
// then dispatch the winning decode. RX event task only
static void mt_process_rx(const uint8_t *frame, size_t len, int8_t rssi, int8_t snr)
{
    mt_wire_header_t hdr;
    if (!mt_wire_header_unpack(frame, len, &hdr)) {
        if (len < MT_WIRE_HEADER_LEN) { // Short frame; from == 0 is dropped silently
            ESP_LOGW(TAG, "RX frame too short (%u bytes)", (unsigned)len);
        }
        return; // FW also ignores from == 0
    }
    uint8_t hops = mt_wire_hops_taken(hdr.flags); // hop_start - hop_limit

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "RX !%08x -> %s id=0x%08x ch=0x%02x hops=%u/%u rssi=%d snr=%d len=%u%s",
             (unsigned)hdr.from, (hdr.to == MT_WIRE_BROADCAST) ? "ALL" : "node",
             (unsigned)hdr.id, (unsigned)hdr.channel, (unsigned)(hdr.flags & MT_WIRE_FLAG_HOP_LIMIT_MASK),
             (unsigned)(hdr.flags >> MT_WIRE_FLAG_HOP_START_SHIFT), rssi, snr, (unsigned)len,
             (hdr.from == s_node_num) ? " (self)" : "");
#endif

    if (hdr.from == s_node_num) {
        // Our own packet relayed back by a neighbour: count the repeat (no-op unless it is a logged text)
        lora_mesh_log_mark_heard(hdr.id);
        return;
    }

    // Roster every node we hear (any channel) with its signal/hops/last-heard; NodeInfo below fills in names
    char id_str[LORA_MESH_ID_MAX + 1];
    snprintf(id_str, sizeof(id_str), "!%08x", (unsigned)hdr.from);
    lora_mesh_node_seen(hdr.from, id_str, rssi, snr, hops);

    if (s_cfg_mtx == NULL) { // Config not loaded: no keys to try
        return;
    }
    // Snapshot the channel table; decrypts run without the config lock
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    memcpy(s_rx_rt, s_rt, sizeof(s_rx_rt));
    xSemaphoreGive(s_cfg_mtx);

    // First decode wins, except that a TEXT payload that is not valid UTF-8 yields to a
    // later channel whose TEXT decode is (1-byte hashes collide)
    int matched = 0; // Channels whose hash matched
    int first = -1; // First channel that decoded
    int win = -1; // Channel whose decode is used
    mt_wire_data_t d_first;
    mt_wire_data_t d_win;
    mt_wire_data_t d;
    memset(&d_first, 0, sizeof(d_first));
    memset(&d_win, 0, sizeof(d_win));
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        if (!s_rx_rt[i].used || s_rx_rt[i].hash != hdr.channel) { // Only slots with a matching hash
            continue;
        }
        matched++;
        uint8_t *scratch = s_rx_scratch[(first < 0) ? 0 : 1]; // Later tries keep the first decode's payload intact
        if (!mt_wire_frame_open(frame, len, &s_rx_rt[i].key, scratch, sizeof(s_rx_scratch[0]), &d)) {
            continue;
        }
        bool text_ok = d.portnum == MT_WIRE_PORT_TEXT && mt_wire_utf8_valid(d.payload, d.payload_len);
        if (first < 0) { // First successful decode
            first   = i;
            d_first = d;
            if (d.portnum != MT_WIRE_PORT_TEXT || text_ok) { // Non-text or valid text: done
                win   = i;
                d_win = d;
                break;
            }
        } else if (text_ok) { // Later channel with valid text wins
            win   = i;
            d_win = d;
            break;
        }
    }
    if (win < 0 && first >= 0) { // No valid text anywhere: use the first decode
        win   = first;
        d_win = d_first;
    }

    if (win < 0) { // No channel decoded it
#ifdef POLYCAST5_DEBUG
        if (matched == 0) {
            ESP_LOGI(TAG, "   (channel 0x%02x not ours, skipping decrypt)", (unsigned)hdr.channel);
        } else if (hdr.channel != 0x00) {
            // Hash 0x00 is also every PKI DM on air: failing there is expected, not an error
            ESP_LOGW(TAG, "   (could not decode on %d channel(s) with hash 0x%02x)", matched, (unsigned)hdr.channel);
        }
#endif
        return;
    }

    uint8_t slot = (uint8_t)win;
    bool for_us = (hdr.to == MT_WIRE_BROADCAST || hdr.to == s_node_num); // Broadcast or addressed to us

    switch (d_win.portnum) {
    case MT_WIRE_PORT_TEXT: {
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   TEXT ch %u (%s): \"%.*s\"", (unsigned)slot, s_rx_rt[slot].label,
                 (int)d_win.payload_len, (const char *)d_win.payload);
#endif
        if (!for_us) {
            break; // Someone else's channel unicast
        }
        if (hdr.id != 0 && mt_rx_is_duplicate(hdr.from, hdr.id)) {
            break; // Relayed copy of a message already stored
        }
        // Sender label: roster long name, else the node id
        char from_label[LORA_MESH_NAME_MAX + 1];
        if (!lora_mesh_node_get_name(hdr.from, from_label, sizeof(from_label))) {
            snprintf(from_label, sizeof(from_label), "!%08x", (unsigned)hdr.from);
        }
        lora_mesh_log_append(false, hdr.from, from_label, slot, s_rx_rt[slot].label, rssi, snr, hops,
                             d_win.payload, d_win.payload_len, hdr.id, false);
        break;
    }
    case MT_WIRE_PORT_NODEINFO:
        mt_rx_nodeinfo(&hdr, &d_win, slot);
        break;
    case MT_WIRE_PORT_POSITION:
        mt_rx_position(&d_win);
        break;
    default:
#ifdef POLYCAST5_DEBUG
        ESP_LOGI(TAG, "   port=%u payload=%u bytes", (unsigned)d_win.portnum, (unsigned)d_win.payload_len);
#endif
        break;
    }
}

// ── IRQ handling + session ─────────────────────────────────────────────────

void lora_meshtastic_handle_irq(uint16_t irq_flags)
{
    // Only the event-handler task touches rx_buf, so it needs no lock of its own.
    static uint8_t rx_buf[MT_WIRE_FRAME_MAX];
    // rx_size (from the radio) is uint8_t, so any value fits as long as rx_buf is
    // >= 255 — enforced here so the read below needs no (always-true) bound check.
    _Static_assert(MT_WIRE_FRAME_MAX >= 255, "rx_buf must hold any uint8_t LoRa length");

    if (s_radio_mtx == NULL) {
        return; // a stray IRQ before init: radio isn't ours yet
    }

    uint8_t rx_size = 0;
    int8_t  rssi = 0, snr = 0;
    bool    have_pkt = false; // Good frame read into rx_buf

    // The DIO1 ISR is edge-triggered, so we must consume every latched event in
    // one pass (TX_DONE and RX_DONE can co-latch) and clear IRQ_ALL — otherwise
    // a leftover flag keeps DIO1 high and no future edge is generated.
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);

    // Read the frame (if any) under the radio lock
    if (irq_flags & SX126X_IRQ_RX_DONE) {
        sx126x_rx_buffer_status_t rx_status = {0};
        if (sx126x_get_rx_buffer_status(NULL, &rx_status) == SX126X_STATUS_OK) {
            rx_size = rx_status.pld_len_in_bytes;
            // RSSI/SNR are valid even for a CRC-failed packet (it was still
            // demodulated), so capture them up front to diagnose dropped frames.
            sx126x_pkt_status_lora_t st = {0};
            sx126x_get_lora_pkt_status(NULL, &st);
            rssi = st.rssi_pkt_in_dbm;
            snr  = st.snr_pkt_in_db;
            // CRC errors co-latch with RX_DONE; reject those and empty frames.
            if (!(irq_flags & SX126X_IRQ_CRC_ERROR) && rx_size > 0 &&
                sx126x_read_buffer(NULL, rx_status.buffer_start_pointer, rx_buf, rx_size) == SX126X_STATUS_OK) {
                have_pkt = true;
            }
        }
    }

    // A TX ends on completion OR its watchdog timeout. Continuous RX never raises
    // TIMEOUT, so this only fires for the TX path — and clearing s_tx_busy here is
    // what lets RX re-arm again after a wedged/aborted TX (otherwise the node would
    // go permanently deaf and mute, since !s_tx_busy gates every RX re-arm).
    if (irq_flags & (SX126X_IRQ_TX_DONE | SX126X_IRQ_TIMEOUT)) {
        s_tx_busy = false;
    }

    sx126x_clear_irq_status(NULL, SX126X_IRQ_ALL); // DIO1 drops so the next event raises an edge

    // Re-arm continuous RX, but never while a TX we started is still on air, and
    // only while a portal session is active - once the page closes we let the
    // radio fall to standby (a TX_DONE here just clears s_tx_busy, no re-arm)
    if (!s_tx_busy && s_listening) {
        mt_enter_rx();
    }
    xSemaphoreGive(s_radio_mtx);

    // Decrypt + log outside the radio lock (no radio access, may be slow).
    if (irq_flags & SX126X_IRQ_RX_DONE) {
        if (have_pkt) {
            mt_process_rx(rx_buf, rx_size, rssi, snr);
        } else {
            ESP_LOGW(TAG, "RX dropped (size=%u crc_err=%d rssi=%d snr=%d)", rx_size,
                     (irq_flags & SX126X_IRQ_CRC_ERROR) ? 1 : 0, rssi, snr);
        }
    }
}

// Drop any queued NodeInfo reply
static void mt_reply_clear(void)
{
    taskENTER_CRITICAL(&s_reply_mux);
    s_reply.pending = false;
    taskEXIT_CRITICAL(&s_reply_mux);
}

void lora_meshtastic_resume_rx(void)
{
    // Only re-arm if a portal session is active; otherwise the radio should stay in the standby it woke into
    if (s_radio_mtx == NULL || !s_listening) {
        return;
    }
    // A light-sleep entry idled the radio (set_standby + clear IRQ) while a TX
    // may have been in flight; that TX is gone, so clear the stale gate and put
    // the radio back into continuous RX so the node hears the mesh again.
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    s_tx_busy = false;
    mt_enter_rx();
    xSemaphoreGive(s_radio_mtx);
}

void lora_meshtastic_listen_start(void)
{
    // Portal page opened: start listening for the mesh and announce ourselves
    if (g_lora_mesh_mode != LORA_MESH_MESHTASTIC || s_radio_mtx == NULL) {
        return;
    }

    // Start each session with an empty TX queue so a message that somehow survived
    // a previous session's close (a send racing the reset) can never broadcast now
    lora_mesh_tx_reset();
    mt_reply_clear(); // No reply carried over from the last session

    // Clear any stale TX gate and start continuous RX
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    s_tx_busy   = false;
    s_listening = true;
    mt_enter_rx();
    xSemaphoreGive(s_radio_mtx);

    // Let the run task (sole TX producer) broadcast our NodeInfo for this session
    s_session_gen++; // Run loop resets its per-secondary announce mask
    s_advert_pending   = false;
    s_announce_pending = true;
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "Meshtastic: listening (portal open)");
#endif
}

void lora_meshtastic_listen_stop(void)
{
    // Portal page closed: idle the radio to standby to stop draining the battery
    if (s_radio_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
    s_listening        = false;
    s_announce_pending = false;
    s_advert_pending   = false;
    s_tx_busy          = false;
    // Radio to standby, drop any latched IRQ
    sx126x_set_standby(NULL, SX126X_STANDBY_CFG_RC);
    sx126x_clear_irq_status(NULL, SX126X_IRQ_ALL);
    xSemaphoreGive(s_radio_mtx);

    // Drop any text queued but not yet transmitted this session
    lora_mesh_tx_reset();
    mt_reply_clear();

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "Meshtastic: idle (portal closed)");
#endif
}

bool lora_meshtastic_session_active(void)
{
    return s_listening;
}

// ── Identity ───────────────────────────────────────────────────────────────

void lora_meshtastic_init(void)
{
    lora_mesh_store_init(); // Shared store (messages, roster, TX queue)
    mt_cfg_init(lora_pcp_load_region_nvs()); // No-op if get_radio_params already loaded it

    if (s_node_num == 0) {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);

        // Meshtastic derives nodeNum from the low 4 bytes of the MAC (big-endian).
        uint32_t num = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) |
                       ((uint32_t)mac[4] << 8)  |  (uint32_t)mac[5];
        if (num == 0 || num == MT_WIRE_BROADCAST) {
            num = 0x0a0b0c0d; // never allow a 0 or broadcast node number
        }
        snprintf(s_node_id, sizeof(s_node_id), "!%08x", (unsigned)num);
        s_node_num = num;
    }

    if (s_radio_mtx == NULL) {
        s_radio_mtx = xSemaphoreCreateMutex();
    }
    // Fail loudly at boot rather than NULL-dereference later in the run loop / IRQ path (matches lora_task)
    configASSERT(s_radio_mtx);

    if (s_freq_active == 0) {
        s_retune_pending = true; // Radio not brought up from get_radio_params: let the run loop configure it
    }
}

uint32_t lora_meshtastic_node_num(void)
{
    return s_node_num;
}

const char *lora_meshtastic_node_id(void)
{
    return s_node_id;
}

// ── Main loop ──────────────────────────────────────────────────────────────

// Pop the queued NodeInfo reply, if any
static bool mt_reply_take(mt_reply_t *out)
{
    taskENTER_CRITICAL(&s_reply_mux);
    bool got = s_reply.pending;
    if (got) {
        *out = s_reply;
        s_reply.pending = false;
    }
    taskEXIT_CRITICAL(&s_reply_mux);
    return got;
}

// DEFER: put the reply back unless a newer request took the slot
static void mt_reply_restore(const mt_reply_t *r)
{
    taskENTER_CRITICAL(&s_reply_mux);
    if (!s_reply.pending) {
        s_reply = *r;
        s_reply.pending = true;
    }
    taskEXIT_CRITICAL(&s_reply_mux);
}

void lora_meshtastic_run(void)
{
    lora_meshtastic_init();
#ifdef POLYCAST5_DEBUG
    // Boot summary: node, preset, frequency, channels
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    const lora_region_params_t *rp = lora_region_get_params(s_region);
    ESP_LOGI(TAG, "=== Meshtastic mode ENABLED (radio idle until portal opens) ===");
    ESP_LOGI(TAG, "Node %s (0x%08x)  %s/%s  %u.%06u MHz  slot %u/%u%s",
             s_node_id, (unsigned)s_node_num, mt_wire_preset_info(s_preset)->name, rp->name,
             (unsigned)(s_freq_hz / 1000000u), (unsigned)(s_freq_hz % 1000000u),
             (unsigned)s_rf.slot, (unsigned)s_rf.num_slots, s_rf.pinned ? " (pinned)" : "");
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        if (s_rt[i].used) {
            ESP_LOGI(TAG, "  ch %d %-11s hash 0x%02x  AES-%u%s", i, s_rt[i].label, (unsigned)s_rt[i].hash,
                     (unsigned)s_rt[i].key.len * 8u, (s_rt[i].key.len == 0) ? " (none)" : "");
#ifdef POLYCAST5_DEBUG_PASSWORDS
            ESP_LOG_BUFFER_HEX(TAG, s_rt[i].key.bytes, s_rt[i].key.len);
#endif
        }
    }
    xSemaphoreGive(s_cfg_mtx);
#endif

    // The radio stays in standby until the user opens the mesh portal page
    TickType_t last_nodeinfo = xTaskGetTickCount(); // Last primary NodeInfo attempt (periodic timer)
    TickType_t tx_busy_since = 0;    // Tick when s_tx_busy was first seen set
    bool       tx_busy_seen  = false; // Watchdog timing the current TX
    uint32_t   seen_session  = s_session_gen; // Session generation last seen
    uint32_t   seen_cfg      = s_cfg_gen; // Config generation last seen
    uint8_t    sec_announced = 0;    // Secondaries we already sent a NodeInfo on this session

    while (1) {
        TickType_t now = xTaskGetTickCount();

        // Watchdog: If no DIO1 event ever arrives it would stay set forever and gate every future TX with zero logs
        if (s_tx_busy) {
            if (!tx_busy_seen) { // First sighting: start timing
                tx_busy_seen  = true;
                tx_busy_since = now;
            } else if ((now - tx_busy_since) > pdMS_TO_TICKS(s_tx_watchdog_ms)) { // Stuck past airtime + margin
                xSemaphoreTake(s_radio_mtx, portMAX_DELAY);
                // Re-check under the lock
                if (s_tx_busy) {
                    lora_radio_log_health("TX watchdog: TX_DONE never arrived");
                    // Reset error + IRQ state, then free the TX gate
                    sx126x_clear_device_errors(NULL);
                    sx126x_clear_irq_status(NULL, SX126X_IRQ_ALL);
                    s_tx_busy = false;
                    if (s_listening) {
                        mt_enter_rx(); // Back to listening for the session
                    } else {
                        sx126x_set_standby(NULL, SX126X_STANDBY_CFG_RC);
                    }
                }
                xSemaphoreGive(s_radio_mtx);
                tx_busy_seen = false;
            }
        } else {
            tx_busy_seen = false;
        }

        // New session or edited channels: announce again before the next secondary send
        if (s_session_gen != seen_session || s_cfg_gen != seen_cfg) {
            seen_session  = s_session_gen;
            seen_cfg      = s_cfg_gen;
            sec_announced = 0;
        }

        // Config changed the preset / primary name / pin: move the radio (never mid-TX)
        if (s_retune_pending && !s_tx_busy) {
            mt_retune();
        }

        // Only touch the radio while a portal session is active
        if (s_listening && !s_tx_busy) {
            mt_reply_t reply;
            lora_mesh_tx_item_t tx_item;

            // One TX per tick, by priority: NodeInfo reply, queued text, announce
            if (mt_reply_take(&reply)) {
                if (mt_send_nodeinfo(reply.slot, reply.to, reply.request_id) == MT_TX_DEFER) { // RX packet pending: retry next tick
                    mt_reply_restore(&reply);
                }
            } else if (lora_mesh_tx_peek(&tx_item)) {
                // Peek (don't pop) so a DEFER leaves the message queued for the retry next tick instead of dropping it
                uint8_t bit = (tx_item.channel > 0 && tx_item.channel < LORA_MESH_CHANNEL_MAX)
                              ? (uint8_t)(1u << tx_item.channel) : 0; // Secondary's bit; 0 otherwise
                if (bit != 0 && !(sec_announced & bit)) {
                    // First send on this secondary: our name first, so members who share only it learn it
                    if (mt_send_nodeinfo(tx_item.channel, MT_WIRE_BROADCAST, 0) != MT_TX_DEFER) {
                        sec_announced |= bit; // Sent or failed: not again until the session or config changes
                    }
                } else if (mt_send_text(&tx_item) != MT_TX_DEFER) { // Sent or failed: this attempt is final
                    lora_mesh_tx_pop(); // Sole consumer
                }
            } else if (s_announce_pending || s_advert_pending ||
                       (now - last_nodeinfo) >= pdMS_TO_TICKS(MESHTASTIC_NODEINFO_PERIOD_MS)) {
                // Session start, portal Announce, or the periodic re-announce: primary only
                mt_tx_status_t st = mt_send_nodeinfo(0, MT_WIRE_BROADCAST, 0);
                if (st != MT_TX_DEFER) { // Sent or failed: request done, period restarts
                    s_announce_pending = false;
                    s_advert_pending   = false;
                    last_nodeinfo      = now;
                    if (st == MT_TX_OK) { // Only an actual TX starts the portal Announce cooldown
                        s_last_announce_tick = now;
                        s_have_announced     = true;
                    }
                }
            }

            // A TX may have just started: re-base the watchdog so back-to-back
            // TXs can't inherit the previous TX's timer through the rare case
            // of a TX_DONE landing between this iteration's two s_tx_busy reads
            tx_busy_seen = false;
        }

        vTaskDelay(pdMS_TO_TICKS(MT_LOOP_MS));
    }
}

// ── Portal surface ─────────────────────────────────────────────────────────

size_t lora_meshtastic_text_max(uint8_t channel)
{
    if (channel >= LORA_MESH_CHANNEL_MAX || s_cfg_mtx == NULL) {
        return 0; // Includes LORA_MESH_DM_CHANNEL: Meshtastic DMs (PKI) are not implemented
    }
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    bool used = s_rt[channel].used;
    xSemaphoreGive(s_cfg_mtx);
    return used ? LORA_MESH_TEXT_MAX : 0;
}

// Bounded JSON writer: any overflow poisons the whole document
typedef struct {
    char  *buf; // Output
    size_t cap; // Capacity incl. NUL
    size_t len; // Bytes written, excl. NUL
    bool   ok;  // False once anything overflowed
} mt_json_t;

// printf-append; an overflow cuts back to the old end and poisons the writer
static void mt_json_put(mt_json_t *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void mt_json_put(mt_json_t *j, const char *fmt, ...)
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
        j->buf[j->len] = '\0';
        return;
    }
    j->len += (size_t)n;
}

// Quoted, escaped JSON string of at most MT_JSON_STR_MAX bytes
static void mt_json_str(mt_json_t *j, const char *s)
{
    char esc[MT_JSON_STR_MAX * 6 + 1];
    if (s == NULL) {
        s = "";
    }
    if (strnlen(s, MT_JSON_STR_MAX + 1) > MT_JSON_STR_MAX) { // Too long: poison rather than truncate
        j->ok = false;
        return;
    }
    lora_mesh_json_escape(s, esc, sizeof(esc));
    mt_json_put(j, "\"%s\"", esc);
}

// Hz as MHz with trailing zeros trimmed, e.g. 906875000 -> "906.875"
static void mt_fmt_mhz(char *out, size_t cap, uint32_t hz)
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

// Preset summary, e.g. "SF11 / BW250 / CR4/5"
static void mt_fmt_preset(char *out, size_t cap, const mt_wire_preset_info_t *pi)
{
    unsigned khz = (unsigned)(pi->bw_hz / 1000u);
    unsigned frac = (unsigned)((pi->bw_hz % 1000u) / 100u); // Tenths of a kHz, e.g. 62.5
    int n = (frac != 0) ? snprintf(out, cap, "SF%u / BW%u.%u / CR4/%u", (unsigned)pi->sf, khz, frac, (unsigned)pi->cr)
                        : snprintf(out, cap, "SF%u / BW%u / CR4/%u", (unsigned)pi->sf, khz, (unsigned)pi->cr);
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
    }
}

// Portal key parser (defined below)
static bool mt_key_parse(const char *s, uint8_t psk[MT_WIRE_PSK_MAX], uint8_t *len);

// GET /api/config body (lora_mesh.h). Caller holds s_cfg_mtx
static void mt_config_json_locked(mt_json_t *j)
{
    const lora_region_params_t *rp = lora_region_get_params(s_region);
    const mt_wire_preset_info_t *pi = mt_wire_preset_info(s_preset);

    // Radio summary label (UTF-8 middle-dot separators)
    char mhz[16];
    char desc[40];
    char label[MT_JSON_STR_MAX + 1];
    mt_fmt_mhz(mhz, sizeof(mhz), s_freq_hz);
    int n = snprintf(label, sizeof(label), "%s \xC2\xB7 %s \xC2\xB7 %s MHz \xC2\xB7 SF%u/BW%u/CR4/%u",
                     pi->name, rp->name, mhz, (unsigned)pi->sf, (unsigned)(pi->bw_hz / 1000u), (unsigned)pi->cr);
    if (n < 0 || (size_t)n >= sizeof(label)) { // Too long: empty label
        label[0] = '\0';
    }

    // Identity and capabilities: fixed name, no DMs
    mt_json_put(j, "{\"proto\":\"meshtastic\",\"node\":");
    mt_json_str(j, s_node_id);
    mt_json_put(j, ",\"name\":");
    mt_json_str(j, MT_LONG_NAME);
    mt_json_put(j, ",\"short\":");
    mt_json_str(j, MT_SHORT_NAME);
    mt_json_put(j, ",\"nameEditable\":false,\"nameMax\":%u,\"region\":", (unsigned)MT_WIRE_USER_LONG_TX_MAX);
    mt_json_str(j, rp->name);
    mt_json_put(j, ",\"regionName\":");
    mt_json_str(j, rp->full_name);
    mt_json_put(j, ",\"textMax\":%u,\"dmMax\":0,\"canAdvert\":true,\"advertFlood\":false",
                (unsigned)LORA_MESH_TEXT_MAX);

    // Radio: current preset, presets legal in this region, frequency and slot
    mt_json_put(j, ",\"radio\":{\"label\":");
    mt_json_str(j, label);
    mt_json_put(j, ",\"preset\":%d,\"presets\":[", (int)s_preset);
    bool first = true;
    for (int p = 0; p < MT_WIRE_PRESET_COUNT; p++) {
        if (!mt_wire_preset_legal((mt_wire_preset_t)p, s_region)) {
            continue;
        }
        const mt_wire_preset_info_t *pp = mt_wire_preset_info((mt_wire_preset_t)p);
        mt_fmt_preset(desc, sizeof(desc), pp);
        mt_json_put(j, "%s{\"id\":%d,\"name\":", first ? "" : ",", p);
        mt_json_str(j, pp->name);
        mt_json_put(j, ",\"desc\":");
        mt_json_str(j, desc);
        mt_json_put(j, "}");
        first = false;
    }
    // Custom radio, path hash and scope are MeshCore-only: fixed values
    mt_json_put(j, "],\"customAllowed\":false,\"freq\":%u,\"bw\":%u,\"sf\":%u,\"cr\":%u,"
                "\"pathHash\":0,\"scope\":\"\",\"freqSlot\":%u,\"numSlots\":%u,\"slot\":%u,"
                "\"bandLo\":%u,\"bandHi\":%u,\"dutyPct\":%u}",
                (unsigned)s_freq_hz, (unsigned)pi->bw_hz, (unsigned)pi->sf, (unsigned)pi->cr,
                (unsigned)s_slot_pin, (unsigned)s_rf.num_slots, (unsigned)s_rf.slot,
                (unsigned)rp->band_lo_hz, (unsigned)rp->band_hi_hz, (unsigned)rp->duty_pct);

    // Channels: each configured slot with name, label, key and hash
    mt_json_put(j, ",\"chanMax\":%d,\"chanNameMax\":%d,\"keyHint\":\"%s\",\"channels\":[",
                LORA_MESH_CHANNEL_MAX, MT_WIRE_CHAN_NAME_MAX, MT_KEY_HINT);
    first = true;
    for (int i = 0; i < LORA_MESH_CHANNEL_MAX; i++) {
        const mt_chan_nvs_t *e = &s_chans.ch[i];
        if (!s_rt[i].used) {
            continue;
        }
        char key64[2 + 2 * MT_WIRE_PSK_MAX + 1]; // Base64 (<= 44 chars) or "0x" + hex
        uint8_t chk[MT_WIRE_PSK_MAX]; // Round-trip check
        uint8_t chk_len = 0;
        lora_mesh_b64_encode(e->psk, e->psk_len, key64, sizeof(key64));
        // Base64 that reads back as other bytes ("0x" + hex digits) is shown as 0x-hex, so a re-save keeps the key
        if (!mt_key_parse(key64, chk, &chk_len) || chk_len != e->psk_len || memcmp(chk, e->psk, chk_len) != 0) {
            key64[0] = '0';
            key64[1] = 'x';
            lora_mesh_hex_encode(e->psk, e->psk_len, key64 + 2, sizeof(key64) - 2);
        }
        memset(chk, 0, sizeof(chk)); // Wipe the decoded copy
        mt_json_put(j, "%s{\"slot\":%d,\"name\":", first ? "" : ",", i);
        mt_json_str(j, e->name);
        mt_json_put(j, ",\"label\":");
        mt_json_str(j, s_rt[i].label);
        mt_json_put(j, ",\"key\":\"%s\",\"hash\":%u,\"fixed\":false,\"primary\":%s}",
                    key64, (unsigned)s_rt[i].hash, (i == 0) ? "true" : "false");
        memset(key64, 0, sizeof(key64)); // Wipe the encoded key
        first = false;
    }
    mt_json_put(j, "]}");
}

size_t lora_meshtastic_config_json(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    buf[0] = '\0';
    if (s_cfg_mtx == NULL) {
        return 0;
    }

    // Serialize under the config lock
    mt_json_t j = { .buf = buf, .cap = cap, .len = 0, .ok = true };
    xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
    mt_config_json_locked(&j);
    xSemaphoreGive(s_cfg_mtx);

    if (!j.ok) { // Overflow: send nothing rather than broken JSON
        buf[0] = '\0';
        return 0;
    }
    return j.len;
}

// Integer member: 0 = absent, 1 = valid in [min, max], -1 = present but invalid
static int mt_json_int(const cJSON *obj, const char *name, long min, long max, long *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, name);
    if (it == NULL || cJSON_IsNull(it)) {
        return 0;
    }
    if (!cJSON_IsNumber(it)) {
        return -1;
    }
    double v = it->valuedouble;
    if (!(v >= (double)min && v <= (double)max) || v != (double)(long)v) { // Out of range or not an integer
        return -1;
    }
    *out = (long)v;
    return 1;
}

// Portal key box -> stored PSK: standard or URL-safe base64 (padding optional) or 0x-hex, 0..32 bytes.
// Hex wins when the text after "0x" decodes as hex
static bool mt_key_parse(const char *s, uint8_t psk[MT_WIRE_PSK_MAX], uint8_t *len)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    bool hex = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')); // "0x" prefix: try hex first
    int n = hex ? lora_mesh_hex_decode(s + 2, psk, MT_WIRE_PSK_MAX) : lora_mesh_b64_decode(s, psk, MT_WIRE_PSK_MAX);
    if (n < 0 && hex) {
        // Base64 of d3 1x.. / d1 7x.. starts "0x"/"0X" (1 in 2048 keys). Padded (as shown) or full AES size only,
        // so mistyped 16/32-byte hex still fails
        // Length without trailing whitespace, for the padding check
        size_t tl = strlen(s);
        while (tl > 0 && (s[tl - 1] == ' ' || s[tl - 1] == '\t' || s[tl - 1] == '\r' || s[tl - 1] == '\n')) {
            tl--;
        }
        n = lora_mesh_b64_decode(s, psk, MT_WIRE_PSK_MAX);
        if (n != 16 && n != 32 && (tl % 4) != 0) {
            n = -1;
        }
    }
    if (n < 0 || n > MT_WIRE_PSK_MAX) {
        return false;
    }
    *len = (uint8_t)n;
    return true;
}

// Apply "name" / "key" members to a channel entry. NULL = OK
static const char *mt_chan_edit(mt_chan_nvs_t *e, const cJSON *root, bool adding)
{
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON *key  = cJSON_GetObjectItemCaseSensitive(root, "key");

    // Absent or null members keep the current value (cleared when adding)
    if (name != NULL && !cJSON_IsNull(name)) {
        if (!cJSON_IsString(name) || !mt_wire_channel_name_valid(name->valuestring)) {
            return "bad name";
        }
        // FW rewrites the legacy name "Default" to "" (same hash and slot)
        mt_copy_str(e->name, sizeof(e->name), strcmp(name->valuestring, "Default") == 0 ? "" : name->valuestring);
    } else if (adding) { // New channel: unnamed
        e->name[0] = '\0';
    }

    if (key != NULL && !cJSON_IsNull(key)) { // Replace the PSK
        uint8_t psk[MT_WIRE_PSK_MAX];
        uint8_t psk_len = 0;
        if (!cJSON_IsString(key) || !mt_key_parse(key->valuestring, psk, &psk_len)) {
            return "bad key";
        }
        memset(e->psk, 0, sizeof(e->psk));
        memcpy(e->psk, psk, psk_len);
        e->psk_len = psk_len;
        memset(psk, 0, sizeof(psk)); // Wipe the stack copy
    } else if (adding) {
        e->psk_len = 0; // Secondary without a key: borrows the primary's
        memset(e->psk, 0, sizeof(e->psk));
    }
    return NULL;
}

// Persist s_chans_new and make it live. Caller holds s_cfg_mtx
static const char *mt_chans_commit(bool primary_changed)
{
    s_chans_new.ver = MT_NVS_VER;
    // Save first: RAM changes only once the blob is written
    if (mt_nvs_save(MT_NVS_CHANS, &s_chans_new, sizeof(s_chans_new)) != ESP_OK) {
        return "save failed";
    }
    memcpy(&s_chans, &s_chans_new, sizeof(s_chans));
    mt_recompute(); // Rederive keys, hashes and the frequency
    s_cfg_gen++; // Secondaries get a fresh NodeInfo before their next text
    if (primary_changed) {
        s_retune_pending = true; // The primary's name picks the frequency slot
    }
    return NULL;
}

// {"action":"set_radio","preset":n[,"freqSlot":k]}. Caller holds s_cfg_mtx
static const char *mt_act_set_radio(const cJSON *root)
{
    long preset = 0;
    // Preset must exist and be legal in this region
    if (mt_json_int(root, "preset", 0, MT_WIRE_PRESET_COUNT - 1, &preset) != 1 ||
            !mt_wire_preset_legal((mt_wire_preset_t)preset, s_region)) {
        return "bad preset";
    }
    const lora_region_params_t *rp = lora_region_get_params(s_region);
    uint32_t num_slots = mt_wire_num_slots(rp->band_lo_hz, rp->band_hi_hz,
                                           mt_wire_preset_info((mt_wire_preset_t)preset)->bw_hz);
    if (num_slots == 0) { // Band narrower than the preset
        return "bad preset";
    }

    long pin = s_slot_pin; // Absent freqSlot keeps the current pin
    int r = mt_json_int(root, "freqSlot", 0, UINT16_MAX, &pin);
    if (r < 0 || (r > 0 && (uint32_t)pin > num_slots)) { // Invalid or past the last slot
        return "bad slot";
    }
    if (r == 0 && (uint32_t)pin > num_slots) {
        pin = 0; // Kept pin no longer exists at this bandwidth
    }

    // Persist, then apply
    mt_radio_nvs_t blob = { .ver = MT_NVS_VER, .preset = (uint8_t)preset, .slot_pin = (uint16_t)pin };
    if (mt_nvs_save(MT_NVS_RADIO, &blob, sizeof(blob)) != ESP_OK) {
        return "save failed";
    }
    s_preset   = (mt_wire_preset_t)preset;
    s_slot_pin = (uint16_t)pin;
    mt_recompute(); // The preset also renames (rehashes) unnamed channels
    s_cfg_gen++;
    s_retune_pending = true; // Run loop moves the radio
    return NULL;
}

// {"action":"set_channel","slot":n,"name":"..","key":".."}. Caller holds s_cfg_mtx
static const char *mt_act_set_channel(const cJSON *root)
{
    long slot = 0;
    if (mt_json_int(root, "slot", 0, LORA_MESH_CHANNEL_MAX - 1, &slot) != 1) {
        return "bad slot";
    }
    if (!s_chans.ch[slot].used) {
        return "no channel";
    }
    // Edit a scratch copy; s_chans changes only if the save succeeds
    memcpy(&s_chans_new, &s_chans, sizeof(s_chans_new));
    const char *err = mt_chan_edit(&s_chans_new.ch[slot], root, false);
    if (err != NULL) {
        return err;
    }
    bool moved = slot == 0 && strcmp(s_chans_new.ch[0].name, s_chans.ch[0].name) != 0; // Primary rename can move the frequency slot
    return mt_chans_commit(moved);
}

// {"action":"add_channel","name":"..","key":".."} -> first free secondary slot. Caller holds s_cfg_mtx
static const char *mt_act_add_channel(const cJSON *root, int *slot_out)
{
    int slot = -1;
    for (int i = 1; i < LORA_MESH_CHANNEL_MAX; i++) {
        if (!s_chans.ch[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return "no free slot";
    }
    // Fresh entry in the scratch copy
    memcpy(&s_chans_new, &s_chans, sizeof(s_chans_new));
    mt_chan_nvs_t *e = &s_chans_new.ch[slot];
    memset(e, 0, sizeof(*e));
    const char *err = mt_chan_edit(e, root, true);
    if (err != NULL) {
        return err;
    }
    e->used = 1;
    err = mt_chans_commit(false);
    if (err == NULL) {
        *slot_out = slot;
    }
    return err;
}

// {"action":"del_channel","slot":n}; the primary stays. Caller holds s_cfg_mtx
static const char *mt_act_del_channel(const cJSON *root)
{
    long slot = 0;
    if (mt_json_int(root, "slot", 0, LORA_MESH_CHANNEL_MAX - 1, &slot) != 1) {
        return "bad slot";
    }
    if (slot == 0) {
        return "primary channel";
    }
    if (!s_chans.ch[slot].used) {
        return "no channel";
    }
    memcpy(&s_chans_new, &s_chans, sizeof(s_chans_new));
    memset(&s_chans_new.ch[slot], 0, sizeof(s_chans_new.ch[slot]));
    return mt_chans_commit(false);
}

// {"action":"advert"}: one primary NodeInfo now, at most once a minute
static const char *mt_act_advert(void)
{
    if (!s_listening) {
        return "not listening";
    }
    if (s_announce_pending || s_advert_pending) {
        return NULL; // Already on its way
    }
    // Cooldown since the last primary NodeInfo actually sent
    if (s_have_announced &&
            (xTaskGetTickCount() - s_last_announce_tick) < pdMS_TO_TICKS(MT_ADVERT_MIN_MS)) {
        return "wait a minute";
    }
    s_advert_pending = true;
    return NULL;
}

bool lora_meshtastic_config_apply(const char *json, size_t len, char *resp, size_t resp_cap)
{
    if (resp == NULL || resp_cap == 0) {
        return false;
    }

    const char *err = NULL;
    int slot_out = -1;
    cJSON *root = NULL;

    if (s_cfg_mtx == NULL || json == NULL || len == 0) { // Config not loaded or empty body
        err = "not ready";
    } else {
        root = cJSON_ParseWithLength(json, len);
        const cJSON *act = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "action") : NULL;
        if (root == NULL || !cJSON_IsObject(root)) {
            err = "bad json";
        } else if (!cJSON_IsString(act)) {
            err = "bad action";
        } else if (strcmp(act->valuestring, "advert") == 0) { // No config lock needed
            err = mt_act_advert();
        } else if (strcmp(act->valuestring, "set_name") == 0) { // Name is fixed (MT_LONG_NAME)
            err = "name is fixed";
        } else { // Config edits run under s_cfg_mtx
            xSemaphoreTake(s_cfg_mtx, portMAX_DELAY);
            if (strcmp(act->valuestring, "set_radio") == 0) {
                err = mt_act_set_radio(root);
            } else if (strcmp(act->valuestring, "set_channel") == 0) {
                err = mt_act_set_channel(root);
            } else if (strcmp(act->valuestring, "add_channel") == 0) {
                err = mt_act_add_channel(root, &slot_out);
            } else if (strcmp(act->valuestring, "del_channel") == 0) {
                err = mt_act_del_channel(root);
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
    // Reply: {"ok":true[,"slot":n]} or {"ok":false,"err":".."}
    if (err != NULL) {
        snprintf(resp, resp_cap, "{\"ok\":false,\"err\":\"%s\"}", err);
    } else if (slot_out >= 0) {
        snprintf(resp, resp_cap, "{\"ok\":true,\"slot\":%d}", slot_out);
    } else {
        snprintf(resp, resp_cap, "{\"ok\":true}");
    }
    return err == NULL;
}
