#ifndef LORA_MESH_PORTAL_HTML_H
#define LORA_MESH_PORTAL_HTML_H

// Single-page UI served by the LoRa mesh web portal (lora_mesh_portal_html.c).
// One static page for both meshes: it reads /api/config and adapts to the
// active protocol (Meshtastic or MeshCore).
extern const char LORA_MESH_PORTAL_HTML[];

#endif // LORA_MESH_PORTAL_HTML_H
