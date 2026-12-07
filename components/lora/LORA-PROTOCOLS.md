# PolyCast5 LoRa Protocols

The PolyCast5 radio (SX1262) speaks **three mutually exclusive LoRa protocols**, chosen
at boot. This document is the reference for all three:

1. **PCP** - the *Poly Cipher Protocol*, PolyCast5's own private protocol for
   controlling PolyPlug outlets.
2. **Meshtastic** - the public, open-source mesh-messaging protocol. §2 documents
   the **base-truth spec** that any Meshtastic-compatible device must
   match on the air, independent of PolyCast5.
3. **MeshCore** - a second, independent open-source mesh-messaging protocol built
   around dedicated repeaters. §3 documents its **base-truth spec** for a client
   (companion) device, independent of PolyCast5.

§4 describes how PolyCast5 implements the two meshes: the shared layer, the web
portal, threading, persistence, and what is deliberately left out.

---

## TL;DR - PCP vs. Meshtastic vs. MeshCore

|                   | **PCP** (Poly Cipher Protocol)                     | **Meshtastic** (LongFast public channel)                                    | **MeshCore** (client role)                                                                     |
|-------------------|----------------------------------------------------|-----------------------------------------------------------------------------|------------------------------------------------------------------------------------------------|
| **What it is**    | PolyCast5's private point-to-point control link    | Open-source long-range mesh text protocol                                   | Open-source lightweight mesh for chat and direct messages                                      |
| **Talks to**      | PolyPlug smart outlets (paired to this device)     | Any Meshtastic node/phone in range                                          | MeshCore companions (phones) and repeaters in range                                            |
| **Goal**          | Send a command, get a confirmed ACK back           | Broadcast text/telemetry across a multi-hop mesh                            | Channel chat plus end-to-end ACKed direct messages                                             |
| **Frequency**     | Per-region band center, user-selectable (§1.2.1)   | Per-region slot from preset + primary channel name, or a pinned slot (§2.2) | Per-region community preset, or a custom channel (§3.2)                                        |
| **PHY**           | SF7–SF12 (user-selectable) · BW 125 kHz · CR 4/5   | Modem preset (§2.1); default LongFast SF11 · BW 250 kHz · CR 4/5            | Per preset, e.g. USA SF7 · BW 62.5 kHz · CR 4/5                                                |
| **Sync word**     | `0x62` (private)                                   | `0x2B` (the Meshtastic network-wide value)                                  | `0x12` (RadioLib "private", registers `0x14 0x24`)                                             |
| **Crypto**        | AES-128-**CCM** (authenticated, per-pair key)      | AES-128/256-**CTR** (channel PSK, no per-packet auth)                       | AES-128-**ECB** + 2-byte HMAC (channel key, or per-contact X25519 key); Ed25519-signed adverts |
| **Framing**       | Fixed binary structs                               | 16-byte header + protobuf payload                                           | 1-byte header + hop path + binary payload                                                      |
| **Addressing**    | Per-plug AES key (the `Index` byte is the command) | 32-bit node numbers, broadcast or unicast                                   | Ed25519 public keys (1-byte key hash on air)                                                   |
| **Delivery**      | Explicit ACK packet with matching msg-id + retries | Implicit ACK (hearing your packet rebroadcast)                              | Channels: none; DMs: explicit 4-byte ACK + retries                                             |
| **Mesh/relaying** | None - direct link only                            | Flood routing with a hop limit                                              | Flood via dedicated repeaters that record the path, then source-routed direct                  |

**Why three protocols?** PCP is optimized for a *reliable, authenticated, private*
command channel to hardware you own. Meshtastic and MeshCore are both optimized for
*interoperable, long-range* messaging with strangers' nodes, but they are separate
ecosystems: Meshtastic floods every packet through every node, while MeshCore leaves
relaying to dedicated repeaters and learns direct routes for private messages. The
three share nothing on the air - each has its own sync word (`0x62` / `0x2B` / `0x12`),
and usually its own frequency, modulation and crypto - so a PolyPlug never hears a
mesh packet and neither mesh hears the other.

### How PolyCast5 switches between them

The mode is one persisted NVS byte, `mesh_portal/enabled`: **0** = Off (the radio runs
PCP), **1** = Meshtastic, **2** = MeshCore. Values 0 and 1 are the old Meshtastic on/off
flag, so existing devices keep their setting; the enum (`lora_mesh_mode_t` in
[`lora_mesh.h`](include/lora_mesh.h)) is append-only. [`lora_task_create()`](src/lora_task.c)
reads it once into `g_lora_mesh_mode` before the task is created (MeshCore gets a larger
stack, §4.5). The **entire PHY** (frequency, sync word, SF/BW/CR, LDRO, preamble, packet
params) is selected from that one value *before* the radio is brought up, and the LoRa
event-handler task routes every DIO1 interrupt to the matching handler.

