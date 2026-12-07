// LoRa mesh layer shared by the Meshtastic and MeshCore modules (lora_mesh.h):
// persisted mesh mode, portal dispatch to the active protocol, wall-clock hint, and
// the portal data plane (message ring, node roster, outbound text queue) plus the
// regulatory airtime limiter. Pure text/encoding helpers live in lora_mesh_util.c.
//
// Threading: the ring and roster are written by the protocol RX/run paths and read by
// the HTTP task, each under its own mutex. The TX queue has the portal as producer and
// the protocol run loop as sole consumer. The airtime buckets sit under a spinlock.

#include "polycast5_macros.h" // PSRAM placement macros, POLYCAST5_DEBUG

#include <stdio.h>
#include <string.h>
#include <sys/time.h> // settimeofday
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_random.h" // Per-boot message seq base
#include "esp_timer.h" // Uptime clock for message times, roster ages and airtime buckets
#include "nvs.h" // Mesh mode persistence

#include "lora_mesh.h"
#include "lora_meshcore.h"
#include "lora_meshtastic.h"
#include "lora_pcp.h" // Region NVS load + region table (duty cycle)

static const char *TAG = "LORA_MESH";

// Mode persistence: the old Meshtastic on/off flag, so 0/1 keep their meaning
#define MESH_MODE_NVS_NS  "mesh_portal" // NVS namespace
#define MESH_MODE_NVS_KEY "enabled" // u8: lora_mesh_mode_t

// Wall clock counts as set at or after 2024-01-01T00:00:00Z
#define MESH_TIME_VALID_MIN 1704067200 // Unix seconds

// Depth of the portal -> radio text queue
#define MESH_TX_QUEUE_LEN 4 // Full queue: enqueue fails at once

// Airtime limiter: rolling hour of one-minute buckets
#define MESH_AIR_BUCKETS   60 // One bucket per minute
#define MESH_AIR_BUCKET_US (60LL * 1000 * 1000) // Bucket width in esp_timer microseconds

// lora_task sets this from lora_mesh_mode_load_nvs() before radio bring-up
volatile lora_mesh_mode_t g_lora_mesh_mode = LORA_MESH_OFF;

// ── Mode ───────────────────────────────────────────────────────────────────

// Persisted mesh mode; Off when unset or invalid
lora_mesh_mode_t lora_mesh_mode_load_nvs(void)
{
    nvs_handle_t h;
    uint8_t val = LORA_MESH_OFF; // Default: radio belongs to PCP

    // A namespace that was never written leaves the default
    if (nvs_open(MESH_MODE_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, MESH_MODE_NVS_KEY, &val) != ESP_OK) {
            val = LORA_MESH_OFF; // Key missing or unreadable
        }
        nvs_close(h);
    }

    // Out-of-range stored value falls back to Off
    return (val < LORA_MESH_MODE_COUNT) ? (lora_mesh_mode_t)val : LORA_MESH_OFF;
}

// Store the mesh mode; lora_task applies it at the next boot
esp_err_t lora_mesh_mode_save_nvs(lora_mesh_mode_t mode)
{
    if ((unsigned)mode >= LORA_MESH_MODE_COUNT) {
        mode = LORA_MESH_OFF; // Out-of-range modes are stored as Off
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(MESH_MODE_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGE(TAG, "mesh mode save nvs_open failed: %s", esp_err_to_name(err));
#endif
        return err;
    }

    // Write the mode byte
    err = nvs_set_u8(h, MESH_MODE_NVS_KEY, (uint8_t)mode);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }

    nvs_close(h);
    return err;
}

// Display name of a mode; unknown values read as "Off"
const char *lora_mesh_mode_name(lora_mesh_mode_t mode)
{
    switch (mode) {
    case LORA_MESH_MESHTASTIC:
        return "Meshtastic";
    case LORA_MESH_MESHCORE:
        return "MeshCore";
    default:
        return "Off";
    }
}

// ── Session dispatch ───────────────────────────────────────────────────────

// Start the active protocol's portal session; no-op with no mesh
void lora_mesh_listen_start(void)
{
    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        lora_meshtastic_listen_start();
        break;
    case LORA_MESH_MESHCORE:
        lora_meshcore_listen_start();
        break;
    default:
        break;
    }
}

