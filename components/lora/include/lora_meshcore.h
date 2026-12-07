#ifndef LORA_MESHCORE_H
#define LORA_MESHCORE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "sx126x.h"
#include "lora_pcp.h" // lora_region_t

// ───────────────────────────────────────────────────────────────────────────
// MeshCore client (companion-equivalent; never repeats).
// Wire format lives in lora_meshcore_wire.c; this module owns identity, config,
// radio, RX queue, run loop and the portal config surface.
//   PHY   sync word 0x12 (regs 0x0740/0x0741 = 0x14/0x24), preamble 32 if SF <= 8
//         else 16, explicit header, CRC on, IQ standard, auto LDRO
//   Text  Public / hashtag / private channels (GRP_TXT, AES-128-ECB + 2-byte HMAC)
//         and direct messages (TXT_MSG over Ed25519->X25519 ECDH, ACK / PATH return)
//   Ident Ed25519 (orlp, 64-byte expanded private key), signed ADVERTs
// See components/lora/LORA-PROTOCOLS.md §3 for the full spec.
// ───────────────────────────────────────────────────────────────────────────

/**
 * @brief Fill SX126x modem/packet params, RF frequency and sync word for the
 *        persisted MeshCore radio config (falls back to the region's default
 *        preset if the stored config is missing or not legal in @p region).
 *        Called by lora_task during radio bring-up.
 */
void lora_meshcore_get_radio_params(sx126x_mod_params_lora_t *mod,
                                    sx126x_pkt_params_lora_t *pkt,
                                    uint32_t *freq_hz, uint8_t *sync_word,
                                    lora_region_t region);

/**
 * @brief Create mutexes/queues and load config, identity and channels from NVS.
 *        Idempotent.
 */
void lora_meshcore_init(void);

/**
 * @brief MeshCore main loop on lora_task: RX processing (decode, verify, ACK),
 *        TX of queued text, adverts, DM retries, radio retunes. Never returns.
 */
void lora_meshcore_run(void);

/**
 * @brief Handle a DIO1 IRQ in MeshCore mode (LoRa event-handler task). Only
 *        copies a received frame into the RX queue and re-arms RX; all decoding
 *        happens in lora_meshcore_run().
 *
 * @param [in] irq_flags Raw SX126X_IRQ_* flags read from the radio
 */
void lora_meshcore_handle_irq(uint16_t irq_flags);

/**
 * @brief Portal opened: start continuous RX; queue a zero-hop advert (rate-limited)
 */
void lora_meshcore_listen_start(void);

/**
 * @brief Portal closed: idle the radio, drop unsent text and pending DM retries
 */
void lora_meshcore_listen_stop(void);

/**
 * @brief Re-arm continuous RX after light sleep if a session is still active
 */
void lora_meshcore_resume_rx(void);

/**
 * @brief True while a portal session has the radio listening
 */
bool lora_meshcore_session_active(void);

/**
 * @brief Our node id: first 4 bytes of our public key as 8 lowercase hex chars
 *        ("" until the identity exists; never NULL)
 */
const char *lora_meshcore_node_id(void);

/**
 * @brief Max user text bytes for @p channel (LORA_MESH_DM_CHANNEL for DMs);
 *        0 if the channel is not configured
 */
size_t lora_meshcore_text_max(uint8_t channel);

/**
 * @brief True if @p peer_key is a known contact we can DM
 */
bool lora_meshcore_dm_peer_valid(uint32_t peer_key);

/**
 * @brief Portal GET /api/config body (see lora_mesh.h)
 */
size_t lora_meshcore_config_json(char *buf, size_t cap);

/**
 * @brief Portal POST /api/config action (see lora_mesh.h)
 */
bool lora_meshcore_config_apply(const char *json, size_t len, char *resp, size_t resp_cap);

#endif // LORA_MESHCORE_H