The mode is picked on the LCD under **LoRa → Mesh: <mode>** (the button shows the saved mode). SELECT cycles a pill through
*Off / MeshCore / Meshtastic*; once the choice differs from the saved mode the hint reads
"Press RIGHT to confirm.", and RIGHT writes the byte and **reboots** ("Saving config...
Device will restart."). The switch is therefore atomic - there is never a moment where
one protocol's logic touches a radio configured for another. While a mesh is on, every
PCP entry point (PolyPlug control, pairing, hotkeys) is disabled in the UI ("LoRa mesh
must be disabled first!"). With a mesh on, opening the same page starts that mesh's
Wi-Fi chat/config portal and its radio session (§4.4); the radio idles in standby
otherwise.

---

## 1. PCP - Poly Cipher Protocol

PolyCast5's private protocol for commanding **PolyPlugs** (LoRa smart outlets).
It is a one-to-many control link: the PolyCast5 is the controller, each PolyPlug
is a receiver addressed by an `index`.

### 1.1 Purpose & model

- The controller sends an **encrypted command** ("turn plug 2 on", or run a named
  instruction) and waits for an **encrypted ACK** carrying the same message id.
- If no valid ACK arrives within the RX window, the command is **retried** (up to
  `MAX_RETRIES`), then abandoned.
- Every command carries a **monotonic message id** (persisted to NVS) so a receiver
  can reject replays.

### 1.2 Radio / PHY parameters

| Parameter        | Value                                         |
|------------------|-----------------------------------------------|
| Frequency        | **Per-region band center** (see §1.2.1)        |
| Sync word        | **0x62** (private, not the Meshtastic value)   |
| Spreading factor | **SF7** default, user-selectable **SF7–SF12**  |
| Bandwidth        | **125 kHz**                                    |
| Coding rate      | **4/5**                                         |
| Preamble         | **12 symbols**                                 |
| Header           | Explicit                                       |
| CRC              | On                                             |
| IQ               | Normal                                         |
| LDRO             | On automatically for SF11/SF12 (`SF > 10`)     |
| TX power         | 22 dBm                                          |

The spreading factor is stored in NVS (`lora_cfg/sf`) and applied at boot; changing
it reboots the device and requires re-pairing plugs (they must use the same SF).

The **region** is likewise stored in NVS (`lora_cfg/region`) and applied at boot. It selects
the PCP carrier, the Meshtastic LongFast slot, *and* the SX1262 image-calibration band (see
§1.2.1) so image rejection matches the operating band. Changing region reboots the device and
requires re-pairing plugs — the region byte rides the ESP-NOW key-sync frame alongside the SF
byte, so plugs switch to the same RF band. The region enum is **append-only** so the byte stays
wire-compatible with existing PolyPlugs.

### 1.2.1 Region table

One row per `lora_region_t` (the code equivalent lives in
[`lora_pcp.c`](src/lora_pcp.c) as `region_params[]`). Band definitions mirror
meshtastic/firmware `RadioInterface.cpp`; every band sits inside the M620720
antenna's 863-928 MHz range (CN 470 and EU 433 are outside it and therefore
unsupported). The PCP carrier is the band center; the LongFast slot derivation
is in §2.2 (`n` = channel count, `slot` = `djb2("LongFast") % n`).

| Region | Legal band (MHz)              | PCP carrier | LongFast slot | LongFast freq | Image-cal band |
|--------|-------------------------------|-------------|---------------|---------------|----------------|
| US     | 902-928                       | 915.0 MHz   | n=104, 19     | 906.875 MHz   | 902-928 MHz    |
| EU     | 869.4-869.65 sub-band         | 869.5 MHz   | n=1, 0        | 869.525 MHz   | 863-870 MHz    |
| ANZ    | 915-928                       | 921.5 MHz   | n=52, 19      | 919.875 MHz   | 902-928 MHz    |
| IN     | 865-867                       | 866.0 MHz   | n=8, 3        | 865.875 MHz   | 863-870 MHz    |
| KR     | 920-923                       | 921.5 MHz   | n=12, 11      | 922.875 MHz   | 902-928 MHz    |
| JP     | 920.5-923.5                   | 922.0 MHz   | n=12, 11      | 923.375 MHz   | 902-928 MHz    |
| TW     | 920-925                       | 922.5 MHz   | n=20, 15      | 923.875 MHz   | 902-928 MHz    |
| RU     | 868.7-869.2                   | 868.95 MHz  | n=2, 1        | 869.075 MHz   | 863-870 MHz    |
| TH     | 920-925                       | 922.5 MHz   | n=20, 15      | 923.875 MHz   | 902-928 MHz    |
| SG     | 917-925 (Meshtastic `SG_923`) | 921.0 MHz   | n=32, 3       | 917.875 MHz   | 902-928 MHz    |
| MY     | 919-924 (Meshtastic `MY_919`) | 921.5 MHz   | n=20, 15      | 922.875 MHz   | 902-928 MHz    |

TW and TH share the same 920-925 MHz band, so their identical frequencies are
intentional — they are distinct regulatory labels, not a copy-paste error.

The EU carrier sits in the **869.4-869.65 MHz** high-power sub-band (ETSI EN 300 220 allows
500 mW / 27 dBm at 10% duty), so PCP's 22 dBm TX stays within the EU limit — the 25 mW-limited
868.0-868.6 MHz sub-band would not.

> **TX power disclaimer:** TX power is fixed at **22 dBm** in every region. Several
> regions legally allow less (e.g. Japan under ARIB STD-T108, Korea, Russia, and the
> EU outside the 869.4-869.65 sub-band) and/or impose duty-cycle limits. Selecting
> the region that matches your location and complying with local power and duty-cycle
> rules is the user's responsibility.

### 1.3 Security model

- **Cipher:** AES-128-CCM (via the PSA crypto API) with a **4-byte MIC** (shortened
  authentication tag). CCM gives both confidentiality *and* authentication - a
  tampered or wrong-key packet fails to decrypt and is dropped.
- **Key:** a random **16-byte** key generated on the PolyCast5. During pairing it is
  distributed to each PolyPlug **over ESP-NOW** (not over LoRa), so the LoRa link
  never carries the key.
- **Nonce:** a fresh **random 13-byte** nonce per transmission, prepended in the
  clear (CCM needs the nonce to decrypt; it is not secret).
- **Replay protection:** the `msg_id` counter is monotonic and persisted, so a
  receiver rejects any id it has already seen.

### 1.4 Packet formats

All multi-byte integers are the on-wire layout of the packed C structs
([`lora_pcp.h`](include/lora_pcp.h)). Ciphertext length equals plaintext length
(CCM is a stream construction - no block padding).

**Command packet - 55 bytes on air**

```
┌───────────────┬──────────────────────────────────────────────┬────────────┐
│  Nonce (13B)  │            AES-CCM Ciphertext (38B)          │  MIC (4B)  │
│   random      ├──────┬──────────┬───────┬────────────────────┤  auth tag  │
│               │ Type │  Msg ID  │ Index │       Instr        │            │
│               │  1B  │  4B u32  │ 1B u8 │      char[32]      │            │
│               │ 0x01 │          │       │                    │            │
└───────────────┴──────┴──────────┴───────┴────────────────────┴────────────┘
```

| Field   | Size | Meaning                                             |
|---------|------|-----------------------------------------------------|
| Type    | 1 B  | `0x01` = COMMAND                                     |
| Msg ID  | 4 B  | uint32, monotonic; the ACK must echo this            |
| Index   | 1 B  | which command: 0 toggle, 1 loop, 2 plan, 3 away, 4 GPIO |
| Instr   | 32 B | NUL-terminated instruction string. A toggle (index 0) carries `LORA_PCP_INSTR_TOGGLE` (`"0s"`) when the remote wants the relay level back; `"0"` is the filler for any other command with no arguments |

**ACK packet - 23 bytes on air**

```
┌───────────────┬──────────────────────────────────────────────┬────────────┐
│  Nonce (13B)  │             AES-CCM Ciphertext (6B)          │  MIC (4B)  │
│   random      ├──────┬────────────────────────────┬──────────┤  auth tag  │
│               │ Type │           Msg ID           │  State   │            │
│               │  1B  │           4B u32           │  1B u8   │            │
│               │ 0x02 │                            │          │            │
└───────────────┴──────┴────────────────────────────┴──────────┴────────────┘
```

| Field  | Size | Meaning                                                               |
|--------|------|-----------------------------------------------------------------------|
| Type   | 1 B  | `0x02` = ACK                                                          |
| Msg ID | 4 B  | uint32; echoes the command's id                                       |
| State  | 1 B  | relay level after a toggle: `0x00` off, `0x01` on, `0xFF` not reported |

**Asking for the relay level.** Every ACK is this one 23-byte form; what varies is
whether the State byte carries a real level or `0xFF`:

- A remote that wants the relay level sends `LORA_PCP_INSTR_TOGGLE` (`"0s"`) as
  the instruction of a toggle command (index 0). `lora_task` injects it at
  dispatch, and only for a command whose outcome will actually be displayed - a
  hotkey's result is discarded, so it does not ask and the plug does not hold its
  ACK waiting for the relay.
- A PolyPlug reports a real level **only** for a toggle carrying that marker.
  Every other command, and any toggle sent without it (a hotkey), ACKs with
  `0xFF`, which the remote shows as the plain tick.

The plug reports the level the relay actually reached: it waits up to 500 ms for
`gpio_task` to apply the toggle and publish the resulting level, matched by
message id so a level left over from an earlier command cannot be misreported. If
that wait expires the ACK still goes out, carrying `0xFF`.

### 1.5 Message flow

```
LCD/UI ──► xLoraSendEncQueue ──► lora_task
                                    │  set key, assign msg_id, build struct
                                    ▼
                          encrypt (AES-CCM) + transmit
                                    │
                                    ▼
                             enter RX (2 s timeout)
                                    │
                 ┌──────────────────┼───────────────────┐
                 ▼                  ▼                   ▼
          ACK, id matches     ACK id wrong /      RX timeout /
          → delivered         CRC fail            header/CRC error
                              → retry (≤ 2)       → retry (≤ 2)
                                                   then give up
```

**What the UI shows.** The outcome is published on `xLoraReceiptQueue` and
rendered by the LoRa pages:

| Outcome                | Toggle (index 0) | Timer / plan / away / GPIO |
|------------------------|------------------|----------------------------|
| ACK, relay ended on    | `1`              | -                          |
| ACK, relay ended off   | `0`              | -                          |
| ACK, no level reported | ✓                | ✓                          |
| Every retry exhausted  | ✗                | nothing                    |

Only commands raised from a LoRa page publish an outcome. A hotkey fired from the
homescreen is tagged `ui_origin = false` and stays silent, so its result can never
be painted onto whichever page the user opens next. An outcome is also withheld
when a newer command is already queued, so what is shown always belongs to the
most recent send.

The `waiting_for_ack` / `need_to_retry` state machine lives in
[`lora_task.c`](src/lora_task.c); encryption, key handling, and ACK validation are
in [`lora_pcp.c`](src/lora_pcp.c).

### 1.6 Constants

| Name                     | Value | Meaning                        |
|--------------------------|-------|--------------------------------|
| `LORA_PCP_NONCE_LENGTH`  | 13    | CCM nonce bytes                |
| `LORA_PCP_MIC_LENGTH`    | 4     | CCM auth tag bytes             |
| `LORA_PCP_ENC_KEY_LEN`   | 16    | AES-128 key bytes              |
| `LORA_PCP_INSTR_MAX_LEN` | 32    | instruction string capacity    |
| `LORA_PCP_COMMAND`       | 0x01  | command type byte              |
| `LORA_PCP_ACK`           | 0x02  | ACK type byte                  |
| `LORA_PCP_ACK_STATE_OFF` | 0x00  | ACK state: relay ended off     |
| `LORA_PCP_ACK_STATE_ON`  | 0x01  | ACK state: relay ended on      |
| `LORA_PCP_ACK_STATE_NONE`| 0xFF  | ACK state: no level reported   |
| `LORA_PCP_INSTR_TOGGLE`  | `"0s"`| toggle instr asking for state  |
| `MAX_RETRIES`            | 2     | retransmits before giving up   |

---

## 2. Meshtastic - the base-truth spec

This section documents **Meshtastic itself**, not PolyCast5. Every value below is
the ground truth a device must reproduce byte-for-byte to interoperate. The worked
examples use the default **LongFast** public channel in the **US 902–928 MHz** band;
§2.1–§2.3 then generalize them to every modem preset and to custom (private) channels.
Sources are the [meshtastic/firmware](https://github.com/meshtastic/firmware) (`4b86cf7c`) and
[meshtastic/protobufs](https://github.com/meshtastic/protobufs) (`24998469`) repositories,
plus RadioLib for the LDRO and sync-word register rules.

> **What "compatible" means:** two Meshtastic devices interoperate only if they
> agree on (a) the modem preset and RF slot, (b) the sync word, (c) the channel
> hash byte, (d) the AES key and nonce construction, and (e) the packet header +
> protobuf framing. Miss any one and your packets are invisible or undecryptable
> to everyone else.

### 2.1 Radio / PHY - modem presets

The out-of-the-box preset, **LongFast**:

| Parameter        | Value          | Notes                                                                                      |
|------------------|----------------|--------------------------------------------------------------------------------------------|
| Modem preset     | **LONG_FAST**  | The out-of-the-box default for all Meshtastic devices (enum 0)                             |
| Spreading factor | **SF11**       |                                                                                            |
| Bandwidth        | **250 kHz**    |                                                                                            |
| Coding rate      | **4/5**        |                                                                                            |
| Preamble         | **16 symbols** | Meshtastic uses 16, not the LoRa default of 8 - for every sub-GHz preset                   |
| Sync word        | **0x2B**       | Network-wide "Meshtastic" value; RadioLib writes SX126x regs `0x0740/0x0741` = `0x24 0xB4` |
| Header           | Explicit       |                                                                                            |
| CRC              | On             |                                                                                            |
| IQ               | Normal         |                                                                                            |
| LDRO             | **Off**        | Symbol time `2^11/250 = 8.192 ms` < 16 ms threshold                                        |
| Max payload      | 255 bytes      | LoRa PHY limit (Semtech datasheet), 16-byte header included                                |

**Every preset** (`Config.LoRaConfig.ModemPreset`; parameters from `MeshRadio.h`,
display names from `DisplayFormatters.cpp`). The *display name* is the exact string
hashed for the frequency slot and the channel hash whenever a channel name is empty
(§2.2), so it must be byte-exact - note `LongMod`, not "LongModerate". Preamble, sync
word, header, CRC and IQ are the same for all of them.

| Enum | Preset        | Display name  | BW      | SF | CR      | LDRO               | Unnamed `AQ==` hash | Offered in                                    |
|------|---------------|---------------|---------|----|---------|--------------------|---------------------|-----------------------------------------------|
| 0    | LONG_FAST     | `LongFast`    | 250 kHz | 11 | 4/5     | off                | `0x08`              | every region (default)                        |
| 1    | LONG_SLOW     | `LongSlow`    | 125 kHz | 12 | 4/8     | **on** (32.768 ms) | `0x0f`              | every region (proto-deprecated, still listed) |
| 3    | MEDIUM_SLOW   | `MediumSlow`  | 250 kHz | 10 | 4/5     | off                | `0x18`              | every region                                  |
| 4    | MEDIUM_FAST   | `MediumFast`  | 250 kHz | 9  | 4/5     | off                | `0x1f`              | every region                                  |
| 5    | SHORT_SLOW    | `ShortSlow`   | 250 kHz | 8  | 4/5     | off                | `0x77`              | every region                                  |
| 6    | SHORT_FAST    | `ShortFast`   | 250 kHz | 7  | 4/5     | off                | `0x70`              | every region                                  |
| 7    | LONG_MODERATE | `LongMod`     | 125 kHz | 11 | 4/8     | **on** (16.384 ms) | `0x6e`              | every region                                  |
| 8    | SHORT_TURBO   | `ShortTurbo`  | 500 kHz | 7  | 4/5     | off                | `0x0e`              | all but EU                                    |
| 9    | LONG_TURBO    | `LongTurbo`   | 500 kHz | 11 | **4/8** | off                | `0x76`              | all but EU                                    |
| 16   | MEDIUM_TURBO  | `MediumTurbo` | 500 kHz | 9  | 4/5     | off                | `0x61`              | all but EU                                    |

- **Region lists:** `PROFILE_STD` (US, ANZ, IN, KR, JP, TW, RU, TH, SG_923, MY_919)
  offers all ten; `PROFILE_EU868` (EU_868) drops the three 500 kHz TURBO presets - its
  band is only 250 kHz wide anyway. A preset outside the region's list is clamped to
  the region default, LONG_FAST in all eleven.
- **Never legal in these regions:** VERY_LONG_SLOW (2, deprecated, display name
  `Invalid`), LITE_FAST / LITE_SLOW (10/11, EU_866 only), NARROW_FAST / NARROW_SLOW
  (12/13, EU_N_868 and ham), TINY_FAST / TINY_SLOW (14/15, licensed ham 2 m). Picking a
  LITE or NARROW preset in EU_868 makes the firmware swap the *region* to EU_866 /
  EU_N_868.
- **LDRO** is RadioLib's automatic rule: on iff the symbol time `2^SF / BW_kHz ≥ 16 ms`.
  The firmware never forces it.
- **Coding-rate raise** (firmware ≥ 2.7.18): a configured `coding_rate` higher than the
  preset's replaces it. The CR travels in the explicit LoRa header, so receivers decode
  either; transmitting at the preset's CR is always interoperable.
- The short names (`LongF`, `MedS`, …) are UI-only and never hashed.

### 2.2 Frequency slot & channel hash (two *different* hashes)

Meshtastic derives two things from channel names, using **two distinct hash functions** -
a common point of confusion:

**(a) The RF frequency slot** - from a 32-bit **djb2** hash of the **primary** channel's
*name* (§2.3). An empty name hashes as the current preset's display name, so the factory
channel hashes `"LongFast"`:

```
djb2(s)     : h = 5381; for each byte c: h = h·33 + c          (uint32 wrap)

slotWidth   = spacing + 2·padding + bw_MHz
numSlots    = round((freqEnd − freqStart + spacing) / slotWidth)
            = round((928.0 − 902.0) / 0.25)                    = 104   (US, BW 250)

channel_num = pin                          if 1 ≤ pin ≤ numSlots   (1-based)
            = djb2(name) % numSlots + 1    otherwise
            = 130429955 % 104 + 1                              = 20

freq = freqStart + bw/2 + padding + (channel_num − 1) · slotWidth
     = 902.0 + 0.125 + 19 · 0.25                               = 906.875 MHz
```

> `spacing` and `padding` are Meshtastic's per-region inter-channel guard terms; both
> are **0 in every region PolyCast5 supports** and every band span divides exactly, so
> `round()` equals `floor()` here — but the real firmware formula uses `round()` and
> includes both. The firmware computes in single-precision float; the frequency an SX126x
> actually tunes differs from the exact decimal by at most 24.4 Hz.
>
> **Pin:** `LoRaConfig.channel_num` is **1-based**, and **0 means "derive from the name
> hash"**. A valid pin wins over the hash; a pin above `numSlots` is ignored (the firmware
> resets it to 0), so it must be re-checked whenever the preset - and with it `numSlots` -
> changes. The pin is global, not per channel.
>
> **Region selection:** the above is the worked **US** example. The same formula yields
> the LongFast slot for every supported region — the per-region band edges, slot counts,
> and resulting slots are tabulated in §1.2.1, whose `slot` column is the 0-based
> `channel_num − 1`. E.g. the EU_868 band (869.4-869.65 MHz) is only one BW-250 slot wide,
> so `channel_num` collapses to 1: `869.4 + 0.125 = 869.525 MHz`. The sync word is
> region-independent; the preset list (§2.1) and the slot move with the region.

**Default-channel frequency for every legal preset and region** (unnamed primary, no
pin; cell = centre MHz (`channel_num` / `numSlots`)):

| Preset        | US                | EU_868         | ANZ               | IN               | KR               | JP               | TW               | RU             | TH               | SG_923           | MY_919           |
|---------------|-------------------|----------------|-------------------|------------------|------------------|------------------|------------------|----------------|------------------|------------------|------------------|
| LONG_FAST     | 906.875 (20/104)  | 869.525 (1/1)  | 919.875 (20/52)   | 865.875 (4/8)    | 922.875 (12/12)  | 923.375 (12/12)  | 923.875 (16/20)  | 869.075 (2/2)  | 923.875 (16/20)  | 917.875 (4/32)   | 922.875 (16/20)  |
| LONG_SLOW     | 905.3125 (27/208) | 869.4625 (1/2) | 918.3125 (27/104) | 866.3125 (11/16) | 920.3125 (3/24)  | 920.8125 (3/24)  | 923.3125 (27/40) | 869.0125 (3/4) | 923.3125 (27/40) | 924.3125 (59/64) | 922.3125 (27/40) |
| MEDIUM_SLOW   | 914.875 (52/104)  | 869.525 (1/1)  | 927.875 (52/52)   | 865.875 (4/8)    | 920.875 (4/12)   | 921.375 (4/12)   | 924.875 (20/20)  | 869.075 (2/2)  | 924.875 (20/20)  | 919.875 (12/32)  | 923.875 (20/20)  |
| MEDIUM_FAST   | 913.125 (45/104)  | 869.525 (1/1)  | 926.125 (45/52)   | 866.125 (5/8)    | 920.125 (1/12)   | 920.625 (1/12)   | 922.125 (9/20)   | 868.825 (1/2)  | 922.125 (9/20)   | 922.125 (21/32)  | 921.125 (9/20)   |
| SHORT_SLOW    | 920.625 (75/104)  | 869.525 (1/1)  | 920.625 (23/52)   | 865.625 (3/8)    | 922.625 (11/12)  | 923.125 (11/12)  | 922.625 (11/20)  | 868.825 (1/2)  | 922.625 (11/20)  | 923.625 (27/32)  | 921.625 (11/20)  |
| SHORT_FAST    | 918.875 (68/104)  | 869.525 (1/1)  | 918.875 (16/52)   | 865.875 (4/8)    | 921.875 (8/12)   | 922.375 (8/12)   | 924.875 (20/20)  | 869.075 (2/2)  | 924.875 (20/20)  | 917.875 (4/32)   | 923.875 (20/20)  |
| LONG_MODERATE | 902.6875 (6/208)  | 869.5875 (2/2) | 915.6875 (6/104)  | 865.6875 (6/16)  | 921.6875 (14/24) | 922.1875 (14/24) | 921.6875 (14/40) | 868.8875 (2/4) | 921.6875 (14/40) | 923.6875 (54/64) | 920.6875 (14/40) |
| SHORT_TURBO   | 926.75 (50/52)    | n/a            | 926.75 (24/26)    | 865.75 (2/4)     | 922.75 (6/6)     | 923.25 (6/6)     | 922.75 (6/10)    | 868.95 (1/1)   | 922.75 (6/10)    | 917.75 (2/16)    | 921.75 (6/10)    |
| LONG_TURBO    | 908.75 (14/52)    | n/a            | 921.75 (14/26)    | 865.75 (2/4)     | 922.75 (6/6)     | 923.25 (6/6)     | 920.75 (2/10)    | 868.95 (1/1)   | 920.75 (2/10)    | 917.75 (2/16)    | 919.75 (2/10)    |
| MEDIUM_TURBO  | 925.25 (47/52)    | n/a            | 925.25 (21/26)    | 866.25 (3/4)     | 922.25 (5/6)     | 922.75 (5/6)     | 920.25 (1/10)    | 868.95 (1/1)   | 920.25 (1/10)    | 918.25 (3/16)    | 919.25 (1/10)    |

**(b) The `channel` byte in the packet header** - an 8-bit **XOR hash** of the
channel name XORed with the XOR hash of the PSK. This lets a receiver quickly
skip packets not on a channel it holds a key for:

```
xorHash(s) = s[0] ^ s[1] ^ … ^ s[n-1]                        (0 for an empty buffer)
hash       = xorHash(effective name) ^ xorHash(expanded key)  (both per §2.3)

xorHash("LongFast")   = 0x0A
xorHash(default PSK)  = 0x02
channel byte          = 0x0A ^ 0x02 = 0x08
```

- The name is the *effective* name (the preset display name when empty, so the hash of
  an unnamed channel changes with the preset - see the §2.1 table). The key is the
  *expanded* key: all 16 bytes for `AQ==`, never the stored byte `0x01`. Zero padding
  does not change an XOR, so a short key hashes the same padded or not.
- Custom-channel examples: `MyNet` + `AQ==` → `0x69`; `MyNet` + AES-128 key
  `01 02 … 10` → `0x7b`; `MyNet` + AES-256 key `01 02 … 20` → `0x4b`; an unencrypted
  `LongFast` (empty primary PSK, or `AA==`) → `0x0a`.
- Experimental `use_aead` channels XOR in an extra `0xAE` (and use AES-CCM).
- One byte means collisions are expected (`TinyFast` hashes exactly like `LongFast`);
  decode validation (§2.3) resolves them.
- PKI-encrypted direct messages always go on air with channel byte `0x00`, so a channel
  that happens to hash to `0x00` sees every overheard PKI DM fail to decode.

So on the LongFast US channel, packets are sent at **906.875 MHz** (`channel_num` 20)
with header channel byte **`0x08`**.

### 2.3 Channels - keys, primary vs. secondary, multi-channel RX

A node holds up to **8 channels** (`ChannelSettings`: name ≤ 11 UTF-8 bytes, PSK 0–32
bytes). Index 0 is the factory **PRIMARY**: name `""`, PSK `[0x01]` - the public
LongFast channel. The legacy name `"Default"` is rewritten to `""`; names are
case-sensitive.

**PSK expansion** (`Channels::getKey`) - what the stored PSK becomes before use:

| Stored PSK             | Effective key                                                                                       |
|------------------------|-----------------------------------------------------------------------------------------------------|
| 0 bytes, **primary**   | none - the channel is **unencrypted**                                                               |
| 0 bytes, **secondary** | **the primary's effective key** (an unencrypted primary gives an unencrypted secondary)             |
| 1 byte `0x00` (`AA==`) | none (no borrowing)                                                                                 |
| 1 byte `N` = 1..255    | the 16-byte default key with its last byte = `N` (`0x01` = the default key; `simpleK` = byte `K+1`) |
| 2–15 bytes             | zero-padded to 16 → AES-128                                                                         |
| **16** bytes           | AES-128                                                                                             |
| 17–31 bytes            | zero-padded to 32 → AES-256                                                                         |
| **32** bytes           | AES-256                                                                                             |

Keys are shared as standard padded base64 (`AQ==`, `1PG7OiApB1nwvP+rz05pAQ==`), or
inside a `https://meshtastic.org/e/#…` channel URL (URL-safe base64, no padding, of a
`ChannelSet`).

**Primary vs. secondary:**

- Only the **primary**'s name picks the RF slot (§2.2); preset and region are global.
  Secondaries are used "only for encryption/decryption" - same frequency, preset, sync
  word and preamble.
- **Renaming the primary moves the radio** to another slot (US `MyNet` lands on
  `channel_num` 19, 906.625 MHz), off the public mesh. To keep the public frequency,
  either add the private channel as a **secondary**, or rename the primary *and* pin
  `channel_num` to the public slot - and then also keep an unnamed `AQ==` secondary so
  `0x08` traffic still decodes.
- Transmitting on a secondary changes only the header hash byte and the key. Nothing
  else on air carries the channel (`Data` has no channel field).
- Periodic NodeInfo goes on index 0 (§2.7).

**RX - choosing the decrypting channel** (`Router.cpp`):

```
drop frames shorter than 16 bytes, and frames with from == 0
for each channel in index order whose hash == header.channel:
    AES-CTR decrypt a copy (no-op without a key)
    decode it as meshtastic.Data (nanopb semantics)
    decode fails, or portnum == 0        -> try the next channel
    TEXT unicast to us (not licensed)    -> drop ("legacy DM"); no further channel
    otherwise accept                     -> first success wins
no channel matched -> undecodable (relays may still forward it opaquely)
```

- The firmware never inspects the payload - no UTF-8 or content check - so a wrong key
  whose output happens to parse is accepted. A receiver may use UTF-8 validity only as
  a **tie-breaker** when several matching channels decode.
- Channel-key **text DMs** fail in both directions: firmware nodes PKI-encrypt the
  unicast text they send and drop channel-key text addressed to themselves. Channel
  text must be **broadcast**.

### 2.4 Encryption - AES-CTR

Meshtastic encrypts only the payload (the header travels in the clear). The
default channel uses a well-known 16-byte PSK, so "encryption" on the public
channel is really just obfuscation - anyone can decrypt it.

- **Cipher:** AES-128 or **AES-256** (by the effective key length, §2.3) in **CTR** mode.
  CTR is symmetric (encrypt == decrypt), and provides **no authentication** - there is
  no MIC/tag. A receiver's only integrity check is "did the payload parse as a valid
  protobuf?"
- **Default LongFast PSK** (what the 1-byte PSK value `0x01` expands to):
  ```
  base64:  1PG7OiApB1nwvP+rz05pAQ==
  bytes:   d4 f1 bb 3a 20 29 07 59 f0 bc ff ab cf 4e 69 01
  ```
- **Nonce (16-byte CTR initial counter block)**, the same for both key sizes:
  ```
  bytes 0–7   packetId  as little-endian uint64  (a 32-bit id → bytes 4–7 = 0)
  bytes 8–11  fromNode  as little-endian uint32
  bytes 12–15 block counter, starts at 0
  ```
  Because the id and sender go into the nonce, the same plaintext from different
  senders (or with different ids) produces different ciphertext - and a receiver
  must know `from` and `id` (both in the cleartext header) to build the nonce and
  decrypt. Reusing an id under the same key and sender reuses the keystream, so ids
  must be random per packet, never a counter.
- **Unencrypted channels** (effective key length 0): the on-air payload *is* the raw
  `Data` protobuf.
- Ciphertext length equals plaintext length; there is no MAC, padding or IV on air.

### 2.5 Packet header - 16 bytes, little-endian

Every on-air frame is a 16-byte header followed by the encrypted payload:

```
┌──────────┬──────────┬──────────┬────────┬─────────┬──────────┬────────────┐
│  to (4)  │ from (4) │  id (4)  │ flags  │ channel │ next_hop │ relay_node │
│   LE     │    LE    │    LE    │  (1)   │   (1)   │   (1)    │    (1)     │
└──────────┴──────────┴──────────┴────────┴─────────┴──────────┴────────────┘
   0..3       4..7       8..11      12        13        14          15
```

| Field        | Meaning                                                           |
|--------------|-------------------------------------------------------------------|
| `to`         | destination node number; `0xFFFFFFFF` = broadcast                 |
| `from`       | sender node number (never 0)                                      |
| `id`         | 32-bit packet id (nonzero); used for dedup and implicit ACK       |
| `flags`      | hop limit / want-ack / via-mqtt / hop start (see below)           |
| `channel`    | the 8-bit channel hash (`0x08` for LongFast) - see §2.2           |
| `next_hop`   | 0 = no preference (last byte of the intended next-hop node, else) |
| `relay_node` | last byte of the relaying node's number (see §2.8)                |

**Flags byte layout:**

```
 bit  7   6   5   4        3        2   1   0
     └── hop_start ──┘  via_mqtt  want_ack └ hop_limit ┘
```

| Bits | Field       | Meaning                                             |
|------|-------------|-----------------------------------------------------|
| 0–2  | `hop_limit` | remaining hops; decremented by each relayer         |
| 3    | `want_ack`  | sender requests an ACK                              |
| 4    | `via_mqtt`  | packet has traversed an MQTT gateway                |
| 5–7  | `hop_start` | original hop limit at the source (for hop counting) |

A receiver computes **hops taken** as `hop_start − hop_limit` (0 = heard directly).
A typical LongFast broadcast sets `hop_start = hop_limit = 3` → flags `0x63`.
Keep `hop_start` non-zero: the firmware drops packets with `hop_start < hop_limit`, skips
decoded packets with `hop_start == 0` and no `Data.bitfield`, and reads `next_hop` /
`relay_node` as 0 when `hop_start` is 0 (pre-2.3 senders).

### 2.6 The Data protobuf & PortNums

After decryption the payload is a **`Data`** protobuf message. Meshtastic uses no
length prefix - the whole decrypted payload *is* the message.

`Data` fields (`meshtastic/mesh.proto`):

| #  | Field              | Wire type        | Notes                                         |
|----|--------------------|------------------|-----------------------------------------------|
| 1  | `portnum`          | varint (PortNum) | which app the payload belongs to; 0 = invalid |
| 2  | `payload`          | bytes            | the app payload, ≤ 233 bytes                  |
| 3  | `want_response`    | bool             |                                               |
| 4  | `dest`             | fixed32          |                                               |
| 5  | `source`           | fixed32          |                                               |
| 6  | `request_id`       | fixed32          | set on replies                                |
| 7  | `reply_id`         | fixed32          |                                               |
| 8  | `emoji`            | fixed32          |                                               |
| 9  | `bitfield`         | varint           | optional; see below                           |
| 10 | `xeddsa_signature` | bytes            | absent or exactly 64 bytes                    |

- **`bitfield`** bits: 0 `ok_to_mqtt`, 1 mirrors `want_response`, 2 `is_automation`. The
  firmware always emits field 9 on packets it originates (`48 00` when 0) and ORs bit 1
  back into `want_response` on RX, so a receiver tests `field 3 || (bitfield & 0x02)`.
- **Signatures:** default (COMPATIBLE) nodes neither emit nor require field 10;
  STRICT-policy nodes drop unsigned packets. A non-empty field 10 of any size other than
  64 drops the packet.
- **Size limits:** frame ≤ 255 bytes → encoded `Data` ≤ 239 bytes on a CTR or plaintext
  channel; `payload` ≤ 233 bytes (nanopb `max_size`). With portnum + payload + bitfield,
  one text message tops out at **232 bytes**.
- Fields 4–8 are `fixed32` (wire type 5): a decoder that accepts only wire types 0 and 2
  rejects valid replies, tapbacks and signed packets as "wrong key".
- **Vector:** `{TEXT_MESSAGE_APP, "Hi"}` with bitfield 0 encodes as
  `08 01 12 02 48 69 48 00`. Broadcast on LongFast from `0x12345678` with id `0x0BADC0DE`,
  the frame is `ffffffff 78563412 dec0ad0b 63 08 00 78` + ciphertext `197cf8776cd99219`.

**Common PortNums** (`meshtastic/portnums.proto`):

| Value | PortNum            | Payload                                       |
|-------|--------------------|-----------------------------------------------|
| 1     | `TEXT_MESSAGE_APP` | raw UTF-8 text (the payload *is* the string)  |
| 3     | `POSITION_APP`     | `Position` protobuf (lat/lon ×1e7, alt, time) |
| 4     | `NODEINFO_APP`     | `User` protobuf (see §2.7)                    |
| 5     | `ROUTING_APP`      | `Routing` protobuf (ACKs / traceroute)        |

### 2.7 The User (NodeInfo) message

Broadcast on `NODEINFO_APP` so other nodes can display a name for you.

`User` fields (`meshtastic/mesh.proto`):

| # | Field             | Type                            | Notes                                                 |
|---|-------------------|---------------------------------|-------------------------------------------------------|
| 1 | `id`              | string                          | node id string, e.g. `"!a1b2c3d4"`                    |
| 2 | `long_name`       | string                          | display name                                          |
| 3 | `short_name`      | string                          | ≤ 4 chars by convention                               |
| 4 | `macaddr`         | bytes                           | **deprecated**                                        |
| 5 | `hw_model`        | enum `HardwareModel`            | device model                                          |
| 6 | `is_licensed`     | bool                            | ham operator; licensed nodes drop unlicensed NodeInfo |
| 7 | `role`            | enum `Config.DeviceConfig.Role` | the node's mesh role (below)                          |
| 8 | `public_key`      | bytes                           | for PKC-encrypted direct messages                     |
| 9 | `is_unmessagable` | bool (optional)                 | node cannot be messaged                               |

**Role enum** (`meshtastic/config.proto`, `DeviceConfig.Role`):

| Value | Role          | Meaning                                         |
|-------|---------------|-------------------------------------------------|
| 0     | `CLIENT`      | default; participates normally in flood routing |
| 1     | `CLIENT_MUTE` | **does not forward** other nodes' packets       |
| 2     | `ROUTER`      | infrastructure relay, always rebroadcasts       |
| …     | (others)      | ROUTER_CLIENT, REPEATER, TRACKER, SENSOR, etc.  |

A leaf device that never rebroadcasts should advertise `role = CLIENT_MUTE (1)`, so
peers don't assume it participates in routing.

**NodeInfo cadence** (firmware):

- A periodic broadcast on channel index 0 (the primary) every **3 h** by default (1 h
  minimum).
- A node that decodes a packet from a sender it has no `User` for asks for one: a
  unicast NodeInfo with `want_response` on the channel the packet arrived on. Replies
  go to the requester on that same channel with `Data.request_id` = the request's id.
- The firmware throttles its own NodeInfo: at most one per ≥ 30 min window, and one
  reply per requester per 12 h - so `want_response` cannot be relied on to fill a roster
  quickly.
- Receivers remember the channel they heard a node's NodeInfo on. Licensed (ham)
  receivers discard a `User` whose `is_licensed` differs from their own; `KNOWN_ONLY`
  receivers drop every packet from a sender they hold no `User` for.

### 2.8 Routing & airtime rules a compatible device must honor

- **Node identity:** `nodeNum` is the **low 4 bytes of the Wi-Fi MAC, big-endian**.
  The id string is `"!" + lowercase 8-hex-digit nodeNum` (e.g. `!a1b2c3d4`).
- **Broadcast address:** `0xFFFFFFFF`.
- **Flood routing:** a relayer decrements `hop_limit`; when it reaches 0 the packet
  is not forwarded. `hop_start` is left unchanged so hop count is recoverable.
- **Duplicate suppression:** dedup key is the **pair `(from, id)`**, *not* `id`
  alone - two different senders may reuse a 32-bit id. Meshtastic keeps a small
  recent-packet history keyed on both. On top of that, the text module drops any packet
  whose id matches one of its last 50 received text ids, whatever the sender or
  channel - so every transmission, including per-channel copies of one message, needs
  its own fresh random non-zero id. Id 0 is never relayed.
- **Implicit ACK for broadcasts:** there is no explicit ACK for a broadcast. Hearing
  a neighbor **rebroadcast your own packet** (same `from` == you, same `id`) is the
  implicit "delivered" signal.
- **`relay_node`:** set to the **last byte of the relaying node's number**, with the
  special case that a last byte of `0x00` is sent as `0xFF` (0 means "unset").
  Modern firmware sets this on originated packets too.
- **Private-channel reach:** a node without the channel can only relay it opaquely, and
  only in the ALL / ALL_SKIP_DECODING / CORE_PORTNUMS_ONLY rebroadcast modes; LOCAL_ONLY
  and KNOWN_ONLY nodes never relay foreign-channel broadcasts. A missing relay echo on a
  private channel therefore does not prove non-delivery.
- **Region duty cycle:** the firmware enforces each region's `dutyCycle` over a rolling
  hour - **10 %** in EU_868 and TH, unlimited (100 %) in the other nine supported regions.
  Each region also has a `powerLimit` (US/ANZ/IN 30 dBm, EU/TW/TH/MY 27, KR 23, RU/SG 20,
  JP 13).

### 2.9 Minimal protobuf primer

Meshtastic messages are standard protobuf-3 wire format. Four wire types appear in
the messages above:

```
Each field starts with a tag varint:  tag = (field_number << 3) | wire_type

wire_type 0 = varint            (portnum, role, bools, hop counts)
wire_type 2 = length-delimited  (a length varint, then that many bytes:
                                 strings, sub-messages, byte payloads)
wire_type 5 = 32-bit fixed      (fixed32 - e.g. Data.request_id, Position lat/lon)
wire_type 1 = 64-bit fixed
```

Example tags you will actually emit/parse:

| Bytes  | Meaning                                                         |
|--------|-----------------------------------------------------------------|
| `0x08` | field 1, varint  → `Data.portnum`                               |
| `0x12` | field 2, len     → `Data.payload` (and `User.long_name`)        |
| `0x35` | field 6, fixed32 → `Data.request_id`                            |
| `0x48` | field 9, varint  → `Data.bitfield` (and `User.is_unmessagable`) |
| `0x0A` | field 1, len     → `User.id`                                    |
| `0x1A` | field 3, len     → `User.short_name`                            |
| `0x38` | field 7, varint  → `User.role`                                  |

Unknown fields must be **skipped** by wire type, never treated as an error - that is
how the format stays forward-compatible. A *known* field arriving with the wrong wire
type, a truncated field, or an over-length `payload` fails the decode (nanopb
semantics).

### 2.10 Compatibility checklist

A device is Meshtastic-compatible **only if all of these match**:

- [ ] RF: a preset legal in the region (§2.1) with its SF / BW / CR, preamble 16, CRC on, IQ normal, auto LDRO
- [ ] Frequency: slot from the primary's effective name or a valid 1-based pin, `round()` slot count (§2.2)
- [ ] Sync word `0x2B`
- [ ] Header channel byte = `xorHash(effective name) ^ xorHash(expanded key)` (`0x08` for LongFast)
- [ ] PSK expansion: 1-byte keys, zero padding, secondary borrowing (§2.3)
- [ ] AES-128/256-CTR with the `id|from|0` nonce; keyless channels in plaintext
- [ ] 16-byte little-endian header with the correct flags bit layout and a non-zero `hop_start`
- [ ] `Data` protobuf with a valid PortNum, payload as bytes, `bitfield` emitted; fixed32 and unknown fields handled
- [ ] RX tries every hash-matching channel in index order; first successful decode wins
- [ ] Channel text broadcast to `0xFFFFFFFF`; a fresh random non-zero id per transmission
- [ ] `nodeNum` = low 4 MAC bytes (big-endian); id string `!%08x`
- [ ] Dedup on `(from, id)`; honor `hop_limit`; respect the region duty cycle

---

## 3. MeshCore - the base-truth spec

This section documents **MeshCore itself** for a **client** - a companion-equivalent
node that never repeats - not PolyCast5. Every value below is what a device must
reproduce byte-for-byte to interoperate with stock MeshCore companions and repeaters.
The source is [meshcore-dev/MeshCore](https://github.com/meshcore-dev/MeshCore)
(`a2921870`, firmware v1.19.0) with the RadioLib (7.8.1) and rweather Crypto (0.4.0)
versions it pins; community radio presets come from the `api.meshcore.nz` config.
Every multi-byte integer on the wire is **little-endian**.

> **What "compatible" means:** a MeshCore client interoperates only if it agrees on
> (a) frequency, SF and BW (the coding rate rides in the LoRa header), (b) the sync
> word and the preamble rule, (c) the packet framing and `path_len` encoding, (d) the
> channel key, hash and AES-ECB + HMAC construction, (e) Ed25519 advert signing, and
> (f) packet-hash dedup with unique timestamps. Miss any one and your packets are
> dropped, undecryptable, or silently deduplicated away.

### 3.1 Radio / PHY

| Parameter      | Value                                         | Notes                                                                                                               |
|----------------|-----------------------------------------------|---------------------------------------------------------------------------------------------------------------------|
| Sync word      | **0x12**                                      | RadioLib `SYNC_WORD_PRIVATE`; with control bits `0x44` the SX126x regs `0x0740/0x0741` = **`0x14 0x24`** ("0x1424") |
| Preamble       | **32 symbols if SF ≤ 8, else 16**             | TX and RX; recomputed whenever the SF changes                                                                       |
| Header         | Explicit                                      | MeshCore never uses implicit header                                                                                 |
| CRC            | On                                            | RX **drops** a frame whose LoRa header announces no CRC (SX126x reg `0x076B` bit 4)                                 |
| IQ             | Standard                                      |                                                                                                                     |
| LDRO           | RadioLib auto: on iff `2^SF / BW_kHz ≥ 16 ms` | MeshCore never forces it                                                                                            |
| Coding rate    | 4/5 … 4/8                                     | Carried in the explicit header: a CR mismatch still decodes; only frequency, SF, BW and sync word must match        |
| Accepted range | SF 5–12, BW 7–500 kHz, 150–2500 MHz           | Firmware range check                                                                                                |
| Max frame      | **255 bytes** (`MAX_TRANS_UNIT`)              | Re-arm RX with PayloadLength 255, or longer frames are lost                                                         |
| Max payload    | **184 bytes** (`MAX_PACKET_PAYLOAD`)          |                                                                                                                     |
| TX power       | Companion default 20 dBm                      | Board variants override it                                                                                          |
| Build default  | 869.618 MHz · BW 62.5 kHz · SF8               | Before the user picks a preset                                                                                      |

### 3.2 Community presets

MeshCore has no slot hashing: a network is simply a fixed frequency plus SF / BW / CR,
published as community presets. Nodes on the same frequency but a different SF (e.g.
SF7 vs. SF8 at 869.618 MHz) cannot hear each other. The presets whose band PolyCast5
supports, with the preamble and LDRO the §3.1 rules give them:

| Id | Preset                       | PolyCast5 region | MHz     | SF | BW kHz | CR  | Path hash | Preamble | LDRO               |
|----|------------------------------|------------------|---------|----|--------|-----|-----------|----------|--------------------|
| 0  | Australia **(default)**      | ANZ              | 915.800 | 10 | 250    | 4/5 | 2 B       | 16       | off                |
| 1  | Australia (Narrow)           | ANZ              | 916.575 | 7  | 62.5   | 4/7 | 2 B       | 32       | off                |
| 2  | Australia (Mid)              | ANZ              | 915.075 | 9  | 125    | 4/5 | 2 B       | 16       | off                |
| 3  | Australia: SA, WA            | ANZ              | 923.125 | 8  | 62.5   | 4/8 | 2 B       | 32       | off                |
| 4  | Australia: QLD               | ANZ              | 923.125 | 8  | 62.5   | 4/5 | 2 B       | 32       | off                |
| 5  | Brazil                       | US               | 923.125 | 8  | 62.5   | 4/8 | 1 B       | 32       | off                |
| 6  | Canada                       | US               | 910.525 | 7  | 62.5   | 4/5 | 3 B       | 32       | off                |
| 7  | Costa Rica                   | US               | 910.525 | 11 | 125    | 4/5 | 1 B       | 16       | **on** (16.384 ms) |
| 8  | EU/UK (Narrow) **(default)** | EU               | 869.618 | 8  | 62.5   | 4/8 | 1 B       | 32       | off                |
| 9  | EU/UK (Deprecated)           | EU               | 869.525 | 11 | 250    | 4/5 | 1 B       | 16       | off                |
| 10 | Czech Republic (Narrow)      | EU               | 869.432 | 7  | 62.5   | 4/5 | 2 B       | 32       | off                |
| 11 | Hungary                      | EU               | 869.618 | 7  | 62.5   | 4/5 | 2 B       | 32       | off                |
| 12 | Netherlands                  | EU               | 869.618 | 7  | 62.5   | 4/5 | 1 B       | 32       | off                |
| 13 | Netherlands (Limburg)        | EU               | 869.618 | 8  | 62.5   | 4/8 | 2 B       | 32       | off                |
| 14 | New Zealand (Narrow)         | ANZ              | 917.375 | 7  | 62.5   | 4/5 | 2 B       | 32       | off                |
| 15 | New Zealand (Gisborne)       | ANZ              | 917.375 | 11 | 250    | 4/5 | 1 B       | 16       | off                |
| 16 | Portugal 868                 | EU               | 869.618 | 7  | 62.5   | 4/6 | 1 B       | 32       | off                |
| 17 | Slovakia                     | EU               | 869.618 | 7  | 62.5   | 4/5 | 2 B       | 32       | off                |
| 18 | Switzerland                  | EU               | 869.618 | 8  | 62.5   | 4/8 | 1 B       | 32       | off                |
| 19 | Thailand **(default)**       | TH               | 921.000 | 7  | 62.5   | 4/5 | 1 B       | 32       | off                |
| 20 | USA **(default)**            | US               | 910.525 | 7  | 62.5   | 4/5 | 1 B       | 32       | off                |
| 21 | USA - Southern California    | US               | 927.875 | 7  | 62.5   | 4/5 | 3 B       | 32       | off                |

- **Path hash** is the preset's optional `network_settings.path_hash_size`; 1 byte when
  the preset has none (§3.4).
- **Id** and **PolyCast5 region** are PolyCast5's mapping (`k_presets[]`, persisted, so
  append-only), not MeshCore values. A preset is offered only in its region, and only
  if `centre ± BW/2` fits that region's legal band (§1.2.1).
  **(default)** marks the region's default. Regions with no MeshCore preset (IN, KR, JP,
  TW, RU, SG, MY) default to a custom channel on the region's PCP carrier (§1.2.1) at
  SF7 · BW 62.5 kHz · CR 4/5 with 1-byte path hashes - set the local network's values
  in the portal.
- Not offered (no PolyCast5 band): EU 433 MHz (Long Range / Narrow), Portugal 433,
  Vietnam (Narrow / Deprecated).
- **Airtime** (RadioLib formula): USA preset 213 ms for a 37-byte group message, 848 ms
  for a full 255-byte frame; EU/UK (Narrow) 508 / 2311 ms; Australia 279 / 1180 ms.

### 3.3 Packet framing

```
[header 1][transport codes 4: routes 0 and 3 only][path_len 1][path: count × size][payload ≤ 184]
```

**Header byte** `0bVVPPPPRR`:

| Bits | Field           | Values                                                                                                                                                                                         |
|------|-----------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 0–1  | route type      | `0` TRANSPORT_FLOOD, `1` FLOOD, `2` DIRECT, `3` TRANSPORT_DIRECT (transport codes present for 0 and 3)                                                                                         |
| 2–5  | payload type    | `0` REQ, `1` RESPONSE, `2` TXT_MSG, `3` ACK, `4` ADVERT, `5` GRP_TXT, `6` GRP_DATA, `7` ANON_REQ, `8` PATH, `9` TRACE, `0xA` MULTIPART, `0xB` CONTROL, `0xF` RAW_CUSTOM (`0xC`–`0xE` reserved) |
| 6–7  | payload version | must be **0**; receivers drop anything else                                                                                                                                                    |

Header bytes a client sends:

| Packet  | Flood  | Scoped flood (route 0) | Direct / zero-hop |
|---------|--------|------------------------|-------------------|
| ADVERT  | `0x11` | `0x10`                 | `0x12` (zero-hop) |
| GRP_TXT | `0x15` | `0x14`                 | -                 |
| TXT_MSG | `0x09` | `0x08`                 | `0x0A`            |
| ACK     | `0x0D` | `0x0C`                 | `0x0E`            |
| PATH    | `0x21` | `0x20`                 | `0x22`            |

- **Receive parse** (`Dispatcher::tryParsePacket`): drop the frame if the version is not
  0, it is too short for the transport codes (routes 0/3: < 6 bytes) or `path_len`
  (< 2 bytes), the hash size is the reserved 4, the path exceeds 64 bytes or the frame,
  or the payload exceeds 184 bytes. An empty payload parses; per-type handlers reject
  it. Check each length before reading - the firmware reads first and checks later,
  which is safe only because its RX buffer is 256 bytes.
- **Route handling for a client:** flood (0/1) → process by payload type. Direct with
  hop count 0 is **zero-hop** and processed the same way. Direct with count > 0 is in
  transit to someone else and is ignored (MeshCore only peeks at ACKs in it). A client
  **never forwards** anything; unknown payload types are never sent.

### 3.4 path_len and paths

```
path_len   = (hash_size − 1) << 6 | hash_count       hash_size 1..3 (4 is reserved)
path bytes = hash_count × hash_size ≤ 64             hash_count 0..63
```

| `path_len` | Meaning                                            |
|------------|----------------------------------------------------|
| `0x00`     | 0 hops, 1-byte hashes (also every zero-hop packet) |
| `0x05`     | 5 hops × 1 byte                                    |
| `0x40`     | 0 hops, 2-byte hashes (a 2-byte-hash origin)       |
| `0x45`     | 5 hops × 2 bytes                                   |
| `0x8A`     | 10 hops × 3 bytes                                  |

- **Originating a flood:** `path_len = (size − 1) << 6`, no path bytes. **Zero-hop:**
  route DIRECT with `path_len = 0x00`.
- **Repeaters** append their own `pub_key[0..size)` in the *packet's* hash size and
  increment the count; header, transport codes and payload are untouched. The **last**
  path entry is therefore the repeater you actually heard, and `hash_count` is the hop
  count.
- **Max hops:** **63 / 32 / 21** for 1 / 2 / 3-byte hashes. Forwarding a 63-hop 1-byte
  flood overflows the 6-bit count into `path_len 0x40` with no path bytes, so `0x40` is
  not always a fresh 2-byte origin.
- **Hash size:** companions default to 1 byte; a regional preset may ask for 2 or 3.
  Pre-1.14 repeaters **silently drop** 2/3-byte packets, so use more than 1 byte only
  where the region's preset says so.
- **Direct routes:** a direct packet carries the whole path to its destination, and each
  hop removes itself from the front.

### 3.5 Packet hash and duplicate suppression

```
hash = SHA256( payload_type_byte                     // (header >> 2) & 0x0F
             ‖ path_len as uint16 LE                 // TRACE (type 9) only
             ‖ payload )[0..8)
```

- Route bits, transport codes and path are **excluded**, so every relayed copy of a
  packet hashes the same.
- **Seen table:** a ring of **160** hashes, FIFO, no time expiry. A duplicate is dropped
  silently; only the first copy to arrive (and its path and hop count) is delivered.
- Mark your **own sends** seen before queueing them, so their echoes are dropped.
  "Heard repeats" (your packet re-flooded by repeaters) = a received flood whose hash
  matches one of your recent sends.
- Group text and adverts are deterministic, so two sends with identical content are one
  packet to the mesh: every timestamp you emit must be unique (§3.11).
- A MULTIPART-carried ACK dedups on the hash of `MULTIPART type ‖ payload[1..]`.

### 3.6 Region scope (transport codes)

Routes 0 and 3 carry two `uint16` LE codes right after the header:

```
region_key = SHA256(name)[0..16)        '#' prepended when missing ("ottawa" == "#ottawa"), case-sensitive
code[0]    = HMAC-SHA256(region_key, payload_type_byte ‖ payload)[0..2) as uint16 LE
             (0x0000 -> 0x0001, 0xFFFF -> 0xFFFE)
code[1]    = 0
```

- The code covers only type + payload, never the header or path, so it survives
  forwarding. Real packet: region `#ottawa` → code bytes `FA 1A` (`14 FA1A 0000 03…`).
- Repeaters forward **unscoped** floods by default (operators can deny them with
  `region denyf *` or hop-limit them with `flood.max.unscoped`), but forward a
  **scoped** flood only when its code matches a region they carry. Scope only to a
  region your local repeaters actually carry.
- Clients receive scoped and unscoped floods alike. A companion sends unscoped until
  the app sets a flood scope; after that the floods it originates go out as
  TRANSPORT_FLOOD with that code.
- `$` regions carry private keys and are never derived from the name.

### 3.7 Identity

| Item             | Value                                                                                                                                                                                     |
|------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Keypair          | 32 random seed bytes → orlp `ed25519_create_keypair`                                                                                                                                      |
| Private key      | 64 bytes, orlp *expanded* form: `SHA512(seed)` with bytes 0 and 31 clamped (scalar), then the RFC 8032 prefix. The seed is never stored; signatures equal RFC 8032 Ed25519 from that seed |
| Reserved         | `pub_key[0]` = **0x00 or 0xFF** is reserved: regenerate (companions retry up to 10 times)                                                                                                 |
| Node hash        | `pub_key[0..size)`: 1 byte in DM payloads, 1–3 bytes in paths                                                                                                                             |
| Default name     | Uppercase hex of `pub_key[0..4)` (8 characters)                                                                                                                                           |
| DM shared secret | `ed25519_key_exchange(their_pub, my_prv)`: Edwards y → Montgomery u, then X25519 with the clamped `prv[0..32)`; symmetric, 32 bytes                                                       |
| Persistence      | Never regenerate silently: peers key their contacts by public key                                                                                                                         |

### 3.8 ADVERT (payload type 4)

| Offset | Length | Field                                                      |
|--------|--------|------------------------------------------------------------|
| 0      | 32     | `pub_key`                                                  |
| 32     | 4      | `timestamp` (uint32 LE, sender clock)                      |
| 36     | 64     | `signature`: Ed25519 over `pub_key ‖ timestamp ‖ app_data` |
| 100    | 0–32   | `app_data`                                                 |

```
app_data:
flags[1] = type (low nibble) | 0x10 LATLON | 0x20 FEAT1 | 0x40 FEAT2 | 0x80 NAME
[lat int32 LE][lon int32 LE]   if LATLON   (degrees × 1e6, truncated toward zero)
[feat1 uint16 LE]              if FEAT1    (reserved)
[feat2 uint16 LE]              if FEAT2    (reserved)
[name bytes]                   if NAME     (rest of app_data, no terminator)
```

- **Types:** 0 NONE, **1 CHAT** (clients), 2 REPEATER, 3 ROOM, 4 SENSOR.
- **Name:** the longest whole-UTF-8 prefix that fits - at most **31 bytes**, 23 with a
  location. An empty name clears the NAME flag. A client named "PolyCast5" with no
  location sends `app_data = 81 50 6F 6C 79 43 61 73 74 35`.
- **Receiver checks, in order:** payload ≥ 100 bytes; own `pub_key` → drop; seen table;
  app_data truncated to 32 bytes, then the signature verified (failure: no callback, no
  forwarding); app_data must parse and carry a name; for a known contact
  **`timestamp ≤ last advert timestamp` → ignored** (a first-seen key accepts any
  timestamp).
- **Bytes past `app_data[32]`** are unsigned but hashed: anyone can append some to make a
  "new" packet that escapes dedup. Store only the signed 32 bytes and rely on the
  timestamp rule, not the seen table, against replays.
- **Verifier strictness** differs by build (ESP32 nodes use rweather, which skips the
  `S < L` check; nRF52 nodes use the CryptoCell). Honest signers (orlp) always emit a
  reduced `S`, so a strict RFC 8032 verifier is safe.
- **Flood vs. zero-hop:** a flood advert (`0x11`) reaches the whole mesh - repeaters
  forward adverts only while hops < 8 - and a zero-hop advert (`0x12`) only nodes in
  direct range. Both with the same timestamp are the **same packet** (same hash; orlp
  signing is deterministic), so repeaters that heard one drop the other: every advert
  needs a **strictly newer** timestamp.
- **Cadence:** companions **never advert automatically** - only on user action. Repeaters
  send periodic zero-hop adverts and a flood advert every 47 h by default (CLI range
  3–168 h).
- Default companions **auto-add** every CHAT advert as a contact, so anything that
  adverts as CHAT will be sent direct messages (§3.10).

### 3.9 Group channels (GRP_TXT, payload type 5)

```
payload      = channel_hash[1] ‖ MAC[2] ‖ ciphertext[16·k]
channel_hash = SHA256(secret[0..key_len))[0]                     key_len 16 (or 32)
ciphertext   = AES-128-ECB(key = secret[0..16), plaintext zero-padded to a 16-byte multiple)
MAC          = HMAC-SHA256(key = secret zero-extended to 32 bytes, ciphertext)[0..2)
plaintext    = timestamp u32 LE ‖ flags[1] ‖ "sender: message"   (no NUL needed)
flags        = txt_type << 2 | (attempt & 3)                     txt_type 0 = PLAIN
```

- **No IV or nonce** (ECB): identical plaintexts produce identical packets, which every
  node dedups - the timestamp must be unique per send.
- The **MAC covers the ciphertext only** and is truncated to 2 bytes, so a wrong key
  passes about 1 time in 65 536. A plaintext that is already a 16-byte multiple gets no
  extra block.
- **Receive:** require `payload_len > 3` and `(payload_len − 3) % 16 == 0`; mark the hash seen
  *before* trying keys; try up to **4** channels whose hash byte matches, in slot order,
  and the **first MAC-valid** one wins; drop plaintexts shorter than 5 bytes or with
  `txt_type ≠ 0` (attempt bits are ignored). The text runs to the first NUL **or the end
  of the block** - a full block may carry no NUL at all (real `#bot` packet: plaintext
  `019AAC69 00 526F7920422056343A2050` = "Roy B V4: P"). Group text gets no UTF-8 check.
- **Length:** `MAX_TEXT_LEN` = **160 bytes** for the whole `"sender: message"` string, so
  a message is at most `160 − (strlen(name) + 2)` bytes; truncate on a UTF-8 boundary.
  The largest group frame is 181 bytes at 0 hops with 1-byte hashes.
- **Sender label:** the firmware never parses `"name: "`, and it is unauthenticated.
  Split at the first `": "` (meshcore-decoder: within the first 49 characters, with no
  `:`, `[` or `]` before it); otherwise show the whole string.
- **Channel catalogue:**
  - **Public:** secret `8b3387e9c5cdea6ac9e5edbaa115cd72` (base64
    `izOH6cXN6mrJ5e26oRXNcg==`), hash **`0x11`**. Pre-installed on every companion.
  - **Hashtag** `#name`: secret = `SHA256(utf8("#name"))[0..16)`, **`#` included**,
    case-sensitive. `#test` → `9cd8fcf22a47333b591d96a2b848b73f` (hash `0xD9`); `#bot` →
    `eb50a1bcb3e4e5d7bf69a57c9dada211` (hash `0xCA`). The app derives it; the firmware
    only ever sees the 16-byte secret. Clients disagree on case: several open clients
    lowercase the name first, others hash it as typed, so `#Pittsburgh` and
    `#pittsburgh` are different channels. PolyCast5 hashes as typed, but when a derived
    hashtag name has capitals the portal offers the lowercase name most apps join.
  - **Private:** 16 random bytes shared out of band; QR form
    `meshcore://channel/add?name=<urlenc>&secret=<32 hex>[&region_scope=<urlenc>]`.
  - A 32-byte secret changes only the HMAC key and the hash (over all 32 bytes); AES still
    uses the first 16. The companion app handles 16-byte keys only. Never configure an
    all-zero secret.
- **Worked example** (Public, flood, 0 hops, timestamp 1796558460, text
  `"PolyCast5: Hello mesh"`): header `15`, path_len `00`, channel hash `11`, MAC `0EEA`,
  then two ciphertext blocks:
  ```
  RAW (37 B)  = 15 00 11 0EEA D5636E4FC94BF53F330AE2F8ED4C654A433BFEE3670E16D88860E54F520520D0
  packet hash = F21A0016C3E55149
  ```

### 3.10 Direct messages - TXT_MSG, ACK, PATH

```
secret          = ed25519_key_exchange(their_pub, my_prv)         (cache per contact)
TXT_MSG payload = dest_hash[1] ‖ src_hash[1] ‖ MAC[2] ‖ AES-128-ECB(plaintext)
                  dest_hash = their pub[0], src_hash = my pub[0]; MAC and ECB as in §3.9
plaintext       = timestamp u32 LE ‖ (txt_type << 2 | attempt & 3) ‖ text (≤ 160 B, no NUL)
                  [‖ 0x00 ‖ attempt]                               only when attempt > 3
ACK value       = SHA256(timestamp ‖ flags ‖ text ‖ SENDER pub_key)[0..4)
```

- **Receive:** the destination hash must be ours; try every contact whose `pub[0]` equals
  the source hash (up to 24) until one MAC verifies. The text must be valid UTF-8 with
  no control characters other than `\t \n \r`, followed only by zero padding (one
  extended-attempt byte allowed). PLAIN text (txt_type 0) starts at offset 5;
  SIGNED_PLAIN (txt_type 2, sent by room servers) carries a 4-byte author prefix first,
  so its text starts at 9. CLI_DATA / CLI_COMMAND (1 / 3) are not chat and are not ACKed.
- **ACK reply** (after **200 ms**):
  - PLAIN: 6 bytes = ACK value ‖ the extended-attempt byte (0 if none) ‖ 1 random byte.
    SIGNED_PLAIN: 4 bytes, `SHA256(timestamp ‖ flags ‖ prefix ‖ text ‖ RECEIVER pub_key)[0..4)`.
  - DM arrived by **flood** → reply with a **PATH**, flooded, carrying the reverse path
    *and* the ACK as its extra (`extra_type` 3 = ACK).
  - DM arrived **direct** → a plain ACK packet, direct along the contact's known path,
    or flooded when there is none.
- **PATH payload:** the same `dest ‖ src ‖ MAC ‖ ECB` envelope around
  `path_len ‖ path ‖ extra_type (low nibble) ‖ extra`. With no extra, `0xFF` plus 4
  random bytes keep the packet hash unique (receivers read type `0x0F` and ignore it).
  The receiver stores the path as that contact's **out path**; later DMs and ACKs to it
  go DIRECT along it.
  - A PATH that arrived by flood is answered, 500 ms later, with a reciprocal bare PATH
    sent **direct** along the path it delivered.
  - A flooded ACK from a contact we already hold a direct path to means it lacks ours:
    re-send our return path direct, 3 s later.
- **Sender:** a contact with no known path (`out_path_len = 0xFF`) is sent DMs by
  **flood**, otherwise DIRECT along its path. ACK timeout: flood `500 + 16 × airtime` ms;
  direct `500 + (6 × airtime + 250) × (hops + 1)` ms. A retry is a new TXT_MSG with
  `attempt + 1`, so its expected ACK changes too. Match the first 4 ACK bytes whether
  they arrive in an ACK, a PATH extra or a MULTIPART ACK (`payload[0]` low nibble 3).
- **Never** run ECDH against an all-zero public key: it is an order-4 point and yields an
  all-zero secret for any private key.

### 3.11 Timestamps and clocks

- Timestamps are the sender's clock in uint32 Unix seconds. MeshCore's
  `getCurrentTimeUnique()` returns a strictly increasing value per call
  (`t ≤ last → ++last`).
- **Adverts:** a node that already knows you ignores an advert whose timestamp is not
  newer than the last one it accepted - until your clock passes it, name changes are
  not picked up. **Group messages** have no receiver-side timestamp check, but an
  identical `(timestamp, flags, text)` is a duplicate packet.
- Boards with no time source boot at `RTC_TIME_MIN` = **1772323200** (2026-03-01), so
  peer clocks in the field can be wrong too. Companions refuse to move their clock
  backwards.
- **Rule:** use real time when available, else `max(RTC_TIME_MIN, persisted high-water + 1)`;
  persist the high-water mark of every timestamp emitted so the clock never goes back
  across reboots; give adverts and channel messages Unique semantics alike.

### 3.12 Channel access - listen-before-talk & airtime

MeshCore's `Dispatcher::checkSend`, as a client sees it:

1. **Busy check:** the channel is "receiving" while the SX126x latches PREAMBLE_DETECTED
   (for up to one preamble time) or HEADER_VALID (for up to one maximum-payload time);
   a HEADER_ERR clears it. RSSI-threshold and CAD checks exist but are **off** by
   default.
2. **Busy** → back off a random **120, 240 or 360 ms** and check again. Still busy after
   **4000 ms** → flag an error and **transmit anyway**; never drop the packet.
3. **Airtime budget:** companions allow 50 % airtime (`airtime_factor` 1.0) over an
   hour - a pacing aid, not a regulatory limiter. MeshCore does **not** enforce the EU
   10 % duty cycle.
4. Originated packets have no random pre-TX delay; replies use fixed delays (ACK and
   PATH 200 ms, server responses 300 ms). Repeaters add a random forwarding delay of up
   to about 2.5 × airtime per hop, so your own echoes arrive spread out.

### 3.13 Client etiquette

**MUST:**
- Send header version 0, a valid `path_len`, payload ≤ 184 and frame ≤ 255 bytes; keep
  the LoRa CRC on; re-arm RX with PayloadLength 255.
- Sign adverts over exactly `pub ‖ timestamp ‖ app_data`, app_data ≤ 32 bytes; never use
  a key whose `pub[0]` is 0x00 or 0xFF.
- Hash 16-byte channel keys over 16 bytes; mark your own sends seen.
- Give every advert, zero-hop or flood, a strictly newer timestamp.
- If you advert as CHAT, decrypt and ACK direct messages - otherwise every DM a
  companion sends you floods the mesh unacknowledged.

**MUST NOT:**
- Forward or repeat anything: clients never repeat, MeshCore relies on dedicated
  repeaters.
- Send unknown payload types or a non-zero version.
- Send flood adverts automatically or often (clients advert on user action; repeaters
  flood at most every 3 h).
- Use 2/3-byte path hashes unless the regional preset says so.
- ACK group messages (channels have no ACKs) or answer CONTROL / DISCOVER requests.

**SHOULD:**
- Listen before talk (§3.12).
- Offer a manual flood "Advertise" with a rate limit (e.g. one per 30 min), plus at most
  an occasional zero-hop advert.
- Ignore direct packets in transit; cap the contact list and the seen table.

### 3.14 Compatibility checklist

A device is MeshCore-compatible (client role) **only if all of these match**:

- [ ] RF: the network's preset frequency, SF and BW (CR may differ), preamble 32 if SF ≤ 8 else 16, explicit header, CRC on (frames without one dropped), IQ standard, auto LDRO
- [ ] Sync word `0x12` (registers `0x14 0x24`)
- [ ] Framing: header `0bVVPPPPRR` with version 0, transport codes on routes 0/3, `path_len` encoding, payload ≤ 184, frame ≤ 255
- [ ] Packet hash `SHA256(type ‖ payload)[0..8)` (TRACE adds `path_len`); 160-entry seen table; own sends pre-marked
- [ ] Ed25519 identity (orlp expanded key) with `pub[0]` not 0x00 / 0xFF; adverts signed over `pub ‖ ts ‖ app_data`, app_data ≤ 32
- [ ] GRP_TXT: SHA-256 hash byte, AES-128-ECB with zero padding, 2-byte HMAC over the ciphertext; Public key and hashtag derivation
- [ ] DMs: X25519 secret from the Ed25519 keys, TXT_MSG envelope, truncated-SHA-256 ACK, PATH(+ACK) reply to a flooded DM
- [ ] Unique, never-decreasing timestamps across reboots
- [ ] Listen-before-talk with 120/240/360 ms backoff, transmit anyway after 4 s
- [ ] Never repeat

---

## 4. PolyCast5 mesh implementation

How the firmware puts §2 and §3 on the radio. Both meshes share one layer and one web
portal. Each protocol has a pure, host-testable wire module (`*_wire.c`: no RTOS, radio
or NVS) and a module that owns the radio, NVS and run loop.

### 4.1 Shared layer (`lora_mesh`)

- **Mode:** `lora_mesh_mode_load_nvs()` / `lora_mesh_mode_save_nvs()` and `g_lora_mesh_mode`
  (see "How PolyCast5 switches").
- **Dispatch:** listen start / stop / resume, node id, text limits, DM-peer check and the
  portal config calls all forward to the active protocol.
- **Data plane** the portal reads: a message ring (**24** entries, text ≤ 200 bytes,
  oldest overwritten, monotonic `seq` cursor), a node roster (**32** nodes, least
  recently heard evicted) and an outbound text queue (depth **4**; the portal is the
  producer, the protocol run loop the sole consumer and the **only TX producer**).
  Messages and the Meshtastic roster live in RAM only.
- **Regulatory airtime limiter:** a rolling hour of one-minute buckets. A frame that
  would push the hour past the region's `duty_pct` (**10 %** in EU and TH, unlimited
  elsewhere) is refused ("duty cycle") - every frame type, both meshes. PCP is not
  limited.