// End the active protocol's session (portal closed or device sleep); safe in any mode
void lora_mesh_listen_stop(void)
{
    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        lora_meshtastic_listen_stop();
        break;
    case LORA_MESH_MESHCORE:
        lora_meshcore_listen_stop();
        break;
    default:
        break;
    }

    // The session is over: nothing queued may go on air in the next one
    lora_mesh_tx_reset();
}

// Re-arm RX after light sleep; each protocol acts only if its session is still listening
void lora_mesh_resume_rx(void)
{
    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        lora_meshtastic_resume_rx();
        break;
    case LORA_MESH_MESHCORE:
        lora_meshcore_resume_rx();
        break;
    default:
        break;
    }
}

// True while the active protocol's session is listening
bool lora_mesh_session_active(void)
{
    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        return lora_meshtastic_session_active();
    case LORA_MESH_MESHCORE:
        return lora_meshcore_session_active();
    default:
        return false;
    }
}

// Our node id string for the active protocol ("" if none)
const char *lora_mesh_node_id(void)
{
    const char *id = NULL;
    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        id = lora_meshtastic_node_id();
        break;
    case LORA_MESH_MESHCORE:
        id = lora_meshcore_node_id();
        break;
    default:
        break;
    }
    return (id != NULL) ? id : "";
}

// Largest sendable text in bytes on channel (0 = can't send there)
size_t lora_mesh_text_max(uint8_t channel)
{
    size_t max = 0; // No mesh: nothing can be sent
    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        // Meshtastic DMs (PKI) are not implemented
        max = (channel == LORA_MESH_DM_CHANNEL) ? 0 : lora_meshtastic_text_max(channel);
        break;
    case LORA_MESH_MESHCORE:
        max = lora_meshcore_text_max(channel);
        break;
    default:
        break;
    }
    // The store and TX queue hold at most LORA_MESH_TEXT_MAX bytes
    return (max > LORA_MESH_TEXT_MAX) ? LORA_MESH_TEXT_MAX : max;
}

// True if the active protocol can DM this roster key
bool lora_mesh_dm_peer_valid(uint32_t peer_key)
{
    if (peer_key == 0) {
        return false; // 0 is never a node key
    }
    // Only MeshCore implements DMs
    return g_lora_mesh_mode == LORA_MESH_MESHCORE && lora_meshcore_dm_peer_valid(peer_key);
}

// Active protocol's portal config as one JSON object
size_t lora_mesh_config_json(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) {
        return 0;
    }
    buf[0] = '\0'; // Stays empty when no mesh is active

    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        return lora_meshtastic_config_json(buf, cap);
    case LORA_MESH_MESHCORE:
        return lora_meshcore_config_json(buf, cap);
    default:
        return 0;
    }
}

// Apply one portal config action (JSON) to the active protocol
bool lora_mesh_config_apply(const char *json, size_t len, char *resp, size_t resp_cap)
{
    if (resp == NULL || resp_cap == 0) {
        return false; // Nowhere to write the response
    }

    switch (g_lora_mesh_mode) {
    case LORA_MESH_MESHTASTIC:
        return lora_meshtastic_config_apply(json, len, resp, resp_cap);
    case LORA_MESH_MESHCORE:
        return lora_meshcore_config_apply(json, len, resp, resp_cap);
    default:
        snprintf(resp, resp_cap, "{\"ok\":false,\"err\":\"no mesh active\"}"); // Refuse with an error body
        return false;
    }
}

// ── Wall clock ─────────────────────────────────────────────────────────────

// True once the system clock reads 2024-01-01 or later (MESH_TIME_VALID_MIN)
bool lora_mesh_time_valid(void)
{
    return time(NULL) >= (time_t)MESH_TIME_VALID_MIN;
}

