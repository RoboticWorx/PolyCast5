#include "polycast5_macros.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#include "esp_log.h"

#include "lora_mesh_portal.h"
#include "lora_mesh_portal_html.h" // LORA_MESH_PORTAL_HTML page blob
#include "lora_mesh.h" // active mesh, config surface, message log, node roster, TX queue

#define TAG "MESH_WEB_PORTAL"

// Largest POST bodies accepted
#define MESH_CONFIG_MAX_BODY 1024 // One config action (JSON)
#define MESH_SEND_MAX_BODY   512  // One text message plus slack for trailing whitespace
#define MESH_TIME_MAX_BODY   32   // Decimal Unix seconds

#define MESH_CONFIG_JSON_BUF 6144 // GET /api/config body
#define MESH_CONFIG_RESP_BUF 256  // POST /api/config response

// lora_mesh_json_escape grows one input byte to at most 6 output bytes (\u00XX)
#define MESH_ESC_SIZE(n) ((n) * 6 + 1)
#define MESH_TEXT_ESC    MESH_ESC_SIZE(LORA_MESH_TEXT_MAX)
#define MESH_NAME_ESC    MESH_ESC_SIZE(LORA_MESH_NAME_MAX)
#define MESH_CHAN_ESC    MESH_ESC_SIZE(LORA_MESH_CHAN_NAME_MAX)
#define MESH_SHORT_ESC   MESH_ESC_SIZE(LORA_MESH_SHORT_MAX)
#define MESH_ID_ESC      MESH_ESC_SIZE(LORA_MESH_ID_MAX)

// One /api/messages or /api/nodes object: escaped strings + fixed fields
#define MESH_MSG_OBJ_BUF  (MESH_TEXT_ESC + MESH_NAME_ESC + MESH_CHAN_ESC + 256)
#define MESH_NODE_OBJ_BUF (MESH_ID_ESC + MESH_NAME_ESC + MESH_SHORT_ESC + 192)

// NVS storage for the randomly generated portal password
#define MESH_PORTAL_NS  "mesh_portal" // Also holds the persisted mesh mode (key "enabled")
#define MESH_PORTAL_KEY "pass"

#define MESH_PORTAL_PASS_LEN 12 // Generated password length (chars)

#define MESH_RECV_TIMEOUT_RETRIES 3 // Socket timeouts retried per request body read

static char s_pass[64] = {0}; // Portal Wi-Fi password (NUL-terminated)
static bool s_pass_ready = false; // Set once s_pass is loaded or generated

static httpd_handle_t s_server = NULL; // HTTP server (NULL while stopped)
static esp_netif_t *s_ap_netif = NULL; // Default SoftAP netif (created on start, destroyed on stop)
static char s_ip[16] = "192.168.4.1"; // SoftAP IP shown on the LCD; refreshed on start

/* =============== NVS =============== */

// Persist the randomly generated portal password
static esp_err_t mesh_portal_pass_save_nvs(const char *val)
{
    nvs_handle_t h;

    // Open NVS
    esp_err_t err = nvs_open(MESH_PORTAL_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    // Store the password string
    err = nvs_set_str(h, MESH_PORTAL_KEY, val);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }

    nvs_close(h);
    return err;
}

// Load the previously generated portal password
static esp_err_t mesh_portal_pass_load_nvs(char *out, size_t out_sz)
{
    nvs_handle_t h;

    // Open NVS read-only
    esp_err_t err = nvs_open(MESH_PORTAL_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }

    // Read the saved password
    size_t len = out_sz; // Must include room for '\0'
    err = nvs_get_str(h, MESH_PORTAL_KEY, out, &len);

    nvs_close(h);
    return err;
}

