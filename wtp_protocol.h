// wtp_protocol.h — Watchy Transfer Protocol
// Shared between CYD (PPP sender) and Watchy (receiver).
// Transfers 200x200 1-bit watchface bitmaps over ESP-NOW.
//
// Magic byte 0xAA at byte[0] of every WTP packet.
// RemoteCmd packets never start with 0xAA (they use 0x01-0xF9),
// so the CYD recv callback can route cleanly with a single check.

#ifndef WTP_PROTOCOL_H
#define WTP_PROTOCOL_H

#include <stdint.h>
#include <string.h>

// ── Constants ─────────────────────────────────────────────────────────────────
#define WTP_MAGIC           0xAA
#define WTP_CHANNEL         1
#define WTP_IMAGE_BYTES     5000    // 200 * 200 / 8
#define WTP_CHUNK_DATA      240     // image bytes per CHUNK packet
#define WTP_NUM_CHUNKS      21      // ceil(5000 / 240)
#define WTP_LAST_CHUNK_LEN  200     // 5000 - 20 * 240
#define WTP_MAX_SLOTS       5       // SPIFFS slots 0-4
#define WTP_TIMEOUT_MS      30000   // 30s receive window on Watchy
#define WTP_ACK_TIMEOUT_MS  2000    // CYD waits this long for ACK before retry
#define WTP_MAX_RETRIES     3       // retransmits per chunk before abort
#define WTP_PING_RETRIES    6       // broadcasts before "no Watchy found"
#define WTP_PING_INTERVAL   500     // ms between PINGs

// ── Packet type bytes ─────────────────────────────────────────────────────────
#define WTP_PING            0x01    // CYD -> broadcast: looking for Watchy
#define WTP_PONG            0x02    // Watchy -> CYD: I'm here
#define WTP_START           0x03    // CYD -> Watchy: begin transfer for slot N
#define WTP_CHUNK           0x04    // CYD -> Watchy: image fragment
#define WTP_END             0x05    // CYD -> Watchy: all chunks sent
#define WTP_ACK             0x06    // Watchy -> CYD: chunk received OK
#define WTP_NAK             0x07    // Watchy -> CYD: please resend chunk
#define WTP_DONE            0x08    // Watchy -> CYD: written to SPIFFS OK
#define WTP_ERROR           0x09    // Watchy -> CYD: something failed

// WTP_ERROR codes
#define WTP_ERR_CRC         0x01
#define WTP_ERR_SPIFFS      0x02
#define WTP_ERR_SLOT        0x03
#define WTP_ERR_OOM         0x04

// ── Packet structs (all packed, all <= 250 bytes) ─────────────────────────────
#pragma pack(push, 1)

struct WtpPing {
    uint8_t magic;          // WTP_MAGIC
    uint8_t type;           // WTP_PING
    uint8_t pad[4];
};

struct WtpPong {
    uint8_t  magic;
    uint8_t  type;          // WTP_PONG
    uint8_t  slots_free;    // bitmask: bit N set = slot N is empty
    uint8_t  num_slots;     // WTP_MAX_SLOTS
    uint8_t  pad[2];
};

struct WtpStart {
    uint8_t  magic;
    uint8_t  type;          // WTP_START
    uint8_t  slot;          // 0-4
    uint8_t  num_chunks;    // WTP_NUM_CHUNKS
    uint32_t crc32;
};

struct WtpChunk {
    uint8_t  magic;
    uint8_t  type;                      // WTP_CHUNK
    uint8_t  chunk_idx;                 // 0-20
    uint8_t  data_len;                  // 240 for chunks 0-19; 200 for chunk 20
    uint8_t  data[WTP_CHUNK_DATA];
};

struct WtpEnd {
    uint8_t  magic;
    uint8_t  type;          // WTP_END
    uint32_t crc32;
    uint8_t  pad[1];
};

struct WtpAck {
    uint8_t  magic;
    uint8_t  type;          // WTP_ACK
    uint8_t  chunk_idx;
    uint8_t  pad[3];
};

struct WtpNak {
    uint8_t  magic;
    uint8_t  type;          // WTP_NAK
    uint8_t  chunk_idx;
    uint8_t  pad[3];
};

struct WtpDone {
    uint8_t  magic;
    uint8_t  type;          // WTP_DONE
    uint8_t  slot;
    uint8_t  pad[3];
};

struct WtpError {
    uint8_t  magic;
    uint8_t  type;          // WTP_ERROR
    uint8_t  code;          // WTP_ERR_*
    uint8_t  pad[3];
};

#pragma pack(pop)

// ── CRC32 ─────────────────────────────────────────────────────────────────────
static inline uint32_t wtpCrc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
    return crc ^ 0xFFFFFFFFu;
}

// ── Pixel conversion (CYD side only) ─────────────────────────────────────────
// Converts RGB565 canvas pixel to 1-bit (1 = white, 0 = black) via luma.
static inline bool wtpPixelToBit(uint16_t pix) {
    uint8_t r5 = (pix >> 11) & 0x1F;
    uint8_t g6 = (pix >> 5)  & 0x3F;
    uint8_t b5 =  pix        & 0x1F;
    // Fast integer luma: coefficients sum to 256 at max value
    uint16_t luma = ((uint16_t)r5 * 432 + (uint16_t)g6 * 732 + (uint16_t)b5 * 152) >> 8;
    return luma >= 128;
}

// Converts 200x200 RGB565 canvas to a WTP_IMAGE_BYTES packed 1-bit bitmap.
// Bit order: pixel(0,0) -> MSB of byte[0]. Matches GxEPD2 drawBitmap convention.
static inline void wtpCanvasTo1bit(const uint16_t *canvas, uint8_t *dst) {
    memset(dst, 0, WTP_IMAGE_BYTES);
    for (int y = 0; y < 200; y++) {
        for (int x = 0; x < 200; x++) {
            if (wtpPixelToBit(canvas[y * 200 + x])) {
                int bit = y * 200 + x;
                dst[bit >> 3] |= (uint8_t)(0x80 >> (bit & 7));
            }
        }
    }
}

#endif // WTP_PROTOCOL_H
