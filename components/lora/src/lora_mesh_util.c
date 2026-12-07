// Pure text/encoding/radio helpers shared by the LoRa mesh modules and the portal
// (declared in lora_mesh.h). No FreeRTOS/NVS/ESP dependencies, so host tests compile
// this file as-is.

#include <limits.h>
#include <string.h>

#include "lora_mesh.h"

// ── UTF-8 ──────────────────────────────────────────────────────────────────

size_t lora_mesh_utf8_trunc_len(const uint8_t *s, size_t len, size_t max)
{
    // Already fits: keep everything
    if (len <= max) {
        return len;
    }

    // s[max] is the first byte cut off: while it is a continuation byte (0b10xxxxxx) the
    // character it belongs to straddles the cut, so back up to that character's lead byte.
    // At most 3 steps (a 4-byte sequence); a longer run is invalid UTF-8 anyway.
    size_t i = max;
    size_t floor = (max > 3) ? max - 3 : 0;
    while (i > floor && (s[i] & 0xC0) == 0x80) {
        i--;
    }
    return i; // Bytes to keep
}

// Length (1..4) of the well-formed UTF-8 sequence at s, or 0 with *skip = length of the
// maximal ill-formed subpart (Unicode 3.9 best practice: one U+FFFD per subpart).
// Rejects overlongs (C0/C1, E0 80..9F, F0 80..8F), surrogates (ED A0..BF) and > U+10FFFF.
// s is NUL-terminated and NUL is never a continuation byte, so reads stop at the terminator.
static size_t mesh_utf8_seq_len(const uint8_t *s, size_t *skip)
{
    uint8_t c = s[0];
    uint8_t lo = 0x80, hi = 0xBF; // Allowed range of the second byte
    size_t need; // Continuation bytes after the lead

    // Classify the lead byte; a few leads narrow the second byte's range
    if (c < 0x80) {
        return 1; // ASCII
    } else if (c >= 0xC2 && c <= 0xDF) {
        need = 1; // 2-byte sequence
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 2; // 3-byte sequence
        if (c == 0xE0) {
            lo = 0xA0; // Rejects overlongs
        } else if (c == 0xED) {
            hi = 0x9F; // Rejects surrogates D800..DFFF
        }
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 3; // 4-byte sequence
        if (c == 0xF0) {
            lo = 0x90; // Rejects overlongs
        } else if (c == 0xF4) {
            hi = 0x8F; // Caps at U+10FFFF
        }
    } else {
        *skip = 1; // Stray continuation byte, C0/C1 or F5..FF
        return 0;
    }

    // Check each continuation byte against its allowed range
    for (size_t i = 1; i <= need; i++) {
        if (s[i] < lo || s[i] > hi) {
            *skip = i; // Lead + valid continuations so far; s[i] starts the next unit
            return 0;
        }
        // Only the second byte has a narrowed range; later ones are 80..BF
        lo = 0x80;
        hi = 0xBF;
    }
    return need + 1; // Lead + continuations
}