void lora_mesh_portal_pass_init(void)
{
    // Already loaded/generated
    if (s_pass_ready) {
        return;
    }

    // Reuse the saved password if one exists, otherwise generate and persist one
    if (mesh_portal_pass_load_nvs(s_pass, sizeof(s_pass)) == ESP_OK) {
        s_pass_ready = true;

#ifdef POLYCAST5_DEBUG_PASSWORDS
        ESP_LOGI(TAG, "Using pre-set mesh Wi-Fi portal password: '%s'", s_pass);
#endif
        return;
    }

    // Random chars to pick from (omits look-alike characters)
    static const char alphabet[] =
            "ABCDEFGHJKLMNPQRSTUVWXYZ"
            "abcdefghijkmnopqrstuvwxyz"
            "0123456789";

    const size_t N = sizeof(alphabet) - 1; // Alphabet size (excludes the NUL)

    // Create random password
    for (size_t i = 0; i < MESH_PORTAL_PASS_LEN; ++i) {
        uint32_t r = esp_random();
        s_pass[i] = alphabet[r % N];
    }
    s_pass[MESH_PORTAL_PASS_LEN] = '\0';
    s_pass_ready = true;

    // Save that version to NVS
    mesh_portal_pass_save_nvs(s_pass); // Best effort; if it fails a new one is generated next boot

#ifdef POLYCAST5_DEBUG_PASSWORDS
    ESP_LOGW(TAG, "Setting first time mesh Wi-Fi portal password: %s", s_pass);
#endif
}

/* =============== Helpers =============== */

// Handler scratch: PSRAM first (internal RAM is scarce), internal as a fallback
static void *portal_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (p != NULL) ? p : malloc(size);
}

// Send a complete JSON body
static esp_err_t send_json(httpd_req_t *req, const char *json, ssize_t len)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store"); // Live device state; never serve it from browser cache
    return httpd_resp_send(req, json, len);
}

// Send {"ok":false,"err":"<reason>"}; reason is a fixed ASCII literal (no escaping needed).
// status NULL keeps 200 (logical refusal); HTTPD_400 / HTTPD_500 for bad requests / faults.
static esp_err_t send_fail(httpd_req_t *req, const char *status, const char *reason)
{
    char body[96];

    if (status != NULL) {
        httpd_resp_set_status(req, status);
    }

    int n = snprintf(body, sizeof(body), "{\"ok\":false,\"err\":\"%s\"}", reason);
    // Bare refusal if the reason didn't fit
    if (n < 0 || n >= (int)sizeof(body)) {
        return send_json(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    }
    return send_json(req, body, n);
}

// Read a 1..max byte request body into a NUL-terminated heap buffer (caller frees).
// Returns NULL with *reason set on a bad length, OOM or receive failure.
static char *read_body(httpd_req_t *req, size_t max, size_t *out_len, const char **status, const char **reason)
{
    // Copy to int first to keep the length comparisons signed
    int total = (int)req->content_len;
    // Reject empty or oversized bodies
    if (total <= 0) {
        *status = HTTPD_400;
        *reason = "empty";
        return NULL;
    }
    if (total > (int)max) {
        *status = HTTPD_400;
        *reason = "too long";
        return NULL;
    }

    char *buf = (char *)portal_alloc((size_t)total + 1); // +1 for the NUL
    if (buf == NULL) {
        *status = HTTPD_500;
        *reason = "oom";
        return NULL;
    }

    // Receive the full body (httpd may return it in pieces)
    int off = 0;
    int timeouts = 0;
    while (off < total) {
        int r = httpd_req_recv(req, buf + off, total - off);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= MESH_RECV_TIMEOUT_RETRIES) {
            continue; // Retry a socket timeout
        }
        // Connection closed, socket error, or out of timeout retries
        if (r <= 0) {
            free(buf);
            *status = HTTPD_400;
            *reason = "recv";
            return NULL;
        }
        off += r;
    }
    buf[off] = '\0';

    *out_len = (size_t)off;
    return buf;
}

// Strip leading/trailing ASCII blanks/controls in place (UTF-8 bytes are >= 0x80, kept)
static char *trim_ascii(char *s, size_t *len)
{
    // Skip leading blanks/controls
    while (*s != '\0' && (unsigned char)*s <= ' ') {
        s++;
    }

    // Cut trailing blanks/controls
    size_t n = strlen(s);
    while (n > 0 && (unsigned char)s[n - 1] <= ' ') {
        s[--n] = '\0';
    }

    *len = n;
    return s;
}

// Parse a non-empty all-digit decimal no larger than max
static bool parse_dec(const char *s, uint64_t max, uint64_t *out)
{
    uint64_t v = 0;

    if (*s == '\0') {
        return false;
    }

    // Digits only; bail as soon as the value exceeds max
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > max) {
            return false;
        }
    }

    *out = v;
    return true;
}