- **Wall clock:** valid once ≥ 2024-01-01. The portal page posts the browser's time
  (`/api/time`), used only if SNTP never set the clock this power cycle.
- **Helpers** ([`lora_mesh_util.c`](src/lora_mesh_util.c)): the shared LDRO rule
  (`2^SF × 1000 ≥ 16 × BW_Hz`), BW → SX126x enum (62.5 / 125 / 250 / 500 kHz only),
  UTF-8 truncation, JSON escaping (invalid UTF-8 becomes U+FFFD), base64 (standard and
  URL-safe in, standard out) and hex.
- **Crypto** ([`lora_mesh_crypto.c`](src/lora_mesh_crypto.c)): PSA AES-128-ECB, AES-CTR
  (128/256, protocol counter block via the multi-part API), HMAC-SHA256 (always the
  full 32-byte MAC - PSA refuses MACs under 4 bytes - with prefixes compared in constant
  time), SHA-256 and RNG; never in place (IDF's PSA assumes exclusive buffers). Ed25519
  is orlp from [`components/ed25519`](../ed25519), vendored unmodified and built `-O2`.
- **RF:** TX power is 22 dBm in every mode (see the §1.2.1 disclaimer). Both meshes
  enable SX126x RX boosted gain (register `0x08AC` = `0x96`), the MeshCore companion and
  Meshtastic default; PCP keeps the default gain. Image
  calibration stays the region's band, which contains every legal mesh frequency, so
  retunes never recalibrate. Retunes run on the run loop, never mid-TX: standby →
  frequency → modem params (computed LDRO) → packet params (RX length 255) → RX.

### 4.2 Meshtastic in PolyCast5

- **Radio:** any preset legal in the region (§2.1); a stored preset that is not legal
  there falls back to LongFast. Optional frequency-slot **pin** (1-based, 0 = auto from
  the primary name): refused above `numSlots`, and reset to auto when a preset change
  leaves it out of range.
- **Channels:** up to 8. Slot 0 is the PRIMARY (always present; factory `""` + `AQ==`),
  slots 1–7 secondaries. Names ≤ 11 UTF-8 bytes (`"Default"` is stored as `""`). Keys
  are entered as standard or URL-safe base64 (padding optional) or `0x` hex, 0–32 bytes,
  stored as entered and expanded per §2.3 on use. Text starting `0x`/`0X` is hex when
  the rest is valid hex; otherwise it is base64 only if its length is a multiple of 4
  or it decodes to 16 or 32 bytes. The portal shows standard padded base64 of
  the stored bytes, or `0x` hex when that base64 would read back as hex (`0x` plus only
  hex digits). A secondary added without a key borrows the primary's. Renaming the
  primary retunes the radio (the portal warns).
- **RX:** frames with `len ≥ 16` and `from ≠ 0`; every sender goes to the roster. Every
  hash-matching channel is tried in index order (§2.3); the first decode wins unless
  its TEXT payload is invalid UTF-8 and a later channel's TEXT decode is valid. TEXT is
  logged when broadcast or addressed to our node number, deduped on `(from, id)`. Our
  own packet relayed back bumps the sent message's "heard" count. NodeInfo fills roster
  names; Position is decoded for debug logs only. Decoding runs on the event-handler
  task.
- **TX:** text is **broadcast** only, flags `0x63`, `relay_node` = our low byte,
  `bitfield` always emitted, a fresh random non-zero id per frame, at most **200 bytes**
  per message (inside the 232-byte ceiling of §2.6).
- **NodeInfo:** `User` = id `!%08x`, long name `PolyCast5`, short name `PC5`, role
  **CLIENT_MUTE** (1), `is_unmessagable` = true (no PKI key, so firmware users cannot DM
  us). Sent on the primary at session start, on the portal's Announce (≤ 1 per minute)
  and every **3 h**; on a secondary before the first text sent there each session (and
  again after a channel or preset change), so members who share only that channel learn
  the name; and as a unicast reply to `want_response` on the request's channel with
  `request_id` set (≤ 1 reply per minute overall, 1 per requester per 12 h).
- **Node number:** the low 4 bytes of the Wi-Fi STA MAC, big-endian (0 and `0xFFFFFFFF`
  are replaced).

### 4.3 MeshCore in PolyCast5

- **Radio:** a region preset (§3.2) or a custom channel: any frequency whose `±BW/2`
  fits the region's mesh band, BW 62.5 / 125 / 250 / 500 kHz, SF 5–12, CR 4/5–4/8. The
  flood path-hash size comes from the preset (portal override 1–3). An optional
  **region scope** (≤ 23 bytes, no `$` private regions, only the characters repeaters
  accept: `-`, `#`, digits and bytes ≥ `A`, per `RegionMap::is_name_char`) turns every
  flood we originate into TRANSPORT_FLOOD with `code[0]` per §3.6. A stored scope that
  breaks that rule is dropped at boot (floods go unscoped); the rest of the radio config
  is kept. The portal's radio label shows the path-hash size when it is above 1. The SX1262 sync registers are written
  directly as `0x14 0x24` at init and read back.
- **Identity:** generated on the **first portal session** from seeds drawn while the
  SoftAP has RF on (true TRNG), trying up to 10 seeds until `pub[0]` is not reserved;
  saved once as `prv64 ‖ pub32` and checked at boot (ECDH against MeshCore's fixed test
  keypair both ways, plus a sign/verify round trip). An invalid stored identity is
  replaced on the next session. Node id = lowercase hex of `pub[0..4)`; default name =
  the same, uppercase. A user name is 1–31 bytes of valid UTF-8 without control
  characters or `[ ] \ : , ? *`.
- **Adverts:** type CHAT, name only (no location), always a fresh Unique timestamp. A
  zero-hop advert at session start (at most once per 5 min); from the portal, zero-hop at
  most once a minute and flood at most once per 30 min.
- **Contacts:** up to **32**, created or refreshed by any named, signature-valid advert
  (repeaters, rooms and sensors too, shown with a role label); a known contact's advert
  must be newer than its last. When full, the least recently heard non-chat contact is
  evicted first. Only CHAT contacts can be DMed. Advert verify = an `S < L` check, then
  orlp `ed25519_verify` (~3.2 KB of stack, hence the 8 KiB `lora_task`).
- **Channels:** slot 0 is **Public** (fixed); up to 7 more, each a hashtag (name `#…`,
  empty key) or a key given as 32/64 hex characters or base64 of 16/32 bytes. All-zero
  and duplicate keys are refused; names are 1–31 bytes. A 32-byte key whose upper half
  is zero is stored as 16 bytes. Text cap = `160 − (strlen(name) + 2)` bytes. RX tries up
  to 4 hash-matching channels (§3.9) and splits the `"sender: "` prefix for display.
- **DMs:** text ≤ 160 bytes of valid UTF-8; **3 attempts** (attempt 0–2) sharing one
  timestamp, flooded while the contact's path is unknown and direct otherwise. A direct
  attempt that times out drops the path, so the retry floods. Timeouts follow §3.10,
  counted from the end of our transmission; at most 4 DMs await ACKs at once. After the
  last timeout the DM shows failed, but an ACK for any attempt that went on air still
  marks it delivered for 30 s (up to 4 given-up DMs are kept). Incoming
  DMs are ACKed on every attempt but logged once per `(peer, timestamp, text)`; ACK and
  PATH replies follow §3.10.
- **TX path:** an 8-entry outbox ordered by MeshCore's dispatcher priority (direct
  before flood, adverts last); own packets are pre-marked seen and the last 16 are kept
  for "heard repeats". Before each frame: listen-before-talk per §3.12 (the run loop
  polls the SX1262's PREAMBLE_DETECTED / HEADER_VALID flags), then the regional
  duty-cycle check (§4.1). MeshCore's 50 % airtime budget is not implemented.
- **RX:** the event handler drops frames that failed CRC or whose header announced no
  CRC, queues the rest; the run loop parses, counts own echoes, dedups (160-entry ring)
  and dispatches ADVERT, GRP_TXT, TXT_MSG, PATH, ACK and MULTIPART-ACK. Direct packets
  in transit are ignored except for ACKs.
- **Clock:** the wall clock when valid, else a fallback that starts past
  `RTC_TIME_MIN`, the persisted high-water and the newest contact stamp, and advances
  with uptime. Every emitted timestamp is Unique, and its high-water is persisted.

### 4.4 Web portal

- **SoftAP:** SSID **`PolyCast5-Meshtastic`** or **`PolyCast5-MeshCore`**, WPA/WPA2-PSK,
  channel 1, up to 4 clients. The 12-character random password is generated once
  (`mesh_portal/pass`) and shown with the IP (usually `192.168.4.1`) on the LCD page.
- **Session:** opening the Mesh page starts the portal and the radio session
  (`lora_mesh_listen_start()`: continuous RX plus an announce). Leaving the page, or
  light sleep, stops both: the radio idles in standby, and unsent text and pending DM
  retries are dropped.
- One protocol-agnostic page drives both meshes from `/api/config`; untrusted text is
  rendered with `textContent` only.
- **Import** (Settings) takes a pasted channel link; QR images are not scanned. A
  Meshtastic `https://meshtastic.org/e/#<ChannelSet>` replaces the primary and adds the
  rest (overwriting a same-named secondary), then applies the link's preset and slot if
  the preset is legal here (an invalid slot falls back to automatic); `…/e/?add=true#…`
  only adds named channels not already present. Each link channel's key is resolved by
  Meshtastic's own rule (an empty key takes the link primary's), and every channel that
  becomes one of our secondaries stores that key explicitly (`0x00` = none), so it never
  borrows this device's primary. Channels that are encrypted under `use_aead` and
  over-long names are skipped (a replace whose primary is skipped imports nothing); a
  custom-modem, fixed-frequency or offset link imports channels only, after a prompt;
  the region never changes. A MeshCore
  `meshcore://channel/add?name=…&secret=<32 / 64 hex>[&region_scope=…]` adds the channel
  (§4.3 rules); its `region_scope` is offered as the radio-wide scope.

