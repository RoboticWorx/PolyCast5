#ifndef LORA_MESH_H
#define LORA_MESH_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "esp_err.h"

#include "sx126x.h"

// ───────────────────────────────────────────────────────────────────────────
// LoRa mesh layer shared by the Meshtastic and MeshCore protocol modules.
//   - Which mesh owns the radio (persisted, applied at boot)
//   - Portal session dispatch to the active protocol
//   - The data plane the web portal reads/writes: message log, node roster,
//     outbound text queue (protocol modules are the only radio producers)
//   - Small text/encoding helpers used by both protocols and the portal
// ───────────────────────────────────────────────────────────────────────────

/**
 * @brief Which LoRa mesh protocol owns the radio.
 *
 * Persisted as a u8 in NVS (mesh_portal/enabled). 0 and 1 predate MeshCore
 * (the old Meshtastic on/off flag), so existing devices keep their setting.
 * APPEND ONLY: never renumber.
 */
typedef enum {
    LORA_MESH_OFF        = 0, // Radio runs PCP (PolyPlugs)
    LORA_MESH_MESHTASTIC = 1, // Meshtastic
    LORA_MESH_MESHCORE   = 2, // MeshCore
    LORA_MESH_MODE_COUNT      // Not a mode; count for range checks
} lora_mesh_mode_t;

/**
 * @brief Mesh mode in effect for this boot.
 *
 * Set once by lora_task from lora_mesh_mode_load_nvs() before the radio is
 * brought up; the LCD page saves a new mode and reboots, so it never changes
 * at runtime. LORA_MESH_OFF means the radio belongs to PCP.
 */
extern volatile lora_mesh_mode_t g_lora_mesh_mode;

/**
 * @brief Load the persisted mesh mode (LORA_MESH_OFF if unset or invalid)
 */
lora_mesh_mode_t lora_mesh_mode_load_nvs(void);

/**
 * @brief Persist the mesh mode (takes effect on the next boot)
 *
 * @param [in] mode Mode to store; out-of-range values are stored as LORA_MESH_OFF
 *
 * @returns ESP error status
 */
esp_err_t lora_mesh_mode_save_nvs(lora_mesh_mode_t mode);

/**
 * @brief Display name of a mode: "Off", "Meshtastic" or "MeshCore" (never NULL)
 */
const char *lora_mesh_mode_name(lora_mesh_mode_t mode);

// ── Session dispatch (to the protocol selected by g_lora_mesh_mode) ────────

/**
 * @brief Portal opened: start continuous RX and queue our announce. No-op when
 *        no mesh is active.
 */
void lora_mesh_listen_start(void);

/**
 * @brief Portal closed (or light sleep): idle the radio and drop unsent text.
 *        Safe to call in any mode.
 */
void lora_mesh_listen_stop(void);

/**
 * @brief Re-arm RX after light sleep if a session is somehow still active.
 *        Safe to call in any mode.
 */
void lora_mesh_resume_rx(void);

/**
 * @brief True while a portal session has the radio listening
 */
bool lora_mesh_session_active(void);

/**
 * @brief Our node id string for the active protocol, e.g. "!a1b2c3d4" (never NULL)
 */
const char *lora_mesh_node_id(void);

/**
 * @brief Largest user text, in bytes, the active protocol can send on @p channel.
 *
 * @param [in] channel Channel slot, or LORA_MESH_DM_CHANNEL for a direct message
 *
 * @returns 0 if @p channel is not a configured channel, DMs are unsupported, or
 *          no mesh is active
 */
size_t lora_mesh_text_max(uint8_t channel);

/**
 * @brief True if the active protocol can send a direct message to @p peer_key
 *        (a roster node with lora_mesh_node_t.dm set)
 */
bool lora_mesh_dm_peer_valid(uint32_t peer_key);

/**
 * @brief Write the active protocol's portal config as one JSON object into @p buf
 *        (schema in the portal design; always NUL-terminated).
 *
 * @returns JSON length (excluding NUL), 0 on failure / no active mesh
 */
size_t lora_mesh_config_json(char *buf, size_t cap);

/**
 * @brief Apply one portal config action (JSON object) to the active protocol.
 *        Persists to NVS and schedules any radio retune on the protocol's own task.
 *
 * @param [in]  json     Request body (need not be NUL-terminated)
 * @param [in]  len      Body length
 * @param [out] resp     Complete JSON response body, always written and
 *                       NUL-terminated: {"ok":true[,...]} or {"ok":false,"err":".."}
 * @param [in]  resp_cap Capacity of @p resp (>= 128)
 *
 * @returns true if applied
 */