// Parse exactly 8 hex digits (a 32-bit node key)
static bool parse_hex32(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    size_t i = 0;

    for (; s[i] != '\0'; i++) {
        char c = s[i];
        uint32_t d;

        if (i >= 8) {
            return false; // More than 8 digits
        }
        // Hex digit value (either case)
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A' + 10);
        } else {
            return false;
        }
        v = (v << 4) | d;
    }

    if (i != 8) {
        return false; // Fewer than 8 digits
    }

    *out = v;
    return true;
}

// No '{' / '[' nested inside another (outside strings). cJSON recurses per level on the
// httpd stack, so a deep body overflows it; every config action is one flat object.
static bool json_is_flat(const char *s, size_t len)
{
    int depth = 0;
    bool in_str = false;

    for (size_t i = 0; i < len; i++) {
        char c = s[i];

        if (in_str) {
            if (c == '\\') {
                i++; // The escaped char never ends the string
            } else if (c == '"') {
                in_str = false;
            }
        } else if (c == '"') {
            in_str = true; // Brackets inside strings are ignored
        } else if (c == '{' || c == '[') {
            if (++depth > 1) {
                return false; // Nested object/array
            }
        } else if ((c == '}' || c == ']') && --depth < 0) {
            return false; // Close with no matching open
        }
    }
    return true;
}

/* =============== HTTP handlers =============== */

// GET / - the single-page UI (protocol-agnostic; it reads /api/config)
static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, LORA_MESH_PORTAL_HTML, HTTPD_RESP_USE_STRLEN); // Static page, one send
}

// GET /api/config - the active protocol's settings as one JSON object
static esp_err_t config_get(httpd_req_t *req)
{
    char *buf = (char *)portal_alloc(MESH_CONFIG_JSON_BUF);
    if (buf == NULL) {
        return send_fail(req, HTTPD_500, "oom");
    }

    // Active protocol writes its settings JSON (0 if it overflows or no mesh is active)
    size_t n = lora_mesh_config_json(buf, MESH_CONFIG_JSON_BUF);

    esp_err_t err;
    if (n == 0 || n >= MESH_CONFIG_JSON_BUF) { // Nothing written, or it did not fit
        err = send_fail(req, "503 Service Unavailable", "no mesh");
    } else {
        err = send_json(req, buf, (ssize_t)n);
    }

    free(buf);
    return err;
}

// POST /api/config - one config action; the protocol writes the whole response body
static esp_err_t config_post(httpd_req_t *req)
{
    const char *status = NULL;
    const char *reason = NULL;
    size_t len = 0;

    char *body = read_body(req, MESH_CONFIG_MAX_BODY, &len, &status, &reason);
    if (body == NULL) {
        return send_fail(req, status, reason);
    }
    // Refuse nested JSON before the protocol's cJSON parse sees it
    if (!json_is_flat(body, len)) {
        free(body);
        return send_fail(req, NULL, "bad json");
    }

    // Protocol writes the complete reply into resp, success or not
    char resp[MESH_CONFIG_RESP_BUF];
    resp[0] = '\0';
    (void)lora_mesh_config_apply(body, len, resp, sizeof(resp));
    resp[sizeof(resp) - 1] = '\0'; // Force termination whatever was written
    free(body);

    if (resp[0] == '\0') { // Protocol wrote nothing
        return send_fail(req, NULL, "failed");
    }
    return send_json(req, resp, HTTPD_RESP_USE_STRLEN);
}