| Endpoint                     | Purpose                                                                                                                                                                                               |
|------------------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `GET /`                      | The single-page UI                                                                                                                                                                                    |
| `GET /api/config`            | Active protocol's config: node, name, region, text / DM limits, radio (presets legal here, freq / BW / SF / CR, slot pin or path hash + scope, band edges, duty %), channels (name, label, key, hash) |
| `POST /api/config`           | One JSON action (≤ 1024 bytes): `set_name` (MeshCore), `set_radio`, `set_channel`, `add_channel`, `del_channel`, `advert` (`flood` for MeshCore) → `{"ok":true}` or `{"ok":false,"err":"…"}`          |
| `POST /api/send?ch=N`        | Raw UTF-8 body (≤ 512 bytes) to channel slot N                                                                                                                                                        |
| `POST /api/send?dm=XXXXXXXX` | Direct message to a MeshCore contact (key = first 4 public-key bytes, hex)                                                                                                                            |
| `POST /api/time`             | Browser clock, decimal Unix seconds                                                                                                                                                                   |
| `GET /api/messages?since=N`  | Messages with `seq > N`, oldest first                                                                                                                                                                 |
| `GET /api/nodes`             | The roster: names, RSSI / SNR, hops, age, DM-able                                                                                                                                                     |

Send refusals: `empty`, `not listening`, `no channel`, `unknown contact`, `too long`,
`busy`.