bool lora_mesh_config_apply(const char *json, size_t len, char *resp, size_t resp_cap);

/**
 * @brief Wall-clock hint from the portal's browser (Unix seconds). Sets the
 *        system time only if it was never set (no SNTP sync this power cycle).
 */
void lora_mesh_set_time_hint(uint32_t epoch_s);

/**
 * @brief True once the system clock holds a plausible wall-clock time
 */
bool lora_mesh_time_valid(void);

// ── Data plane: message log ────────────────────────────────────────────────

#define LORA_MESH_MSG_LOG_CAP      24  // Ring depth (oldest overwritten)
#define LORA_MESH_TEXT_MAX         200 // Stored/sent text cap in bytes (protocols may allow less)
#define LORA_MESH_NAME_MAX         32  // Sender / node display-name bytes
#define LORA_MESH_SHORT_MAX        8   // Node short-name / role-label bytes
#define LORA_MESH_ID_MAX           12  // Node id string bytes, e.g. "!a1b2c3d4"
#define LORA_MESH_CHANNEL_MAX      8   // Channel slots per protocol (slot 0 = default/primary)
#define LORA_MESH_CHAN_NAME_MAX    31  // Channel name bytes (protocols may allow less)
#define LORA_MESH_DM_CHANNEL       0xFF // Pseudo channel slot: a direct message (peer in from_key)

/**
 * @brief One stored text message (inbound, or our own outbound)
 */
typedef struct {
    uint32_t seq;      // Monotonic store id (0 = unused); bumped when an entry changes
    uint32_t t_s;      // Uptime seconds when logged (later updates keep it)
    uint32_t id;       // Protocol packet id (Meshtastic packet id, MeshCore packet-hash prefix)
    uint32_t from_key; // Inbound: sender key (0 if the protocol carries none). DM: the peer's
                       // key in both directions. Outbound channel message: 0
    char     from[LORA_MESH_NAME_MAX + 1]; // Inbound sender label; DM: peer name ("" if unknown)
    uint8_t  channel;  // Channel slot sent/received on, or LORA_MESH_DM_CHANNEL
    char     ch_name[LORA_MESH_CHAN_NAME_MAX + 1]; // Channel name snapshot at log time ("" for DMs)
    bool     outbound; // True if we sent it
    bool     failed;   // Outbound only: never made it on air, or a DM got no ACK after every retry
    bool     acked;    // Outbound DM only: the peer acknowledged it end to end
    uint8_t  repeats;  // Outbound only: times heard relayed back by the mesh (saturates at 255)
    int8_t   rssi;     // dBm (0 for outbound)
    int8_t   snr;      // dB (0 for outbound)
    uint8_t  hops;     // Hops taken to reach us (0 = direct); inbound only
    char     text[LORA_MESH_TEXT_MAX + 1];
} lora_mesh_msg_t;

/**
 * @brief Append a message to the log. UTF-8-safe truncation to LORA_MESH_TEXT_MAX.
 *
 * @param [in] outbound True for our own message
 * @param [in] from_key Sender key, or the DM peer's key (0 if none)
 * @param [in] from     Sender / DM peer label (NULL or "" for none); truncated to LORA_MESH_NAME_MAX
 * @param [in] channel  Channel slot or LORA_MESH_DM_CHANNEL
 * @param [in] ch_name  Channel name (NULL allowed)
 * @param [in] rssi     dBm
 * @param [in] snr      dB
 * @param [in] hops     Hops taken
 * @param [in] text     Text bytes (not necessarily NUL-terminated)
 * @param [in] len      Text length
 * @param [in] id       Protocol packet id (0 = none; must be unique per outbound message)
 * @param [in] failed   Outbound only: never made it on air
 */
void lora_mesh_log_append(bool outbound, uint32_t from_key, const char *from,
                          uint8_t channel, const char *ch_name,
                          int8_t rssi, int8_t snr, uint8_t hops,
                          const uint8_t *text, size_t len, uint32_t id, bool failed);

/**
 * @brief Our outbound message with packet id @p id was heard relayed back:
 *        bump its repeat count. No-op if not found or @p id is 0.
 */
void lora_mesh_log_mark_heard(uint32_t id);

/**
 * @brief Set the delivery state of our outbound message with packet id @p id
 *        (DM ACK received, or retries exhausted). No-op if not found or @p id is 0.
 *
 * @param [in] id     Packet id given to lora_mesh_log_append()
 * @param [in] acked  True: delivered end to end
 * @param [in] failed True: given up (ignored when @p acked)
 */