size_t lora_mesh_json_escape(const char *in, char *out, size_t out_sz)
{
    static const char hex[] = "0123456789abcdef"; // Digits for u00XX escapes

    // No buffer, or no room even for the NUL
    if (out == NULL || out_sz == 0) {
        return 0;
    }

    const uint8_t *s = (const uint8_t *)((in != NULL) ? in : ""); // NULL escapes as ""
    size_t lim = out_sz - 1; // Room for the NUL
    size_t o = 0;

    // One unit per pass: an ASCII byte, a UTF-8 sequence or an ill-formed subpart
    while (*s != '\0') {
        char esc[6]; // Longest escape is 6 chars (u00XX form)
        const char *src = esc; // Bytes to emit for this unit
        size_t n = 0;          // Output length of this unit
        size_t adv;            // Input bytes consumed

        if (*s < 0x80) {
            // ASCII: escape quote, backslash and control chars, copy the rest
            uint8_t c = *s;
            adv = 1;
            esc[0] = '\\';
            if (c == '"' || c == '\\') {
                esc[1] = (char)c;
                n = 2;
            } else if (c == '\n') {
                esc[1] = 'n';
                n = 2;
            } else if (c == '\r') {
                esc[1] = 'r';
                n = 2;
            } else if (c == '\t') {
                esc[1] = 't';
                n = 2;
            } else if (c < 0x20) {
                memcpy(esc + 1, "u00", 3); // Other control chars as u00XX
                esc[4] = hex[c >> 4];
                esc[5] = hex[c & 0x0F];
                n = 6;
            } else {
                src = (const char *)s; // Copied through as-is
                n = 1;
            }
        } else {
            // Non-ASCII: invalid UTF-8 becomes U+FFFD, U+2028/2029 are escaped, the rest copied
            size_t skip = 0;
            size_t len = mesh_utf8_seq_len(s, &skip);
            if (len == 0) {
                src = "\\ufffd"; // Invalid / overlong / surrogate / truncated
                n = 6;
                adv = skip;
            } else if (len == 3 && s[0] == 0xE2 && s[1] == 0x80 && (s[2] == 0xA8 || s[2] == 0xA9)) {
                src = (s[2] == 0xA8) ? "\\u2028" : "\\u2029"; // JS line terminators
                n = 6;
                adv = 3;
            } else {
                src = (const char *)s;
                n = len;
                adv = len;
            }
        }

        if (o + n > lim) {
            break; // Never split an escape or a multi-byte character
        }
        // Emit the unit and step past its input bytes
        memcpy(out + o, src, n);
        o += n;
        s += adv;
    }

    out[o] = '\0';
    return o;
}

// ── Base64 / hex ───────────────────────────────────────────────────────────

// ASCII whitespace (the C-locale isspace() set)
static bool mesh_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

// Standard (+/) and URL-safe (-_) alphabets; -1 for anything else
static int mesh_b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+' || c == '-') {
        return 62;
    }
    if (c == '/' || c == '_') {
        return 63;
    }
    return -1;
}

int lora_mesh_b64_decode(const char *in, uint8_t *out, size_t cap)
{
    if (in == NULL) {
        return -1;
    }

    // Trim surrounding whitespace; interior whitespace is malformed
    const char *b = in;
    while (mesh_is_space(*b)) {
        b++;
    }
    size_t n = strlen(b);
    while (n > 0 && mesh_is_space(b[n - 1])) {
        n--;
    }

    // Optional padding: at most 2 '=', and then the padded length must be a multiple of 4
    size_t pad = 0;
    while (n > 0 && b[n - 1] == '=' && pad < 2) {
        n--;
        pad++;
    }
    if ((pad != 0 && ((n + pad) % 4) != 0) || (n % 4) == 1) { // n % 4 == 1: one leftover char holds only 6 bits
        return -1;
    }

    // Exact decoded size, checked up front so the loop needs no bounds check
    size_t out_len = (n / 4) * 3 + ((n % 4) ? (n % 4) - 1 : 0);
    if (out_len > cap || out_len > (size_t)INT_MAX || (out == NULL && out_len != 0)) {
        return -1;
    }

    // Shift in 6 bits per char and emit each completed byte
    size_t o = 0;
    uint32_t acc = 0; // Bit accumulator
    int bits = 0;     // Pending bits not yet emitted
    for (size_t i = 0; i < n; i++) {
        int v = mesh_b64_val(b[i]);
        if (v < 0) {
            return -1; // Not in either alphabet (interior whitespace, stray '=')
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    // Leftover (< 8) low bits are ignored, like most decoders (non-canonical tails accepted)
    return (int)o;
}

size_t lora_mesh_b64_encode(const uint8_t *in, size_t len, char *out, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    if (out == NULL || len > (SIZE_MAX / 4) - 3) { // Keeps need + 1 from overflowing
        return 0;
    }
    size_t need = ((len + 2) / 3) * 4; // 4 chars per started 3-byte group
    if (cap < need + 1 || (in == NULL && len != 0)) {
        if (cap > 0) {
            out[0] = '\0'; // Leave an empty string, never a partial encoding
        }
        return 0;
    }

    // Pack up to 3 bytes into 24 bits and emit 4 chars, '=' standing in for missing bytes
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) {
            v |= (uint32_t)in[i + 1] << 8;
        }
        if (i + 2 < len) {
            v |= in[i + 2];
        }
        out[o++] = tbl[(v >> 18) & 0x3F];
        out[o++] = tbl[(v >> 12) & 0x3F];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 0x3F] : '=';
        out[o++] = (i + 2 < len) ? tbl[v & 0x3F] : '=';
    }
    out[o] = '\0';
    return o;
}