### 4.5 Threading and stacks

| Task                                  | Stack                                                    | Role                                                                                                                                                                                                  |
|---------------------------------------|----------------------------------------------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `lora_task` (prio MEDIUM)             | **3 KiB** for PCP and Meshtastic, **8 KiB** for MeshCore | Radio bring-up, then the active mesh's run loop: the only TX producer, retunes, TX watchdog (airtime + 10 s). MeshCore also does all RX decoding, Ed25519 verify, ECDH, identity and NVS flushes here |
| `lora_event_handler` (prio INTERRUPT) | 3 KiB                                                    | DIO1 → IRQ status → the mode's handler. Meshtastic decrypts and decodes inline; MeshCore only copies the frame (+ RSSI / SNR) into a 6-deep RX queue and re-arms RX                                   |
| HTTP server (portal)                  | 8 KiB                                                    | Validates and persists config under the protocol's config mutex, queues text; never touches the radio - retunes are flagged for the run loop                                                          |

Each mesh module serialises radio command sequences with its own `s_radio_mtx` and
guards its config with `s_cfg_mtx`. Large tables (channels, contacts, outbox, seen ring,
RX queue storage, decrypt scratch) are PSRAM statics; the buffers handed to SPI (RX read
targets, TX frames) stay in internal RAM. MeshCore's run loop blocks on its RX queue for
up to 50 ms per pass; Meshtastic's ticks every 100 ms.