void lora_mesh_log_set_delivery(uint32_t id, bool acked, bool failed);

/**
 * @brief Change the packet id stored for an outbound message (a DM retry is a new
 *        packet). No-op if @p old_id is not found or either id is 0.
 */
void lora_mesh_log_rekey(uint32_t old_id, uint32_t new_id);

/**
 * @brief True if an outbound message with packet id @p id is in the log
 */
bool lora_mesh_log_has_outbound(uint32_t id);

/**
 * @brief Copy messages with seq > @p since into @p out, oldest first. If more
 *        than @p max_out qualify only the newest @p max_out are returned. Seqs
 *        start at a random per-boot base, so a cursor from an earlier boot almost
 *        surely lies below it or above the newest seq (treated as 0).
 *
 * @returns number copied
 */
size_t lora_mesh_get_msgs_since(uint32_t since, lora_mesh_msg_t *out,
                                size_t max_out, uint32_t *newest_seq);

// ── Data plane: node roster ────────────────────────────────────────────────

#define LORA_MESH_NODE_MAX 32 // Roster capacity (least recently heard evicted)

/**
 * @brief One heard node (snapshot for the portal)
 */
typedef struct {
    uint32_t key;      // Protocol node key (never 0)
    char     id[LORA_MESH_ID_MAX + 1];           // Display id
    char     long_name[LORA_MESH_NAME_MAX + 1];  // "" until known
    char     short_name[LORA_MESH_SHORT_MAX + 1]; // "" until known (MeshCore: role label)
    bool     dm;       // Direct messages can be sent to this node
    int8_t   rssi;     // Best RSSI seen, dBm
    int8_t   snr;      // Best SNR seen, dB
    uint8_t  hops;     // Hops of the most recent packet
    uint32_t age_s;    // Seconds since last heard
} lora_mesh_node_t;

/**
 * @brief Record a packet heard from @p key (creates the entry, evicting the
 *        least recently heard when full). Keeps the best signal, latest hops.
 *
 * @param [in] key  Node key (0 ignored)
 * @param [in] id   Display id string (used when the entry is created)
 * @param [in] rssi dBm
 * @param [in] snr  dB
 * @param [in] hops Hops taken
 */
void lora_mesh_node_seen(uint32_t key, const char *id, int8_t rssi, int8_t snr, uint8_t hops);

/**
 * @brief Set the names of an existing roster entry (no-op if @p key is absent)
 */
void lora_mesh_node_set_names(uint32_t key, const char *long_name, const char *short_name);

/**
 * @brief Mark whether direct messages can be sent to an existing roster entry
 *        (no-op if @p key is absent)
 */
void lora_mesh_node_set_dm(uint32_t key, bool dm);

/**
 * @brief Insert (or refresh) a node remembered from a previous boot: names, DM
 *        flag and last-heard age, with no signal (rssi/snr = INT8_MIN, which the
 *        portal shows as unknown). Never makes an existing entry look newer.
 *
 * @param [in] age_s Seconds since the node was last heard
 */
void lora_mesh_node_restore(uint32_t key, const char *id, const char *long_name,
                            const char *short_name, bool dm, uint32_t age_s);

/**
 * @brief Copy the long name known for @p key into @p out
 *
 * @returns true if the node is in the roster with a non-empty long name
 */
bool lora_mesh_node_get_name(uint32_t key, char *out, size_t cap);

/**
 * @brief Replay guard for signed announcements: accept @p stamp only if it is
 *        newer than the last one accepted for @p key, then remember it.
 *        Creates no entry; returns true when @p key is not in the roster.
 */
bool lora_mesh_node_stamp_newer(uint32_t key, uint32_t stamp);

/**
 * @brief Copy the roster into @p out (age_s computed now). Thread-safe.
 *
 * @returns number copied
 */
size_t lora_mesh_get_nodes(lora_mesh_node_t *out, size_t max_out);

/**
 * @brief Number of roster entries
 */
size_t lora_mesh_node_count(void);

// ── Data plane: outbound text queue (portal -> active protocol run loop) ────

/**
 * @brief One queued outbound text
 */
typedef struct {
    uint8_t  channel;  // Channel slot, or LORA_MESH_DM_CHANNEL
    uint32_t peer_key; // DM recipient (channel == LORA_MESH_DM_CHANNEL), else 0
    char     text[LORA_MESH_TEXT_MAX + 1];
} lora_mesh_tx_item_t;