// POST /api/send?ch=N | ?dm=XXXXXXXX - raw UTF-8 body is the text. The portal only
// queues it; the active protocol's run loop frames and transmits it.
static esp_err_t send_post(httpd_req_t *req)
{
    // Target: channel slot or DM peer key
    bool dm = false;
    uint8_t channel = 0;
    uint32_t peer = 0;
    bool have_target = false;

    // ?ch=N takes precedence over ?dm=XXXXXXXX
    char qstr[48];
    char val[16];
    if (httpd_req_get_url_query_str(req, qstr, sizeof(qstr)) == ESP_OK) {
        uint64_t ch;
        if (httpd_query_key_value(qstr, "ch", val, sizeof(val)) == ESP_OK) {
            if (parse_dec(val, LORA_MESH_CHANNEL_MAX - 1, &ch)) { // Slot 0..LORA_MESH_CHANNEL_MAX-1
                channel = (uint8_t)ch;
                have_target = true;
            }
        } else if (httpd_query_key_value(qstr, "dm", val, sizeof(val)) == ESP_OK) {
            if (parse_hex32(val, &peer)) { // Peer node key (the roster's "key")
                dm = true;
                have_target = true;
            }
        }
    }
    if (!have_target) { // Missing or malformed ?ch / ?dm
        return send_fail(req, HTTPD_400, "no channel");
    }

    const char *status = NULL;
    const char *reason = NULL;
    size_t raw_len = 0;

    // Read and trim the message text
    char *buf = read_body(req, MESH_SEND_MAX_BODY, &raw_len, &status, &reason);
    if (buf == NULL) {
        return send_fail(req, status, reason);
    }

    size_t len = 0;
    char *text = trim_ascii(buf, &len); // Points into buf

    // Specific refusal reasons first; the enqueue re-checks under the store lock
    size_t max = 0;
    if (len == 0) {
        reason = "empty";
    } else if (!lora_mesh_session_active()) {
        reason = "not listening";
    } else if (dm) {
        if (lora_mesh_dm_peer_valid(peer)) {
            max = lora_mesh_text_max(LORA_MESH_DM_CHANNEL); // 0 if the protocol has no DMs
        }
        if (max == 0) {
            reason = "unknown contact";
        } else if (len > max) {
            reason = "too long";
        } else if (!lora_mesh_enqueue_dm(peer, text)) {
            reason = "busy"; // Queue full, or state changed since the checks above
        }
    } else {
        max = lora_mesh_text_max(channel); // 0 if the slot is not configured
        if (max == 0) {
            reason = "no channel";
        } else if (len > max) {
            reason = "too long";
        } else if (!lora_mesh_enqueue_text(channel, text)) {
            reason = "busy";
        }
    }

    free(buf); // Safe: a queued text was copied into the TX queue

    if (reason != NULL) {
        return send_fail(req, NULL, reason);
    }
    return send_json(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

// POST /api/time - browser clock (decimal Unix seconds); used only if the clock was never set
static esp_err_t time_post(httpd_req_t *req)
{
    const char *status = NULL;
    const char *reason = NULL;
    size_t raw_len = 0;

    char *buf = read_body(req, MESH_TIME_MAX_BODY, &raw_len, &status, &reason);
    if (buf == NULL) {
        return send_fail(req, status, reason);
    }

    size_t len = 0;
    uint64_t epoch = 0;
    bool ok = parse_dec(trim_ascii(buf, &len), UINT32_MAX, &epoch) && epoch != 0; // Digits only, 32-bit, nonzero
    free(buf);

    if (!ok) {
        return send_fail(req, HTTPD_400, "bad time");
    }

    lora_mesh_set_time_hint((uint32_t)epoch); // No-op if the clock is already set or epoch predates 2024
    return send_json(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

// GET /api/messages?since=N - messages with seq > N, oldest first
static esp_err_t messages_get(httpd_req_t *req)
{
    // Optional ?since=N (default 0 = everything stored)
    uint32_t since = 0;
    char qstr[48];
    if (httpd_req_get_url_query_str(req, qstr, sizeof(qstr)) == ESP_OK) {
        char val[16];
        uint64_t v;
        if (httpd_query_key_value(qstr, "since", val, sizeof(val)) == ESP_OK &&
                parse_dec(val, UINT32_MAX, &v)) {
            since = (uint32_t)v;
        }
    }

    // Scratch: log snapshot + escape/object buffers
    lora_mesh_msg_t *msgs = (lora_mesh_msg_t *)portal_alloc(sizeof(*msgs) * LORA_MESH_MSG_LOG_CAP);
    char *etext = (char *)portal_alloc(MESH_TEXT_ESC);
    char *efrom = (char *)portal_alloc(MESH_NAME_ESC);
    char *echn  = (char *)portal_alloc(MESH_CHAN_ESC);
    char *obj   = (char *)portal_alloc(MESH_MSG_OBJ_BUF);
    if (msgs == NULL || etext == NULL || efrom == NULL || echn == NULL || obj == NULL) {
        // Free whichever allocations succeeded (free(NULL) is a no-op)
        free(msgs);
        free(etext);
        free(efrom);
        free(echn);
        free(obj);
        return send_fail(req, HTTPD_500, "oom");
    }

    // Snapshot entries with seq > since; newest becomes the client's next cursor
    uint32_t newest = 0;
    size_t n = lora_mesh_get_msgs_since(since, msgs, LORA_MESH_MSG_LOG_CAP, &newest);
    uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000); // Uptime seconds, same clock as msg t_s

    // Chunked JSON response, never cached
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    // Header chunk (also carries the live node count for the roster badge)
    char eid[MESH_ID_ESC]; // Our node id, JSON-escaped
    lora_mesh_json_escape(lora_mesh_node_id(), eid, sizeof(eid));

    esp_err_t err = ESP_FAIL; // Stays ESP_FAIL if the header does not fit, so no objects are sent
    int olen = snprintf(obj, MESH_MSG_OBJ_BUF, "{\"node\":\"%s\",\"newest\":%u,\"nodes\":%u,\"msgs\":[",
                        eid, (unsigned)newest, (unsigned)lora_mesh_node_count());
    if (olen > 0 && olen < MESH_MSG_OBJ_BUF) {
        err = httpd_resp_send_chunk(req, obj, olen);
    }

    // One chunk per message object; an object that does not fit is skipped, never cut
    bool first = true; // No comma before the first object actually sent
    for (size_t i = 0; i < n && err == ESP_OK; i++) {
        const lora_mesh_msg_t *m = &msgs[i];

        // Escape the string fields (over-the-air text may hold quotes, controls or bad UTF-8)
        lora_mesh_json_escape(m->text, etext, MESH_TEXT_ESC);
        lora_mesh_json_escape(m->from, efrom, MESH_NAME_ESC);
        lora_mesh_json_escape(m->ch_name, echn, MESH_CHAN_ESC);

        olen = snprintf(obj, MESH_MSG_OBJ_BUF,
                        "%s{\"seq\":%u,\"id\":%u,\"fk\":\"%08x\",\"from\":\"%s\",\"ch\":%u,\"chn\":\"%s\"," // fk: sender or DM peer key (0 if none)
                        "\"out\":%s,\"failed\":%s,\"acked\":%s,\"rep\":%u,\"rssi\":%d,\"snr\":%d,\"hops\":%u," // rep: times heard relayed back
                        "\"age\":%u,\"text\":\"%s\"}",
                        first ? "" : ",",
                        (unsigned)m->seq, (unsigned)m->id, (unsigned)m->from_key, efrom,
                        (unsigned)m->channel, echn,
                        m->outbound ? "true" : "false",
                        m->failed ? "true" : "false",
                        m->acked ? "true" : "false",
                        (unsigned)m->repeats, (int)m->rssi, (int)m->snr, (unsigned)m->hops,
                        (unsigned)(now_s - m->t_s), etext); // age: seconds since logged
        if (olen <= 0 || olen >= MESH_MSG_OBJ_BUF) {
            continue;
        }
        err = httpd_resp_send_chunk(req, obj, olen);
        first = false;
    }

    // Footer + terminate the chunked response (best-effort on prior error)
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, "]}", 2);
    }
    httpd_resp_send_chunk(req, NULL, 0);

    // Release scratch
    free(msgs);
    free(etext);
    free(efrom);
    free(echn);
    free(obj);
    return err;
}

// GET /api/nodes - roster of heard nodes (client sorts by most recently heard)
static esp_err_t nodes_get(httpd_req_t *req)
{
    // Scratch: roster snapshot + escape/object buffers
    lora_mesh_node_t *nodes = (lora_mesh_node_t *)portal_alloc(sizeof(*nodes) * LORA_MESH_NODE_MAX);
    char *eid = (char *)portal_alloc(MESH_ID_ESC);
    char *el  = (char *)portal_alloc(MESH_NAME_ESC);
    char *es  = (char *)portal_alloc(MESH_SHORT_ESC);
    char *obj = (char *)portal_alloc(MESH_NODE_OBJ_BUF);
    if (nodes == NULL || eid == NULL || el == NULL || es == NULL || obj == NULL) {
        // Free whichever allocations succeeded (free(NULL) is a no-op)
        free(nodes);
        free(eid);
        free(el);
        free(es);
        free(obj);
        return send_fail(req, HTTPD_500, "oom");
    }

    size_t n = lora_mesh_get_nodes(nodes, LORA_MESH_NODE_MAX); // Snapshot (age_s computed now)

    // Chunked JSON response, never cached
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send_chunk(req, "{\"nodes\":[", 10); // Header chunk (10 = its length)

    // One chunk per node object; an object that does not fit is skipped
    bool first = true;
    for (size_t i = 0; i < n && err == ESP_OK; i++) {
        const lora_mesh_node_t *nd = &nodes[i];

        // Escape the string fields (names arrive over the air)
        lora_mesh_json_escape(nd->id, eid, MESH_ID_ESC);
        lora_mesh_json_escape(nd->long_name, el, MESH_NAME_ESC);
        lora_mesh_json_escape(nd->short_name, es, MESH_SHORT_ESC);

        int olen = snprintf(obj, MESH_NODE_OBJ_BUF,
                            "%s{\"id\":\"%s\",\"key\":\"%08x\",\"long\":\"%s\",\"short\":\"%s\",\"dm\":%s," // key: /api/send?dm= target
                            "\"rssi\":%d,\"snr\":%d,\"hops\":%u,\"age\":%u}",
                            first ? "" : ",",
                            eid, (unsigned)nd->key, el, es, nd->dm ? "true" : "false",
                            (int)nd->rssi, (int)nd->snr, (unsigned)nd->hops, (unsigned)nd->age_s);
        if (olen <= 0 || olen >= MESH_NODE_OBJ_BUF) {
            continue;
        }
        err = httpd_resp_send_chunk(req, obj, olen);
        first = false;
    }

    // Footer + end of the chunked response
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, "]}", 2);
    }
    httpd_resp_send_chunk(req, NULL, 0);

    // Release scratch
    free(nodes);
    free(eid);
    free(el);
    free(es);
    free(obj);
    return err;
}