// Seed the system clock from the portal browser's time hint
void lora_mesh_set_time_hint(uint32_t epoch_s)
{
    // SNTP (or an earlier hint) wins: only fill in a clock that was never set
    if (epoch_s < MESH_TIME_VALID_MIN || lora_mesh_time_valid()) {
        return;
    }

    // Whole seconds are all the hint carries
    struct timeval tv = { .tv_sec = (time_t)epoch_s, .tv_usec = 0 };
    if (settimeofday(&tv, NULL) != 0) {
        ESP_LOGW(TAG, "settimeofday failed");
        return;
    }
#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "Clock set from portal hint: %u", (unsigned)epoch_s);
#endif
}

// ── Message ring ───────────────────────────────────────────────────────────

// Inbound + our own outbound text, oldest overwritten. Written by the protocol RX/run
// paths, read by the HTTP task
POLYCAST5_USE_PSRAM_BSS static lora_mesh_msg_t s_log[LORA_MESH_MSG_LOG_CAP];
static uint8_t  s_log_head  = 0; // Index of the oldest stored entry
static uint8_t  s_log_count = 0; // Number of valid entries (<= CAP)
static uint32_t s_log_seq   = 0; // Last assigned seq (monotonic from a random per-boot base)
static SemaphoreHandle_t s_log_mtx = NULL; // Guards s_log and its indices; NULL until lora_mesh_store_init()

