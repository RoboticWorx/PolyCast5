#ifndef LORA_MESHTASTIC_H
#define LORA_MESHTASTIC_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "sx126x.h"
#include "lora_pcp.h" // lora_region_t + lora_region_get_params()

// ───────────────────────────────────────────────────────────────────────────
// Meshtastic interop: modem presets, primary + secondary channels (custom
// names and PSKs), broadcast text + NodeInfo. Never relays (CLIENT_MUTE).
// Wire format lives in lora_meshtastic_wire.c; constants verified against
// meshtastic/firmware (see components/lora/LORA-PROTOCOLS.md §2):
//   PHY      preset table (MeshRadio.h), auto LDRO, sync 0x2B, preamble 16
//   freq     slot = djb2(primary name or preset display name) % numSlots,
//            or the 1-based frequency-slot pin (RadioInterface.cpp)
//   channel  hash = xorHash(name) ^ xorHash(expanded psk)  (Channels.cpp)
//   crypto   AES-128/256-CTR, nonce = packetId(8 LE)|from(4 LE)|0..0
// ───────────────────────────────────────────────────────────────────────────

#define MESHTASTIC_SYNC_WORD     0x2B // -> SX126x sync regs 0x0740/0x0741 = 0x24/0xB4 (matches RadioLib)
#define MESHTASTIC_PREAMBLE_SYMB 16   // symbols (all sub-GHz presets)

/**
 * @brief Fill SX126x modem/packet params, RF frequency and sync word for the
 *        persisted preset, primary channel and frequency-slot pin in @p region
 *        (falls back to LongFast if the stored preset is not legal there).
 *        Called by lora_task during radio bring-up.
 */
void lora_meshtastic_get_radio_params(sx126x_mod_params_lora_t *mod,
                                      sx126x_pkt_params_lora_t *pkt,
                                      uint32_t *freq_hz, uint8_t *sync_word,
                                      lora_region_t region);

/**
 * @brief Derive our node number from the MAC, create mutexes, load preset and
 *        channels from NVS. Idempotent.
 */
void lora_meshtastic_init(void);

/**
 * @brief Meshtastic main loop on lora_task: queued text TX, NodeInfo announce,
 *        radio retunes, TX watchdog. Never returns.
 */
void lora_meshtastic_run(void);

/**
 * @brief Re-arm continuous RX after light sleep if a session is still active
 */
void lora_meshtastic_resume_rx(void);

/**
 * @brief Portal opened: start continuous RX and queue a NodeInfo announce
 */
void lora_meshtastic_listen_start(void);

/**
 * @brief Portal closed: idle the radio to standby and drop unsent text
 */
void lora_meshtastic_listen_stop(void);

/**
 * @brief True while a portal session has the radio listening
 */
bool lora_meshtastic_session_active(void);

/**
 * @brief Handle a LoRa DIO1 IRQ while in Meshtastic mode (LoRa event-handler task)
 *
 * @param [in] irq_flags Raw SX126X_IRQ_* flags read from the radio
 */
void lora_meshtastic_handle_irq(uint16_t irq_flags);

/**
 * @brief Our 32-bit node number (0 until lora_meshtastic_init())
 */
uint32_t lora_meshtastic_node_num(void);

/**
 * @brief Our node id string, e.g. "!a1b2c3d4" (never NULL)
 */
const char *lora_meshtastic_node_id(void);

/**
 * @brief Max user text bytes for @p channel; 0 if not configured (DMs unsupported)
 */
size_t lora_meshtastic_text_max(uint8_t channel);

/**
 * @brief Portal GET /api/config body (see lora_mesh.h)
 */
size_t lora_meshtastic_config_json(char *buf, size_t cap);

/**
 * @brief Portal POST /api/config action (see lora_mesh.h)
 */
bool lora_meshtastic_config_apply(const char *json, size_t len, char *resp, size_t resp_cap);

#endif // LORA_MESHTASTIC_H