/* ========== HTTP server bootstrap ========== */

// Start the embedded HTTP server and register endpoints
static httpd_handle_t start_http(void)
{
    // Configure default
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 10; // 7 registered
    cfg.stack_size = 8192; // Config POST runs the protocol's cJSON parse on this stack
    cfg.lru_purge_enable = true; // Polling browsers hold keep-alive sockets; recycle the oldest when full

    // Start HTTP
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        return NULL;
    }

    // Endpoints the page uses
    static const httpd_uri_t uris[] = {
        {.uri = "/",             .method = HTTP_GET,  .handler = root_get},
        {.uri = "/api/config",   .method = HTTP_GET,  .handler = config_get},
        {.uri = "/api/config",   .method = HTTP_POST, .handler = config_post},
        {.uri = "/api/send",     .method = HTTP_POST, .handler = send_post},
        {.uri = "/api/time",     .method = HTTP_POST, .handler = time_post},
        {.uri = "/api/messages", .method = HTTP_GET,  .handler = messages_get},
        {.uri = "/api/nodes",    .method = HTTP_GET,  .handler = nodes_get},
    };

    // Register all; any failure stops the server
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        if (httpd_register_uri_handler(srv, &uris[i]) != ESP_OK) {
#ifdef POLYCAST5_DEBUG
            ESP_LOGE(TAG, "register %s failed", uris[i].uri);
#endif
            httpd_stop(srv);
            return NULL;
        }
    }

    return srv;
}