// Copy a NUL-terminated label into dst[cap], truncated without splitting UTF-8
static void mesh_copy_label(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    if (src != NULL) { // NULL src gives an empty label
        n = lora_mesh_utf8_trunc_len((const uint8_t *)src, strnlen(src, cap), cap - 1);
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

// Newest outbound entry with packet id `id`, or NULL. Caller holds s_log_mtx
static lora_mesh_msg_t *mesh_log_find_outbound(uint32_t id)
{
    for (int i = (int)s_log_count - 1; i >= 0; i--) { // Newest first
        lora_mesh_msg_t *m = &s_log[(s_log_head + i) % LORA_MESH_MSG_LOG_CAP];
        if (m->outbound && m->id == id) {
            return m;
        }
    }
    return NULL;
}

// Add one message to the ring, overwriting the oldest when full
void lora_mesh_log_append(bool outbound, uint32_t from_key, const char *from,
                          uint8_t channel, const char *ch_name,
                          int8_t rssi, int8_t snr, uint8_t hops,
                          const uint8_t *text, size_t len, uint32_t id, bool failed)
{
    if (s_log_mtx == NULL) {
        return; // Store not initialized yet
    }
    if (text == NULL) {
        len = 0; // NULL text logs as empty
    }
    // Clamp to LORA_MESH_TEXT_MAX on a UTF-8 boundary
    len = lora_mesh_utf8_trunc_len(text, len, LORA_MESH_TEXT_MAX);

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);

    // Next free slot, or the oldest when full
    uint8_t slot;
    if (s_log_count < LORA_MESH_MSG_LOG_CAP) {
        slot = (uint8_t)((s_log_head + s_log_count) % LORA_MESH_MSG_LOG_CAP);
        s_log_count++;
    } else {
        slot = s_log_head; // Full: overwrite oldest and advance head
        s_log_head = (uint8_t)((s_log_head + 1) % LORA_MESH_MSG_LOG_CAP);
    }

    // Fill the entry; the fresh seq makes the portal fetch it
    lora_mesh_msg_t *m = &s_log[slot];
    m->seq      = ++s_log_seq;
    m->t_s      = (uint32_t)(esp_timer_get_time() / 1000000); // Uptime seconds
    m->id       = id;
    m->from_key = from_key;
    mesh_copy_label(m->from, sizeof(m->from), from);
    m->channel  = channel;
    mesh_copy_label(m->ch_name, sizeof(m->ch_name), ch_name);
    m->outbound = outbound;
    m->failed   = outbound && failed; // Only outbound messages can fail
    m->acked    = false; // Set by lora_mesh_log_set_delivery()
    m->repeats  = 0; // Counted by lora_mesh_log_mark_heard()
    m->rssi     = rssi;
    m->snr      = snr;
    m->hops     = hops;
    if (len > 0) {
        memcpy(m->text, text, len);
    }
    m->text[len] = '\0'; // len <= LORA_MESH_TEXT_MAX, so the NUL fits

    xSemaphoreGive(s_log_mtx);
}

// Our outbound message was heard relayed back: count one more repeat
void lora_mesh_log_mark_heard(uint32_t id)
{
    if (s_log_mtx == NULL || id == 0) {
        return; // Store not ready, or no id to match
    }

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    lora_mesh_msg_t *m = mesh_log_find_outbound(id);
    if (m != NULL && m->repeats < UINT8_MAX) { // Saturates at 255
        m->repeats++;
        m->seq = ++s_log_seq; // Bump so the portal re-fetches the entry
    }
    xSemaphoreGive(s_log_mtx);
}

// Update an outbound message's delivery state (ACKed or failed)
void lora_mesh_log_set_delivery(uint32_t id, bool acked, bool failed)
{
    if (s_log_mtx == NULL || id == 0) {
        return; // Store not ready, or no id to match
    }

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    lora_mesh_msg_t *m = mesh_log_find_outbound(id);
    // An end-to-end ACK is final: a later retry timeout can't undo it
    if (m != NULL && !m->acked) {
        bool new_failed = !acked && failed; // failed is ignored when acked
        // Bump seq only on a real change so the portal refetches it
        if (m->acked != acked || m->failed != new_failed) {
            m->acked  = acked;
            m->failed = new_failed;
            m->seq    = ++s_log_seq;
        }
    }
    xSemaphoreGive(s_log_mtx);
}

// Move an outbound entry to a new packet id (a DM retry is a new packet)
void lora_mesh_log_rekey(uint32_t old_id, uint32_t new_id)
{
    if (s_log_mtx == NULL || old_id == 0 || new_id == 0) {
        return; // Store not ready, or an id is missing
    }

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    lora_mesh_msg_t *m = mesh_log_find_outbound(old_id);
    if (m != NULL) {
        m->id  = new_id;
        m->seq = ++s_log_seq; // Portal re-fetches the entry
    }
    xSemaphoreGive(s_log_mtx);
}

// True if one of our outbound messages carries this packet id
bool lora_mesh_log_has_outbound(uint32_t id)
{
    if (s_log_mtx == NULL || id == 0) {
        return false; // Store not ready, or no id to match
    }

    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    bool found = mesh_log_find_outbound(id) != NULL;
    xSemaphoreGive(s_log_mtx);
    return found;
}

// Copy messages newer than the cursor, oldest first, capped to the newest max_out
size_t lora_mesh_get_msgs_since(uint32_t since, lora_mesh_msg_t *out,
                                size_t max_out, uint32_t *newest_seq)
{
    if (newest_seq != NULL) {
        *newest_seq = 0; // Reported when the store isn't up yet
    }
    if (s_log_mtx == NULL) {
        return 0; // Store not initialized yet
    }

    size_t n = 0;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);

    if (newest_seq != NULL) {
        *newest_seq = s_log_seq; // Reported even when nothing qualifies
    }

    // A cursor from an earlier boot almost surely falls below this boot's random base (every
    // entry qualifies) or above s_log_seq (replay the whole window instead of hiding new messages)
    if (since > s_log_seq) {
        since = 0;
    }

    if (out != NULL && max_out > 0) {
        // Oldest -> newest; when more than max_out qualify keep only the newest max_out
        size_t qualify = 0;
        // Pass 1: count entries newer than the cursor
        for (uint8_t i = 0; i < s_log_count; i++) {
            if (s_log[(s_log_head + i) % LORA_MESH_MSG_LOG_CAP].seq > since) {
                qualify++;
            }
        }
        size_t skip = (qualify > max_out) ? qualify - max_out : 0;

        // Pass 2: copy them, skipping the oldest surplus
        for (uint8_t i = 0; i < s_log_count; i++) {
            const lora_mesh_msg_t *m = &s_log[(s_log_head + i) % LORA_MESH_MSG_LOG_CAP];
            if (m->seq <= since) {
                continue;
            }
            if (skip > 0) {
                skip--;
                continue;
            }
            out[n++] = *m;
        }
    }

    xSemaphoreGive(s_log_mtx);
    return n;
}

// ── Node roster ────────────────────────────────────────────────────────────

