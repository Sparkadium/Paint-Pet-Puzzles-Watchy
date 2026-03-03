// remote_protocol.h — Shared protocol for CYD Paint remote control
// Phase 1: Cardputer (ESP-NOW) → XIAO (UART relay) → CYD
// Include this in ALL THREE firmware files.

#ifndef REMOTE_PROTOCOL_H
#define REMOTE_PROTOCOL_H

#include <stdint.h>

// ── ESP-NOW channel ID (all 3 devices must agree) ──────────────────────────
#define ESPNOW_CHANNEL  1

// ── UART settings (XIAO ↔ CYD) ────────────────────────────────────────────
#define UART_BAUD  2000000

// ── Remote command packet ──────────────────────────────────────────────────
// Cardputer sends this via ESP-NOW to XIAO.
// XIAO wraps it in UART framing and forwards to CYD.
// Total: 6 bytes — fits easily in ESP-NOW (max 250 bytes).
#pragma pack(push, 1)
struct RemoteCmd {
    uint8_t  cmd;       // RCMD_* command type
    uint8_t  val8;      // general u8 (tool enum, pattern, etc.)
    uint16_t val16;     // general u16 (RGB565 color, etc.)
    int8_t   delta;     // signed delta (brush +/-, zoom +/-, etc.)
    uint8_t  seq;       // sequence counter (for dedup on noisy link)
};
#pragma pack(pop)

// ── Remote command types ───────────────────────────────────────────────────
enum RemoteCmdType : uint8_t {
    // Tool switching
    RCMD_TOOL_SET       = 0x01,  // val8 = Tool enum value
    RCMD_TOOL_NEXT      = 0x02,  // cycle to next tool
    RCMD_TOOL_PREV      = 0x03,  // cycle to previous tool

    // Undo / Redo
    RCMD_UNDO           = 0x10,
    RCMD_REDO           = 0x11,

    // Brush
    RCMD_BRUSH_SIZE     = 0x20,  // delta = +1/-1, or val8 = absolute if delta==0
    RCMD_BRUSH_PATTERN  = 0x21,  // val8 = pattern mode (0-5)

    // Colors
    RCMD_COLOR_SET      = 0x30,  // val16 = RGB565 primary color
    RCMD_COLOR_SEC      = 0x31,  // val16 = RGB565 secondary color
    RCMD_COLOR_SWAP     = 0x32,  // swap primary ↔ secondary
    RCMD_COLOR_PRESET   = 0x33,  // val8 = preset index (0-11)

    // Canvas operations
    RCMD_CLEAR          = 0x40,
    RCMD_SAVE           = 0x41,
    RCMD_ZOOM           = 0x42,  // delta = +1 (in) or -1 (out)

    // Toggles
    RCMD_MIRROR_X       = 0x50,  // toggle
    RCMD_MIRROR_Y       = 0x51,  // toggle
    RCMD_GRID           = 0x52,  // toggle
    RCMD_CONSTRAIN      = 0x53,  // toggle
    RCMD_CUT_COPY       = 0x54,  // toggle cut/copy mode
    RCMD_STABILIZER     = 0x55,  // val8 = level (0-2)
    RCMD_FILL_TOL       = 0x56,  // delta = +5/-5

    // Animation
    RCMD_ANIM_PLAY      = 0x60,
    RCMD_ANIM_STOP      = 0x61,
    RCMD_ANIM_NEXT      = 0x62,  // next frame
    RCMD_ANIM_PREV      = 0x63,  // prev frame
    RCMD_ANIM_ADD       = 0x64,  // add frame
    RCMD_ANIM_DEL       = 0x65,  // delete frame
    RCMD_ANIM_DUP       = 0x66,  // duplicate frame

    // Navigation
    RCMD_GALLERY        = 0x70,  // open gallery
    RCMD_SEL_FLIP_H     = 0x71,
    RCMD_SEL_FLIP_V     = 0x72,
    RCMD_SEL_ROTATE     = 0x73,
    RCMD_SEL_CANCEL     = 0x74,