### 4.6 NVS keys

| Namespace / key       | Type         | Contents                                                                                                                     |
|-----------------------|--------------|------------------------------------------------------------------------------------------------------------------------------|
| `mesh_portal/enabled` | u8           | Mesh mode: 0 Off (PCP), 1 Meshtastic, 2 MeshCore                                                                             |
| `mesh_portal/pass`    | string       | Portal Wi-Fi password                                                                                                        |
| `lora_cfg/region`     | u8           | Region, all modes (§1.2)                                                                                                     |
| `lora_cfg/sf`         | u8           | PCP spreading factor (§1.2)                                                                                                  |
| `mt_cfg/radio`        | blob, 4 B    | `ver` 1, preset, `slot_pin` u16 (0 = auto)                                                                                   |
| `mt_cfg/chans`        | blob, 369 B  | `ver` 1, 8 × {used, psk_len 0–32, name[12], psk[32]}                                                                         |
| `mc_cfg/id`           | blob, 96 B   | `prv64 ‖ pub32`; written once, never regenerated silently                                                                    |
| `mc_cfg/name`         | string       | Node name (absent = default)                                                                                                 |
| `mc_cfg/radio`        | blob, 40 B   | `ver` 1, preset (−1 = custom), sf, cr, path hash, 3 reserved, freq_hz u32, bw_hz u32, scope[24]                              |
| `mc_cfg/chans`        | blob, 529 B  | `ver` 1, 8 × {used, key_len 16/32, name[32], secret[32]}                                                                     |
| `mc_cfg/contacts`     | blob, 4418 B | `ver` 1, count, 32 × {pub[32], name[32], type, last_adv_ts u32, last_heard u32, out_path_len (0xFF = unknown), out_path[64]} |
| `mc_cfg/clk`          | u32          | Highest timestamp ever emitted                                                                                               |