typedef struct {
    uint32_t key; // 0 = free slot
    char     id[LORA_MESH_ID_MAX + 1]; // Display id string
    char     long_name[LORA_MESH_NAME_MAX + 1]; // "" until known
    char     short_name[LORA_MESH_SHORT_MAX + 1]; // "" until known (MeshCore: role label)
    bool     dm; // Direct messages can be sent to this node
    bool     have_stamp;    // stamp holds the newest accepted announcement stamp
    int8_t   rssi;          // Best seen, INT8_MIN = unknown
    int8_t   snr;           // Best seen, INT8_MIN = unknown
    uint8_t  hops;          // Most recent packet
    uint32_t stamp; // Valid only when have_stamp
    int64_t  last_heard_ms; // esp_timer clock; restored entries may lie before boot (< 0)
} mesh_node_entry_t;

// Written by the protocol RX/run paths, read by the HTTP task
POLYCAST5_USE_PSRAM_BSS static mesh_node_entry_t s_nodes[LORA_MESH_NODE_MAX];
static SemaphoreHandle_t s_nodes_mtx = NULL; // Guards s_nodes; NULL until lora_mesh_store_init()

// Uptime in milliseconds (esp_timer, not wall time)
static int64_t mesh_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

// Slot holding key, or -1. Caller holds s_nodes_mtx
static int mesh_node_find(uint32_t key)
{
    for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
        if (s_nodes[i].key == key) {
            return i;
        }
    }
    return -1;
}

// Free slot, else the least recently heard one. Caller holds s_nodes_mtx
static int mesh_node_victim(void)
{
    int oldest = 0;
    for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
        if (s_nodes[i].key == 0) { // Free slot wins outright
            return i;
        }
        if (s_nodes[i].last_heard_ms < s_nodes[oldest].last_heard_ms) { // Heard longer ago
            oldest = i;
        }
    }
    return oldest;
}

// Reset slot i for key. Caller holds s_nodes_mtx
static mesh_node_entry_t *mesh_node_claim(int i, uint32_t key, const char *id)
{
    mesh_node_entry_t *n = &s_nodes[i];
    memset(n, 0, sizeof(*n)); // Clears names, dm flag, stamp and last-heard
    n->key  = key;
    n->rssi = INT8_MIN; // Unknown until a packet is heard
    n->snr  = INT8_MIN;
    mesh_copy_label(n->id, sizeof(n->id), id);
    return n;
}

// A packet was heard from key: add it if new, keep best signal and latest hops
void lora_mesh_node_seen(uint32_t key, const char *id, int8_t rssi, int8_t snr, uint8_t hops)
{
    if (s_nodes_mtx == NULL || key == 0) {
        return;
    }

    int64_t now = mesh_now_ms();
    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);

    // Existing entry, else a free or least recently heard slot
    int i = mesh_node_find(key);
    mesh_node_entry_t *n = (i >= 0) ? &s_nodes[i] : mesh_node_claim(mesh_node_victim(), key, id);
    if (n->id[0] == '\0') {
        mesh_copy_label(n->id, sizeof(n->id), id); // Restored without an id
    }
    // Best signal seen, latest hops and heard time
    if (rssi > n->rssi) {
        n->rssi = rssi;
    }
    if (snr > n->snr) {
        n->snr = snr;
    }
    n->hops = hops;
    n->last_heard_ms = now; // Puts it last in eviction order

    xSemaphoreGive(s_nodes_mtx);
}

// Set names on an existing roster entry
void lora_mesh_node_set_names(uint32_t key, const char *long_name, const char *short_name)
{
    if (s_nodes_mtx == NULL || key == 0) {
        return;
    }

    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);
    int i = mesh_node_find(key);
    if (i >= 0) {
        // NULL leaves a name as is; "" clears it
        if (long_name != NULL) {
            mesh_copy_label(s_nodes[i].long_name, sizeof(s_nodes[i].long_name), long_name);
        }
        if (short_name != NULL) {
            mesh_copy_label(s_nodes[i].short_name, sizeof(s_nodes[i].short_name), short_name);
        }
    }
    xSemaphoreGive(s_nodes_mtx);
}