/* ========== Portal management ========== */

esp_err_t lora_mesh_portal_start(void)
{
    // Only a running mesh has a portal
    lora_mesh_mode_t mode = g_lora_mesh_mode;
    if (mode != LORA_MESH_MESHTASTIC && mode != LORA_MESH_MESHCORE) {
        return ESP_ERR_INVALID_STATE;
    }

    // If already running, do nothing
    if (s_server != NULL) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGW(TAG, "Portal already running at http://%s", s_ip);
#endif
        return ESP_OK;
    }

    // Make sure the password is available (no-op if already loaded)
    lora_mesh_portal_pass_init();

    // Create default AP netif if needed
    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if (s_ap_netif == NULL) {
            return ESP_FAIL;
        }
    }

    // Init Wi-Fi (tolerate "already init" state)
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&wcfg);
    if ((err != ESP_OK) && (err != ESP_ERR_WIFI_INIT_STATE) && (err != ESP_ERR_INVALID_STATE)) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
#endif
        return err;
    }

    // Keep config in RAM so nothing persists accidentally
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM); // Not restored on stop; STA join/forget force FLASH themselves
    if (err != ESP_OK) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGE(TAG, "esp_wifi_set_storage failed: %s", esp_err_to_name(err));
#endif
        return err;
    }

    // Configure SoftAP (SSID names the active mesh)
    const char *ssid = lora_mesh_portal_get_ssid();
    wifi_config_t ap = {0};
    size_t ssid_len = strlen(ssid);
    if (ssid_len > sizeof(ap.ap.ssid)) { // Clamp to the 32-byte field (ssid_len set, so no NUL needed)
        ssid_len = sizeof(ap.ap.ssid);
    }
    memcpy(ap.ap.ssid, ssid, ssid_len);
    ap.ap.ssid_len = (uint8_t)ssid_len;
    strcpy((char *)ap.ap.password, s_pass); // s_pass[64] always fits password[64]
    ap.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK; // WPA/WPA2-Personal with the generated password
    ap.ap.max_connection = 4; // Max stations at once
    ap.ap.channel = 1; // Fixed Wi-Fi channel

    // AP-only mode, then apply the AP config
    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGE(TAG, "esp_wifi_set_mode failed: %s", esp_err_to_name(err));