One versioned blob per record: `nvs_set_*` writes flash immediately, so multi-key
updates would not be atomic. A blob with an unknown version or size loads defaults.
Contacts are flushed at most every 10 s.

### 4.7 Out of scope

- **Meshtastic:** direct messages (PKI: Curve25519 + AES-CCM and a `public_key` in
  `User`; PolyCast5 announces `is_unmessagable` instead), XEdDSA packet signing (so
  STRICT-policy nodes drop our packets), experimental `use_aead` channels, sending
  position or telemetry, and relaying (we are CLIENT_MUTE).
- **MeshCore:** room-server and repeater login and requests (ANON_REQ, REQ, RESPONSE),
  CLI text, GRP_DATA, TRACE, multipart other than ACK, adverts with a location, identity
  import / export, scanning channel QR images (paste the link, §4.4), per-channel region
  scope, and repeating (clients never repeat).

---

## Appendix - PHY side-by-side

| Parameter   | PCP              | Meshtastic                                | MeshCore                                        |
|-------------|------------------|-------------------------------------------|-------------------------------------------------|
| Frequency   | Per-region       | Per-region slot (§2.2)                    | Preset or custom (§3.2)                         |
| Sync word   | 0x62             | 0x2B                                      | 0x12                                            |
| SF          | 7 (7–12)         | 11 (LongFast; 7–12 by preset)             | By preset (5–12)                                |
| Bandwidth   | 125 kHz          | 250 kHz (125 / 250 / 500 by preset)       | By preset (62.5 / 125 / 250 / 500 in PolyCast5) |
| Coding rate | 4/5              | 4/5 (4/8 on LongSlow, LongMod, LongTurbo) | 4/5 – 4/8 by preset                             |
| Preamble    | 12 symbols       | 16 symbols                                | 32 symbols if SF ≤ 8, else 16                   |
| Header      | Explicit         | Explicit                                  | Explicit                                        |
| CRC         | On               | On                                        | On (frames without one dropped)                 |
| IQ          | Normal           | Normal                                    | Normal                                          |
| LDRO        | On for SF11/SF12 | Auto: `2^SF / BW ≥ 16 ms`                 | Auto: `2^SF / BW ≥ 16 ms`                       |
| Crypto      | AES-128-CCM      | AES-128/256-CTR                           | AES-128-ECB + HMAC-SHA256; Ed25519; X25519      |
| Auth tag    | 4-byte MIC       | none                                      | 2-byte HMAC (+ Ed25519 signature on adverts)    |