// Set the DM-able flag on an existing roster entry
void lora_mesh_node_set_dm(uint32_t key, bool dm)
{
    if (s_nodes_mtx == NULL || key == 0) {
        return;
    }

    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);
    int i = mesh_node_find(key);
    if (i >= 0) {
        s_nodes[i].dm = dm;
    }
    xSemaphoreGive(s_nodes_mtx);
}

// Re-add a node remembered from a previous boot (no signal, heard time from its age)
void lora_mesh_node_restore(uint32_t key, const char *id, const char *long_name,
                            const char *short_name, bool dm, uint32_t age_s)
{
    if (s_nodes_mtx == NULL || key == 0) {
        return;
    }

    int64_t heard = mesh_now_ms() - (int64_t)age_s * 1000; // May lie before boot (negative)
    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);

    int i = mesh_node_find(key);
    mesh_node_entry_t *n = NULL;
    // Known node: take the earlier heard time, fill a missing id
    if (i >= 0) {
        n = &s_nodes[i];
        if (heard < n->last_heard_ms) {
            n->last_heard_ms = heard; // Never look newer than what we already know
        }
        if (n->id[0] == '\0') {
            mesh_copy_label(n->id, sizeof(n->id), id);
        }
    } else { // Not in the roster yet
        int v = mesh_node_victim();
        // Full roster: only displace an entry heard even longer ago
        if (s_nodes[v].key == 0 || s_nodes[v].last_heard_ms < heard) {
            n = mesh_node_claim(v, key, id);
            n->last_heard_ms = heard;
        }
    }
    // Remembered names (empty ones skipped) and the DM flag
    if (n != NULL) {
        if (long_name != NULL && long_name[0] != '\0') {
            mesh_copy_label(n->long_name, sizeof(n->long_name), long_name);
        }
        if (short_name != NULL && short_name[0] != '\0') {
            mesh_copy_label(n->short_name, sizeof(n->short_name), short_name);
        }
        n->dm = dm;
    }

    xSemaphoreGive(s_nodes_mtx);
}

// Long name known for key; false if absent or unnamed
bool lora_mesh_node_get_name(uint32_t key, char *out, size_t cap)
{
    if (s_nodes_mtx == NULL || key == 0 || out == NULL || cap == 0) {
        return false;
    }

    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);
    int i = mesh_node_find(key);
    bool found = (i >= 0 && s_nodes[i].long_name[0] != '\0');
    mesh_copy_label(out, cap, found ? s_nodes[i].long_name : ""); // Empty string when not found
    xSemaphoreGive(s_nodes_mtx);
    return found;
}

// Replay guard for signed announcements: true if stamp beats the last one accepted
bool lora_mesh_node_stamp_newer(uint32_t key, uint32_t stamp)
{
    if (s_nodes_mtx == NULL || key == 0) {
        return true; // Nothing to compare against: accept
    }

    // Keys not in the roster pass and get no entry
    bool newer = true;
    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);
    int i = mesh_node_find(key);
    if (i >= 0) {
        if (s_nodes[i].have_stamp && stamp <= s_nodes[i].stamp) {
            newer = false; // Replay (or stale copy) of an announcement already accepted
        } else {
            // Accept: remember it for the next check
            s_nodes[i].stamp      = stamp;
            s_nodes[i].have_stamp = true;
        }
    }
    xSemaphoreGive(s_nodes_mtx);
    return newer;
}

// Snapshot the roster for the portal, ages computed now
size_t lora_mesh_get_nodes(lora_mesh_node_t *out, size_t max_out)
{
    if (s_nodes_mtx == NULL || out == NULL || max_out == 0) {
        return 0;
    }

    size_t n = 0;
    int64_t now = mesh_now_ms(); // One clock read for every age
    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);

    for (int i = 0; i < LORA_MESH_NODE_MAX && n < max_out; i++) {
        const mesh_node_entry_t *e = &s_nodes[i];
        if (e->key == 0) { // Free slot
            continue;
        }

        lora_mesh_node_t *o = &out[n++];
        o->key = e->key;
        memcpy(o->id, e->id, sizeof(o->id));
        memcpy(o->long_name, e->long_name, sizeof(o->long_name));
        memcpy(o->short_name, e->short_name, sizeof(o->short_name));
        o->dm   = e->dm;
        o->rssi = e->rssi;
        o->snr  = e->snr;
        o->hops = e->hops;

        // Seconds since last heard, clamped to 0..UINT32_MAX
        int64_t age = (now - e->last_heard_ms) / 1000;
        o->age_s = (age <= 0) ? 0 : (age > (int64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)age;
    }

    xSemaphoreGive(s_nodes_mtx);
    return n;
}