#endif
        return err;
    }

    err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(err));
#endif
        return err;
    }

    // Start Wi-Fi
    err = esp_wifi_start();
    if ((err != ESP_OK) && (err != ESP_ERR_INVALID_STATE)) {
        return err;
    }

    // Cache AP IP (usually 192.168.4.1)
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(s_ap_netif, &ip) == ESP_OK) {
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ip.ip));
    }

    // Bring up HTTP server and register endpoints
    s_server = start_http();
    if (s_server == NULL) {
#ifdef POLYCAST5_DEBUG
        ESP_LOGE(TAG, "start_http failed");
#endif
        (void)lora_mesh_portal_stop(); // Tear down the SoftAP we just brought up
        return ESP_FAIL;
    }

#ifdef POLYCAST5_DEBUG
    ESP_LOGI(TAG, "Portal running at http://%s (SSID: %s)", s_ip, ssid);
#endif

    return ESP_OK;
}

esp_err_t lora_mesh_portal_stop(void)
{
    // Stop the HTTP server (no more API requests)
    if (s_server != NULL) {
        httpd_stop(s_server);
        s_server = NULL;
    }

    esp_err_t err = esp_wifi_stop(); // Result superseded below; teardown continues regardless

    // Fully detach Wi-Fi from any interface
    err = esp_wifi_set_mode(WIFI_MODE_NULL);

    // Destroy the SoftAP netif; start recreates it
    if (s_ap_netif) {
        esp_netif_destroy_default_wifi(s_ap_netif); // Destroys handlers and netif
        s_ap_netif = NULL;
    }

    // Everything else needs station mode
    err = esp_wifi_set_mode(WIFI_MODE_STA);

    return err;
}

const char *lora_mesh_portal_get_ip(void)
{
    return s_ip; // 192.168.4.1 until a start reads the real AP address
}

const char *lora_mesh_portal_get_ssid(void)
{
    // MeshCore's SSID, otherwise Meshtastic's (also when no mesh is active)
    return (g_lora_mesh_mode == LORA_MESH_MESHCORE) ? LORA_MESH_PORTAL_SSID_MESHCORE
                                                     : LORA_MESH_PORTAL_SSID_MESHTASTIC;
}

const char *lora_mesh_portal_get_pass(void)
{
    // Ensure the password is populated even if the getter is called before init
    if (!s_pass_ready) {
        lora_mesh_portal_pass_init();
    }

    return s_pass;
}