## Source files

| File                                                                                               | Responsibility                                                                                           |
|----------------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------|
| [`lora_task.c`](src/lora_task.c) / [`.h`](include/lora_task.h)                                     | Radio bring-up, mode select, task stacks, IRQ dispatch                                                   |
| [`lora_pcp.c`](src/lora_pcp.c) / [`.h`](include/lora_pcp.h)                                        | PCP framing, AES-CCM, ACK/retry state; region table (incl. mesh band edges, duty cycle)                  |
| [`lora_radio.c`](src/lora_radio.c) / [`.h`](include/lora_radio.h)                                  | PCP low-level TX / RX-mode helpers, radio health log                                                     |
| [`lora_mesh.c`](src/lora_mesh.c) / [`.h`](include/lora_mesh.h)                                     | Shared mesh layer: mode NVS, portal dispatch, message log, roster, TX queue, airtime limiter, wall clock |
| [`lora_mesh_util.c`](src/lora_mesh_util.c)                                                         | UTF-8, JSON escape, base64, hex, LDRO and BW helpers                                                     |
| [`lora_mesh_crypto.c`](src/lora_mesh_crypto.c) / [`.h`](include/lora_mesh_crypto.h)                | PSA shim: AES-ECB, AES-CTR, HMAC-SHA256, SHA-256, RNG                                                    |
| [`lora_meshtastic.c`](src/lora_meshtastic.c) / [`.h`](include/lora_meshtastic.h)                   | Meshtastic module: config + NVS, radio, RX decode, text / NodeInfo TX, portal config                     |
| [`lora_meshtastic_wire.c`](src/lora_meshtastic_wire.c) / [`.h`](include/lora_meshtastic_wire.h)    | Meshtastic wire layer (host-testable): presets, slots, PSK / hash, AES-CTR, header, protobufs            |
| [`lora_meshcore.c`](src/lora_meshcore.c) / [`.h`](include/lora_meshcore.h)                         | MeshCore module: identity, config + NVS, contacts, radio, RX queue, LBT, outbox, DMs, portal config      |
| [`lora_meshcore_wire.c`](src/lora_meshcore_wire.c) / [`.h`](include/lora_meshcore_wire.h)          | MeshCore wire layer (host-testable): framing, hash, scope codes, channels, adverts, DM / ACK / PATH      |
| [`lora_mesh_portal.c`](src/lora_mesh_portal.c) / [`.h`](include/lora_mesh_portal.h)                | Wi-Fi SoftAP + HTTP API for the active mesh                                                              |
| [`lora_mesh_portal_html.c`](src/lora_mesh_portal_html.c) / [`.h`](include/lora_mesh_portal_html.h) | The portal's single-page web UI                                                                          |
| [`idf_component.yml`](idf_component.yml)                                                           | `espressif/cjson` dependency (portal config JSON)                                                        |
| [`components/ed25519`](../ed25519)                                                                 | orlp/ed25519 (zlib licence), vendored unmodified: keypair, sign, verify, key exchange                    |

The Meshtastic-only portal (`lora_meshtastic_portal.c` / `.h`,
`lora_meshtastic_portal_html.c` / `.h`) was replaced by `lora_mesh_portal*`; its NVS keys
(`mesh_portal/enabled`, `mesh_portal/pass`) carry over unchanged.