// Number of occupied roster slots
size_t lora_mesh_node_count(void)
{
    if (s_nodes_mtx == NULL) {
        return 0;
    }

    size_t c = 0;
    xSemaphoreTake(s_nodes_mtx, portMAX_DELAY);
    for (int i = 0; i < LORA_MESH_NODE_MAX; i++) {
        if (s_nodes[i].key != 0) {
            c++;
        }
    }
    xSemaphoreGive(s_nodes_mtx);
    return c;
}

// ── Outbound text queue ────────────────────────────────────────────────────

static QueueHandle_t s_tx_queue = NULL; // Portal -> protocol run loop; NULL until lora_mesh_store_init()

// Validate and queue one item; text must already be checked non-NULL
static bool mesh_enqueue(uint8_t channel, uint32_t peer_key, const char *text)
{
    // Needs the store, a live session and non-empty text
    if (s_tx_queue == NULL || !lora_mesh_session_active() || text[0] == '\0') {
        return false;
    }

    size_t max = lora_mesh_text_max(channel); // 0 = channel/DMs unavailable
    size_t len = strnlen(text, LORA_MESH_TEXT_MAX + 1); // Stops one past the cap so over-long text is caught
    if (max == 0 || len > max) {
        return false;
    }

    // Items are copied into the queue by value
    lora_mesh_tx_item_t item = { .channel = channel, .peer_key = peer_key };
    memcpy(item.text, text, len);
    item.text[len] = '\0';
    return xQueueSend(s_tx_queue, &item, 0) == pdTRUE; // Never blocks: a full queue fails the send
}

// Queue channel text from the portal
bool lora_mesh_enqueue_text(uint8_t channel, const char *text)
{
    if (text == NULL || channel == LORA_MESH_DM_CHANNEL) { // DMs go through lora_mesh_enqueue_dm()
        return false;
    }
    return mesh_enqueue(channel, 0, text);
}

// Queue a direct message from the portal
bool lora_mesh_enqueue_dm(uint32_t peer_key, const char *text)
{
    if (text == NULL || !lora_mesh_dm_peer_valid(peer_key)) { // Active protocol must be able to DM this peer
        return false;
    }
    return mesh_enqueue(LORA_MESH_DM_CHANNEL, peer_key, text);
}

// Oldest queued text without removing it; the run loop pops it when done with it
bool lora_mesh_tx_peek(lora_mesh_tx_item_t *out)
{
    if (s_tx_queue == NULL || out == NULL) {
        return false;
    }
    return xQueuePeek(s_tx_queue, out, 0) == pdTRUE; // Non-blocking
}

// Drop the oldest queued text (run loop is the sole consumer)
void lora_mesh_tx_pop(void)
{
    if (s_tx_queue == NULL) {
        return;
    }
    lora_mesh_tx_item_t item; // Discarded; the caller already peeked it
    xQueueReceive(s_tx_queue, &item, 0);
}

// Drop every queued text
void lora_mesh_tx_reset(void)
{
    if (s_tx_queue != NULL) {
        xQueueReset(s_tx_queue);
    }
}