    // Status request (CYD → XIAO → Cardputer)
    RCMD_STATUS_REQ     = 0xF0,  // Cardputer asks for current state
    RCMD_STATUS_TOGGLE  = 0xF1,  // toggle CYD mini status line visibility
    RCMD_COLOR_PICK     = 0xF2,  // open CYD color picker screen
    RCMD_TEXT_CHAR      = 0xF3,  // val8 = ASCII char to insert at cursor
    RCMD_TEXT_BACKSPACE = 0xF4,  // delete char before cursor
    RCMD_TEXT_CONFIRM   = 0xF5,  // commit text to canvas
    RCMD_TEXT_CANCEL    = 0xF6,  // cancel text editing, restore canvas
    RCMD_TEXT_NEWLINE   = 0xF7,  // insert newline at cursor
    RCMD_KEY_LEGEND    = 0xF8,  // toggle key legend overlay on CYD
    RCMD_ANIM_SCREEN   = 0xF9,  // open/close CYD animation screen
};

// ── CYD status broadcast (CYD → XIAO → Cardputer via ESP-NOW) ─────────────
// CYD sends this periodically or on state change so Cardputer display stays in sync.
#pragma pack(push, 1)
struct CydStatus {
    uint8_t  tool;        // current Tool enum
    uint8_t  brushSize;
    uint16_t color;       // primary color RGB565
    uint16_t secColor;    // secondary color RGB565
    uint8_t  undoCount;
    uint8_t  redoCount;
    uint8_t  zoomLevel;
    uint8_t  flags;       // bit0=mirrorX, bit1=mirrorY, bit2=grid, bit3=constrain,
                          // bit4=cutMode, bit5=animPlaying
    uint8_t  pattern;     // pattern mode
    uint8_t  stabilizer;  // stabilizer level
    uint8_t  fillTol;     // fill tolerance
    uint8_t  animFrames;  // total frame count
    uint8_t  animCur;     // current frame index
    uint8_t  animFPS;     // playback FPS
    uint16_t freeHeap;    // ESP.getFreeHeap() / 64 (gives 0-4095 range for 0-262KB)
};
#pragma pack(pop)

// CydStatus.flags bit masks
#define SF_MIRROR_X    0x01
#define SF_MIRROR_Y    0x02
#define SF_GRID        0x04
#define SF_CONSTRAIN   0x08
#define SF_CUT_MODE    0x10
#define SF_ANIM_PLAY   0x20
#define SF_TEXT_EDIT   0x40  // CYD is in live text editing mode

// ── UART framing (XIAO ↔ CYD) ─────────────────────────────────────────────
// Simple frame: [0xA5][type:u8][len:u8][payload:len bytes][XOR CRC:u8]
// type 0x01 = RemoteCmd (XIAO→CYD, 6 bytes payload)
// type 0x02 = CydStatus (CYD→XIAO, sizeof(CydStatus) payload)
#define UART_SYNC      0xA5
#define UART_T_CMD     0x01
#define UART_T_STATUS  0x02

static inline uint8_t uartCrc(const uint8_t *data, uint8_t len) {
    uint8_t crc = 0;
    for (uint8_t i = 0; i < len; i++) crc ^= data[i];
    return crc;
}

// Build a UART frame into buf. Returns total length.
// buf must be at least 4 + payloadLen bytes.
static inline uint8_t uartFrameBuild(uint8_t *buf, uint8_t type, const void *payload, uint8_t payloadLen) {
    buf[0] = UART_SYNC;
    buf[1] = type;
    buf[2] = payloadLen;
    if (payload && payloadLen > 0) memcpy(buf + 3, payload, payloadLen);
    buf[3 + payloadLen] = uartCrc(buf + 1, 2 + payloadLen);
    return 4 + payloadLen;
}

#endif // REMOTE_PROTOCOL_H