// Hex digit value (either case); -1 for anything else
static int mesh_hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

int lora_mesh_hex_decode(const char *in, uint8_t *out, size_t cap)
{
    if (in == NULL) {
        return -1;
    }

    size_t o = 0;
    int hi = -1; // Pending high nibble
    // Pair digits into bytes; whitespace is skipped anywhere, even between a byte's digits
    for (const char *p = in; *p != '\0'; p++) {
        if (mesh_is_space(*p)) {
            continue;
        }
        int v = mesh_hex_val(*p);
        if (v < 0) {
            return -1; // Bad digit
        }
        if (hi < 0) {
            hi = v; // First digit of a byte
            continue;
        }
        if (o >= cap || out == NULL || o >= (size_t)INT_MAX) { // No room, no buffer, or int overflow
            return -1;
        }
        out[o++] = (uint8_t)((hi << 4) | v);
        hi = -1;
    }
    return (hi < 0) ? (int)o : -1; // Odd digit count
}

size_t lora_mesh_hex_encode(const uint8_t *in, size_t len, char *out, size_t cap)
{
    static const char hex[] = "0123456789abcdef";

    if (out == NULL || len > (SIZE_MAX - 1) / 2) { // Keeps len * 2 + 1 from overflowing
        return 0;
    }
    if (cap < len * 2 + 1 || (in == NULL && len != 0)) {
        if (cap > 0) {
            out[0] = '\0'; // Leave an empty string, never a partial encoding
        }
        return 0;
    }

    // Two lowercase digits per byte, high nibble first
    for (size_t i = 0; i < len; i++) {
        out[2 * i]     = hex[in[i] >> 4];
        out[2 * i + 1] = hex[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
    return len * 2;
}

// ── Radio ──────────────────────────────────────────────────────────────────

uint8_t lora_mesh_ldro(uint8_t sf, uint32_t bw_hz)
{
    if (bw_hz == 0) {
        return 0; // No bandwidth: leave LDRO off
    }
    if (sf >= 32) {
        return 1; // Absurd SF: symbol time is huge
    }
    // 2^SF / BW >= 16 ms  <=>  2^SF * 1000 >= 16 * BW (Hz); 64-bit so no SF/BW overflows
    return (((uint64_t)1 << sf) * 1000u >= (uint64_t)16u * bw_hz) ? 1 : 0;
}

bool lora_mesh_bw_to_sx126x(uint32_t bw_hz, sx126x_lora_bw_t *out)
{
    sx126x_lora_bw_t bw;
    // Only these four bandwidths are supported; anything else fails
    switch (bw_hz) {
    case 62500:
        bw = SX126X_LORA_BW_062;
        break;
    case 125000:
        bw = SX126X_LORA_BW_125;
        break;
    case 250000:
        bw = SX126X_LORA_BW_250;
        break;
    case 500000:
        bw = SX126X_LORA_BW_500;
        break;
    default:
        return false;
    }
    if (out != NULL) { // NULL out just validates bw_hz
        *out = bw;
    }
    return true;
}