// Create the ring/roster mutexes and the TX queue; safe to call more than once
void lora_mesh_store_init(void)
{
    if (s_log_mtx == NULL) {
        // Random per-boot base (< 2^30, no wrap): a page cursor kept across a reboot misses
        // this boot's seq range (odds ~entries/2^30) instead of hiding its first entries
        s_log_seq = esp_random() >> 2;
        s_log_mtx = xSemaphoreCreateMutex();
    }
    if (s_nodes_mtx == NULL) {
        s_nodes_mtx = xSemaphoreCreateMutex();
    }
    if (s_tx_queue == NULL) {
        // Queue control block and storage in PSRAM BSS
        POLYCAST5_USE_PSRAM_BSS static StaticQueue_t s_tx_queue_struct;
        POLYCAST5_USE_PSRAM_BSS static uint8_t s_tx_queue_storage[MESH_TX_QUEUE_LEN * sizeof(lora_mesh_tx_item_t)];
        s_tx_queue = xQueueCreateStatic(MESH_TX_QUEUE_LEN, sizeof(lora_mesh_tx_item_t),
                                        s_tx_queue_storage, &s_tx_queue_struct);
    }

    // Fail loudly at boot rather than NULL-dereference later (matches lora_task)
    configASSERT(s_log_mtx);
    configASSERT(s_nodes_mtx);
    configASSERT(s_tx_queue);
}

// ── Airtime limiter ────────────────────────────────────────────────────────

static portMUX_TYPE s_air_mux = portMUX_INITIALIZER_UNLOCKED; // Guards both bucket arrays
POLYCAST5_USE_PSRAM_BSS static uint32_t s_air_ms[MESH_AIR_BUCKETS];  // Airtime spent in the minute s_air_min[i]
POLYCAST5_USE_PSRAM_BSS static int64_t  s_air_min[MESH_AIR_BUCKETS]; // Absolute minute index of each bucket
static volatile uint8_t s_duty_pct = 0;      // 0 = not loaded yet

// Region duty cycle, read once (the region can only change across a reboot into a mesh)
static uint8_t mesh_duty_pct(void)
{
    uint8_t duty = s_duty_pct;
    if (duty == 0) { // First call: look it up
        duty = lora_region_get_params(lora_pcp_load_region_nvs())->duty_pct;
        if (duty == 0 || duty > 100) { // Missing or invalid: no limit
            duty = 100;
        }
        s_duty_pct = duty; // Cached for later calls
    }
    return duty;
}

// True if a frame of airtime_ms still fits the region's rolling-hour budget
bool lora_mesh_airtime_ok(uint32_t airtime_ms)
{
    uint8_t duty = mesh_duty_pct();
    if (duty >= 100) { // Unlimited region
        return true;
    }

    int64_t now_min = esp_timer_get_time() / MESH_AIR_BUCKET_US; // Absolute minute since boot
    uint64_t used = 0;

    // Sum the buckets from the last 60 minutes
    taskENTER_CRITICAL(&s_air_mux);
    for (int i = 0; i < MESH_AIR_BUCKETS; i++) {
        if (now_min - s_air_min[i] < MESH_AIR_BUCKETS) { // Stale buckets are skipped
            used += s_air_ms[i];
        }
    }
    taskEXIT_CRITICAL(&s_air_mux);

    // duty% of 3 600 000 ms
    uint64_t limit = (uint64_t)duty * 36000u;
    bool ok = used + airtime_ms <= limit;
#ifdef POLYCAST5_DEBUG
    if (!ok) {
        ESP_LOGW(TAG, "Duty cycle: %u ms used + %u ms > %u ms/h (%u%%)",
                 (unsigned)((used > UINT32_MAX) ? UINT32_MAX : used),
                 (unsigned)airtime_ms, (unsigned)limit, (unsigned)duty);
    }
#endif
    return ok;
}

// Charge a transmission's airtime to the current minute's bucket
void lora_mesh_airtime_used(uint32_t airtime_ms)
{
    int64_t now_min = esp_timer_get_time() / MESH_AIR_BUCKET_US; // Absolute minute since boot
    int idx = (int)(now_min % MESH_AIR_BUCKETS); // Ring slot for this minute

    taskENTER_CRITICAL(&s_air_mux);
    if (s_air_min[idx] != now_min) {
        s_air_min[idx] = now_min; // Bucket last used an hour or more ago: restart it
        s_air_ms[idx]  = 0;
    }
    // Add, saturating at UINT32_MAX
    s_air_ms[idx] = (s_air_ms[idx] > UINT32_MAX - airtime_ms) ? UINT32_MAX : s_air_ms[idx] + airtime_ms;
    taskEXIT_CRITICAL(&s_air_mux);
}
