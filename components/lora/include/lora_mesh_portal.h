#ifndef LORA_MESH_PORTAL_H
#define LORA_MESH_PORTAL_H

#include <stdbool.h>

#include "esp_err.h"

// Wi-Fi SoftAP + HTTP chat/config portal for whichever LoRa mesh is active
// (Meshtastic or MeshCore). The page is protocol-agnostic: it reads
// /api/config and talks to the shared data plane in lora_mesh.h.

#define LORA_MESH_PORTAL_SSID_MESHTASTIC "PolyCast5-Meshtastic"
#define LORA_MESH_PORTAL_SSID_MESHCORE   "PolyCast5-MeshCore"

/**
 * @brief Loads (or first-time generates and saves) the random Wi-Fi portal password
 *
 * Call once at startup so the password is ready before the LCD displays it. Safe to
 * call more than once; subsequent calls are no-ops once the password is in memory.
 */
void lora_mesh_portal_pass_init(void);

/**
 * @brief Starts the SoftAP and HTTP server for the active mesh's web portal
 *
 * @returns ESP error status (ESP_ERR_INVALID_STATE if no mesh is active)
 */
esp_err_t lora_mesh_portal_start(void);

/**
 * @brief Stops the SoftAP and HTTP server for the mesh web portal
 *
 * @returns ESP error status
 */
esp_err_t lora_mesh_portal_stop(void);

/**
 * @brief Gets the current web portal IP
 *
 * @returns Web portal IP string
 */
const char *lora_mesh_portal_get_ip(void);

/**
 * @brief Gets the SSID for the active mesh's web portal
 *
 * @returns SSID string (the Meshtastic SSID when no mesh is active)
 */
const char *lora_mesh_portal_get_ssid(void);

/**
 * @brief Gets the password for the mesh web portal
 *
 * @returns Password string
 */
const char *lora_mesh_portal_get_pass(void);

#endif // LORA_MESH_PORTAL_H