/**
 * @brief Queue text for the active protocol to send on @p channel.
 *        Called by the portal (HTTP task).
 *
 * @returns false if no session is active, the channel is not configured, the
 *          text is empty or longer than lora_mesh_text_max(channel), or the
 *          queue is full
 */
bool lora_mesh_enqueue_text(uint8_t channel, const char *text);

/**
 * @brief Queue a direct message to roster node @p peer_key. Called by the portal.
 *
 * @returns false if no session is active, the peer is not DM-able, the text is
 *          empty or longer than lora_mesh_text_max(LORA_MESH_DM_CHANNEL), or the
 *          queue is full
 */
bool lora_mesh_enqueue_dm(uint32_t peer_key, const char *text);

/**
 * @brief Peek the oldest queued text without removing it (protocol run loop)
 */
bool lora_mesh_tx_peek(lora_mesh_tx_item_t *out);

/**
 * @brief Remove the oldest queued text (protocol run loop; sole consumer)
 */
void lora_mesh_tx_pop(void);

/**
 * @brief Drop every queued text
 */
void lora_mesh_tx_reset(void);

/**
 * @brief Create the store's mutexes and queue. Idempotent; called by each
 *        protocol's init before any other store function.
 */
void lora_mesh_store_init(void);

// ── Radio helpers shared by both meshes ────────────────────────────────────

/**
 * @brief RadioLib's automatic low-data-rate-optimisation rule, used by both
 *        Meshtastic and MeshCore: on iff symbol time 2^SF / BW >= 16 ms
 *
 * @returns 1 if LDRO must be on, else 0
 */
uint8_t lora_mesh_ldro(uint8_t sf, uint32_t bw_hz);

/**
 * @brief Map a bandwidth in Hz (62500, 125000, 250000, 500000) to the SX126x enum
 *
 * @returns false if the bandwidth is not one of those four
 */
bool lora_mesh_bw_to_sx126x(uint32_t bw_hz, sx126x_lora_bw_t *out);

/**
 * @brief Regulatory duty-cycle guard over a rolling hour. The limit comes from
 *        the region (lora_region_params_t.duty_pct; 100 = unlimited).
 *
 * @param [in] airtime_ms Airtime of the frame about to be sent
 *
 * @returns true if sending it keeps the rolling-hour airtime within the limit
 */
bool lora_mesh_airtime_ok(uint32_t airtime_ms);

/**
 * @brief Account airtime actually spent on a transmission (call when TX starts)
 */
void lora_mesh_airtime_used(uint32_t airtime_ms);

// ── Helpers ────────────────────────────────────────────────────────────────

/**
 * @brief Largest length <= @p max that does not split a UTF-8 sequence
 */
size_t lora_mesh_utf8_trunc_len(const uint8_t *s, size_t len, size_t max);

/**
 * @brief JSON-escape a NUL-terminated string (no surrounding quotes). Output is
 *        always valid UTF-8: any invalid/overlong/truncated UTF-8 sequence in
 *        @p in (over-the-air text is untrusted) becomes �. Writes at most
 *        out_sz-1 bytes plus NUL; stops early rather than split an escape or a
 *        multi-byte character.
 *
 * @returns bytes written (excluding NUL)
 */
size_t lora_mesh_json_escape(const char *in, char *out, size_t out_sz);

/**
 * @brief Decode standard or URL-safe base64, padding optional, surrounding
 *        whitespace ignored.
 *
 * @returns decoded length, or -1 on malformed input / overflow of @p cap
 */
int lora_mesh_b64_decode(const char *in, uint8_t *out, size_t cap);

/**
 * @brief Encode standard base64 with padding (NUL-terminated)
 *
 * @returns encoded length (excluding NUL), 0 if @p cap is too small
 */
size_t lora_mesh_b64_encode(const uint8_t *in, size_t len, char *out, size_t cap);

/**
 * @brief Decode a hex string (case-insensitive, whitespace ignored)
 *
 * @returns decoded length, or -1 on odd length / bad digit / overflow of @p cap
 */
int lora_mesh_hex_decode(const char *in, uint8_t *out, size_t cap);

/**
 * @brief Encode bytes as lowercase hex (NUL-terminated)
 *
 * @returns encoded length (excluding NUL), 0 if @p cap is too small
 */
size_t lora_mesh_hex_encode(const uint8_t *in, size_t len, char *out, size_t cap);

#endif // LORA_MESH_H
