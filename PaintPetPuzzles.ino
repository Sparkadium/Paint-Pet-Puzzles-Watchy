// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  PAINT PET PUZZLES (PPP) — ESP32-2432S028 Brain Fitness Hub             ║
// ║  Daily cognitive exercise station: Paint, Pet, Sudoku & Mini-games      ║
// ║  Built on CYD Paint v24 + CIVPS Pet + Sudoku + new puzzle games         ║
// ║  Cardputer ESP-NOW remote support via remote_protocol.h                 ║
// ╚═══════════════════════════════════════════════════════════════════════════╝
// TFT via TFT_eSPI (configure User_Setup.h externally)
// Touch on HSPI (CLK=25, MISO=39, MOSI=32, CS=33, IRQ=36)
// SD on VSPI (CLK=18, MISO=19, MOSI=23, CS=5) — default VSPI pins
// Canvas 200x200 heap-allocated, placed at x=20, y=20; status bar in top gap x=20..219 y=0..19

struct UndoSlot;
static void undoFreeSlot(UndoSlot *s);

#include <TFT_eSPI.h>
#include <SPI.h>
#include <SD.h>
#include <XPT2046_Touchscreen.h>
#include "esp_heap_caps.h"

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "remote_protocol.h"
#include "wtp_protocol.h"
#include "wtp_send.h"

// ── PPP Top-Level Mode ──────────────────────────────────────────────────────
// The program starts at a main hub menu. Each mode manages its own memory.
// Only one "heavy" mode runs at a time (Paint's 80KB canvas OR Pet's sprite buf).
// Puzzle games are lightweight (<2KB state) and can coexist.
enum PPPMode : uint8_t {
    PPP_HUB = 0,     // Main menu / hub screen
    PPP_PAINT,        // Full paint editor (original CYD Paint)
    PPP_PET,          // Virtual pet (CIVPS)
    PPP_SUDOKU,       // Sudoku puzzle
    PPP_MINESWEEPER,  // Minesweeper
    PPP_2048,         // 2048 number merge
    PPP_MEMORY,       // Memory match / Concentration
    PPP_LIGHTS_OUT,   // Lights Out toggle puzzle
    PPP_SIMON,        // Simon / Sequence memory
    PPP_PICROSS,      // Picross / Nonogram
    PPP_SHOP,         // CP Shop
};
static PPPMode pppMode = PPP_HUB;
static bool pppHubDirty = true;

// Forward declarations for PPP system (static = no Arduino auto-prototype)
static void pppDrawHub();
static void pppHubLoop();
static void pppHandleHubTouch(int16_t tx, int16_t ty);
static void pppEnterMode(PPPMode mode);
static void pppReturnToHub();

// ── Care Points (CP) Economy ────────────────────────────────────────────────
struct CPStats {
    uint32_t magic;          // 0x43505030 "CPP0"
    uint32_t totalCP;        // lifetime CP earned
    uint16_t streak;         // consecutive days with at least 1 puzzle
    uint16_t lastDay;        // day counter (boot-count based or RTC)
    uint8_t  gamesPlayedToday; // bitmask: bit0=sudoku, bit1=mine, bit2=2048, etc.
    uint8_t  puzzlesSolvedToday;
    uint16_t bestScores[8];  // per-game best (indexed by game enum)
    uint32_t reserved[4];    // future expansion
};
#define CP_MAGIC 0x43505030
static CPStats cpStats;
static bool cpStatsDirty = false;

// ── Shop item indices (used throughout the program) ─────────────────────────
#define SHOP_GOLDEN_GLOW  0
#define SHOP_NEON_OUTLINE 1
#define SHOP_HEART_TRAIL  2
#define SHOP_STAR_CROWN   3
#define SHOP_DOUBLE_TAP   4
#define SHOP_DOUBLE_CP    5
#define SHOP_NIGHT_HUB    6
#define SHOP_OCEAN_HUB    7

static bool shopOwned(uint8_t idx) {
    return (cpStats.reserved[0] & (1UL << idx)) != 0;
}
static bool shopActive(uint8_t idx) {
    return shopOwned(idx) && (cpStats.reserved[1] & (1UL << idx)) != 0;
}

#define CP_SUDOKU_EASY    8
#define CP_SUDOKU_MED    12
#define CP_SUDOKU_HARD   18
#define CP_MINESWEEPER    8
#define CP_2048_BASE      1
#define CP_MEMORY         6
#define CP_LIGHTS_OUT     5
#define CP_SIMON_BASE     1

static float cpStreakMultiplier() {
    if (cpStats.streak <= 1) return 1.0f;
    if (cpStats.streak <= 3) return 1.25f;
    if (cpStats.streak <= 7) return 1.5f;
    if (cpStats.streak <= 14) return 2.0f;
    if (cpStats.streak <= 30) return 2.5f;
    return 3.0f;
}
static float cpVarietyBonus() {
    uint8_t g = cpStats.gamesPlayedToday;
    uint8_t cnt = 0;
    while (g) { cnt += g & 1; g >>= 1; }
    if (cnt <= 1) return 1.0f;
    if (cnt == 2) return 1.15f;
    if (cnt == 3) return 1.3f;
    return 1.5f;
}

static uint32_t *_petPtsPtr = nullptr;  // set during petInit()
static void awardCP(uint16_t base, uint8_t gameIdx) {
    float mult = cpStreakMultiplier() * cpVarietyBonus();
    // Shop: Double CP perk (bit 5 in reserved[0]=owned, reserved[1]=active)
    if ((cpStats.reserved[0] & (1UL << 5)) && (cpStats.reserved[1] & (1UL << 5))) mult *= 2.0f;
    uint32_t earned = (uint32_t)(base * mult + 0.5f);
    if (earned < 1) earned = 1;
    cpStats.totalCP += earned;
    cpStats.gamesPlayedToday |= (1 << gameIdx);
    cpStats.puzzlesSolvedToday++;
    cpStatsDirty = true;
    if (_petPtsPtr) *_petPtsPtr += earned;
}

static void cpSave() {
    if (!cpStatsDirty) return;
    cpStats.magic = CP_MAGIC;
    File f = SD.open("/ppp_cp.dat", FILE_WRITE);
    if (f) { f.write((uint8_t*)&cpStats, sizeof(cpStats)); f.close(); }
    cpStatsDirty = false;
}
static void cpLoad() {
    memset(&cpStats, 0, sizeof(cpStats));
    File f = SD.open("/ppp_cp.dat", FILE_READ);
    if (f) { f.read((uint8_t*)&cpStats, sizeof(cpStats)); f.close(); }
    if (cpStats.magic != CP_MAGIC) memset(&cpStats, 0, sizeof(cpStats));
}

// ── Pin Definitions ─────────────────────────────────────────────────────────
#define TOUCH_CS   33
#define TOUCH_IRQ  36
#define TOUCH_CLK  25
#define TOUCH_MISO 39
#define TOUCH_MOSI 32
#define SD_CS       5
#define BL_PIN     21

// ── Display / Canvas Constants ───────────────────────────────────────────────
#define SCREEN_W   240
#define SCREEN_H   320
#define CANVAS_W   200
#define CANVAS_H   200
#define CANVAS_X    20   // left swatch strip = 0..19, canvas = 20..219, right = 220..239
#define CANVAS_Y    20
#define STATUS_Y     0   // status bar in the top gap (y=0..19), between swatch strips
#define STATUS_H    20
#define BOTTOM_Y   230   // bottom bar starts here (100 px tall)
#define ROW_H       30   // each bottom row height

// ── Colour Palette (RGB565) ──────────────────────────────────────────────────
#define C_BLACK   0x0000
#define C_WHITE   0xFFFF
#define CIVPS_TRANS 0x1082  // Transparent pixel (same as CIVPS C_BG)
#define C_RED     0xF800
#define C_GREEN   0x07E0
#define C_BLUE    0x001F
#define C_YELLOW  0xFFE0
#define C_CYAN    0x07FF
#define C_MAGENTA 0xF81F
#define C_ORANGE  0xFD20
#define C_PINK    0xFC18
#define C_PURPLE  0x780F
#define C_GRAY    0x7BEF
#define C_DKGRAY  0x39E7
#define C_BROWN   0x8200
#define C_LIME    0x87E0
#define C_NAVY    0x000F

// UI chrome colours
#define C_BTN_BG    0x4208   // standard button background
#define C_BTN_BG_DK 0x2104   // dimmed / disabled button background
#define C_BAR_BG    0x2104   // bottom bar background
#define C_CUT_BG    0x8000   // cut-mode indicator (dark red)
#define C_COPY_BG   0x0400   // copy-mode indicator (dark green)

// 12 preset colours
static const uint16_t PRESET_COLORS[13] = {
    C_BLACK, C_WHITE, C_RED, C_GREEN, C_BLUE, C_YELLOW,
    C_CYAN,  C_MAGENTA, C_ORANGE, C_PURPLE, C_BROWN, C_GRAY,
    CIVPS_TRANS  // 0x1082 — transparent (shows as checkerboard when zoomed)
};
#define NUM_PRESETS 13

// ── Tools ────────────────────────────────────────────────────────────────────
enum Tool {
    TOOL_PEN = 0,
    TOOL_ERASER,
    TOOL_FILL,
    TOOL_SPRAY,
    TOOL_LINE,
    TOOL_RECT,
    TOOL_ELLIPSE,
    TOOL_EYEDROP,
    TOOL_SEL_RECT,
    TOOL_LASSO,
    TOOL_WAND,         // magic wand flood-select
    TOOL_COL_REPLACE,  // replace all matching color
    TOOL_GRADIENT,     // gradient fill (2-tap: direction)
    TOOL_POLYGON,      // polygon (multi-tap, double-tap closes)
    TOOL_CURVE,        // bezier curve (3-tap: start, end, control)
    TOOL_TEXT,         // text stamp (tap to place, on-screen keyboard)
    TOOL_COUNT   // sentinel — keep last
};

// Tool category checks — using macros to avoid Arduino IDE auto-prototype bugs
#define isContinuousTool(t) ((t) == TOOL_PEN || (t) == TOOL_ERASER || (t) == TOOL_SPRAY)
#define isTwoTapTool(t)     ((t) == TOOL_LINE || (t) == TOOL_RECT || (t) == TOOL_ELLIPSE || (t) == TOOL_GRADIENT)
#define isSingleTapTool(t)  ((t) == TOOL_FILL || (t) == TOOL_EYEDROP || (t) == TOOL_COL_REPLACE || (t) == TOOL_WAND || (t) == TOOL_TEXT)
#define isMultiTapTool(t)   ((t) == TOOL_POLYGON || (t) == TOOL_CURVE)
#define isSelectionTool(t)  ((t) == TOOL_SEL_RECT || (t) == TOOL_LASSO)

// ── Animation Constants ───────────────────────────────────────────────────────
#define MAX_FRAMES         8      // up to 8 frames — RLE compressed, not full buffers
#define ANIM_MAX_RLE_BYTES 24000  // cap per compressed frame (~24KB); refuse +FRM if exceeded
#define ANIM_THUMB_W      22
#define ANIM_THUMB_H      18
#define ANIM_STRIP_Y     222
#define ANIM_FPS_MIN       1
#define ANIM_FPS_MAX      12

// Compressed frame storage: RLE-encoded RGB565.
// Format: [count:u8][pixLo:u8][pixHi:u8], count=1..255.
struct RleFrame { uint8_t *data; uint32_t size; };

// ── Screens ──────────────────────────────────────────────────────────────────
enum Screen { SCR_MAIN = 0, SCR_COLOR_PICK, SCR_GALLERY, SCR_CONFIRM, SCR_ANIM, SCR_RENAME, SCR_TOOL_SEL, SCR_BRUSH_SEL, SCR_TEXT_INPUT };

// ── Globals ──────────────────────────────────────────────────────────────────
TFT_eSPI tft = TFT_eSPI();
SPIClass touchSPI(HSPI);
XPT2046_Touchscreen touch(TOUCH_CS, TOUCH_IRQ);

uint16_t *canvas = nullptr;          // 200*200 * 2 bytes
uint16_t customColors[12];           // right strip custom slots
uint16_t activeColor  = C_BLACK;
uint16_t secondColor  = C_WHITE;  // v24: secondary color for gradients & shape fill
bool     shapeFillEnabled = false;  // v24s+: shape fill toggle (rect/ellipse/polygon)
bool     shapeFillManual  = false;  // once toggled, don't auto-sync to secondary color
static inline void shapeFillAutoSync() {
    if (!shapeFillManual) shapeFillEnabled = (secondColor != C_WHITE);
}
bool     constrainMode = false;   // v24: constrain shapes
bool     gradientRadial = false;  // v24: false=linear, true=radial gradient (rect→square, ellipse→circle, line→45°)
uint8_t  brushSize    = 3;
Tool     activeTool   = TOOL_PEN;

// Display order for tool select screen (maps grid position → enum value)
const Tool toolDisplayOrder[] = {
    TOOL_PEN, TOOL_ERASER, TOOL_SPRAY, TOOL_FILL, TOOL_EYEDROP, TOOL_COL_REPLACE,
    TOOL_GRADIENT, TOOL_LINE, TOOL_RECT, TOOL_ELLIPSE, TOOL_POLYGON, TOOL_CURVE,
    TOOL_SEL_RECT, TOOL_LASSO, TOOL_WAND, TOOL_TEXT
};
// Display names (matching toolDisplayOrder)
const char *toolDisplayNames[] = {
    "Pen", "Eraser", "Spray", "Fill", "EyeDrop", "ColRepl",
    "Gradnt", "Line", "Rect", "Ellipse", "Polygon", "Curve",
    "SelRect", "Lasso", "Wand", "Text"
};
const uint16_t toolDisplayColors[] = {
    C_WHITE, C_GRAY, C_ORANGE, C_GREEN, C_YELLOW, C_RED,
    C_LIME, C_CYAN, C_CYAN, C_CYAN, C_CYAN, C_CYAN,
    C_MAGENTA, C_MAGENTA, C_MAGENTA, C_YELLOW
};

// Return the human-readable name for the currently active tool (used by bottom-bar labels).
static const char *activeToolName() {
    const size_t n = sizeof(toolDisplayOrder) / sizeof(toolDisplayOrder[0]);
    for (size_t i = 0; i < n; i++) {
        if (toolDisplayOrder[i] == activeTool) return toolDisplayNames[i];
    }
    return "Tool";
}

Screen   currentScreen = SCR_MAIN;
bool     sdOK         = false;
bool     petMode      = false;  // true = CIVPS running, false = Paint running (legacy compat)
// NOTE: pppMode is the master mode. petMode is kept for legacy pet code compatibility.
void enterPetMode();
void exitPetMode();
void petLoop();
void petInit();
void returnFromAdvancedEdit();
extern bool advEditActive;

// ── Sudoku Module (integrated) ──────────────────────────────────────────────
void sudokuInit();
void sudokuLoop();
void sudokuEnter();
void sudokuExit();

// ── Minesweeper Module ──────────────────────────────────────────────────────
void minesweeperEnter();
void minesweeperLoop();
void minesweeperExit();

// ── Memory Match Module ─────────────────────────────────────────────────────
void memoryEnter();
void memoryLoop();
void memoryExit();

// ── Simon Module ────────────────────────────────────────────────────────────
void simonEnter();
void simonLoop();
void simonExit();

// ── Picross Module ──────────────────────────────────────────────────────────
void picrossEnter();
void picrossLoop();
void picrossExit();

// ── CP Shop Module ──────────────────────────────────────────────────────────
void shopEnter();
void shopLoop();
void shopExit();
int      fileCount    = 0;

// Pattern brush mode (0=solid, 1=checker, 2=dots, 3=hlines, 4=vlines, 5=diag)
uint8_t  patternMode = 0;
#define PATTERN_COUNT 6

// Fill tolerance (0=exact, higher=fuzzier)
uint8_t  fillTolerance = 0;

// Line stabilizer (0=off, 1=light, 2=heavy)
uint8_t  stabilizerLevel = 0;

// Grid overlay (visible at zoom)
bool     gridOverlay = false;

// Copy vs Cut selection mode
bool     selCutMode = true;

// ── Animation state ───────────────────────────────────────────────────────────
// Only canvas[] (one full buffer) exists in RAM. All other frames are RLE-compressed.
// Switching frames: compress current → animStore; decompress target → canvas.
RleFrame  animStore[MAX_FRAMES];  // compressed storage; current frame slot is always empty
int       animFrameCount = 1;
int       animCurFrame   = 0;
int       animFPS        = 6;
bool      animPlaying    = false;
unsigned long animLastFrameTime = 0;
int       animStripScroll = 0;

// Per-frame delay in ms (0 = use global FPS)
uint16_t  animFrameDelay[MAX_FRAMES];

// Ping-pong playback
bool      animPingPong = false;
int       animPlayDir  = 1;

// Onion skin
bool      onionSkin = false;

// Line stabilizer accumulator
float     stabX = 0, stabY = 0;

// Selection tool state
enum SelPhase { SEL_NONE = 0, SEL_CORNER1, SEL_CORNER2, SEL_PLACE, SEL_LASSO_DRAW, SEL_LASSO_PLACE };
SelPhase  selPhase = SEL_NONE;
int       selX1 = 0, selY1 = 0, selX2 = 0, selY2 = 0;   // selected rect bounds (canvas coords)
uint16_t *selBuf   = nullptr;     // pixel buffer for selected region
uint8_t  *selMask  = nullptr;     // 1-bit mask for lasso (packed bits)
int       selW = 0, selH = 0;     // dimensions of selection
// Lasso outline points (canvas coords) — stored as pairs
#define LASSO_MAX_PTS 600
int16_t   lassoX[LASSO_MAX_PTS], lassoY[LASSO_MAX_PTS];
int       lassoPtCount = 0;

// Frame reorder state
enum AnimOp { AOP_NONE = 0, AOP_MOVE, AOP_SWAP };
AnimOp animOp = AOP_NONE;        // active reorder operation
int    animOpSrcFrame = -1;       // source frame for move/swap

// Confirm screen state
enum ConfirmAction { CA_NEW, CA_CLR, CA_DEL_FILE, CA_DEL_ANIM, CA_BATCH_DEL };
ConfirmAction confirmAction;
int    confirmFileIdx = -1;     // for delete

// Status bar message (shown briefly above canvas)
char         statusMsg[32] = "";
unsigned long statusExpiry = 0;   // millis() when message should vanish
int          imgCount  = 0;       // standalone PAINT images

int          cydCount  = 0;       // v24: native .CYD project files

// Gallery state
int  galleryPage = 0;
char galleryFiles[128][16];     // image mode: filename e.g. "PAINT000.BMP"
                                // anim  mode: sequence prefix e.g. "ANM000"
int  galleryCount = 0;
int  galleryMode = 0;  // 0=images, 1=CYD projects
bool gallerySelMode   = false;  // batch-select mode active?
bool gallerySel[128];           // which items are selected for batch ops

// Rename screen state
enum Screen2 { SCR2_NONE = 0, SCR2_RENAME };
Screen2 screen2 = SCR2_NONE;
int     renameIdx = -1;
char    renameBuf[16] = "";
int     renameCursor = 0;

// Color picker state
int cpSlot = -1;                // which custom slot we're editing
uint8_t cpR = 255, cpG = 0, cpB = 0;

// Touch debounce (UI elements only — drawing bypasses this)
unsigned long lastTouch = 0;
unsigned long lastCanvasTap = 0;   // separate debounce for Fill/Eyedropper/Shape taps
#define TOUCH_DEBOUNCE_MS    150
#define CANVAS_DEBOUNCE_MS   150   // slightly longer — prevents double-fill on tap

// Smooth drawing state
int  lastDrawX = -1;   // previous canvas-space X (-1 = no previous point)
int  lastDrawY = -1;
bool wasDrawing = false;  // was the stylus on the canvas last frame?

// Mirror mode state
bool mirrorX = false;   // mirror horizontally (flip across vertical centre line)
bool mirrorY = false;   // mirror vertically   (flip across horizontal centre line)

// Zoom state
int    zoomLevel    = 0;       // 0=1×, 1=2×, 2=4×, 3=8×, 4=12.5×, 5≈16×
#define ZOOM_MAX_LEVEL 5
bool   zoomPending  = false;   // first tap done, waiting for second?
// Derived viewport (canvas coords visible on screen) — recomputed on zoom in/out
int    zoomVX = 0, zoomVY = 0; // top-left of visible region in canvas space
int    zoomVW = CANVAS_W;      // width  of visible region (CANVAS_W when not zoomed)
int    zoomVH = CANVAS_H;      // height of visible region

// Two-tap shape state
bool shapeHasOrigin = false;  // waiting for second tap?
int  shapeOriginX   = 0;
int  shapeOriginY   = 0;

// Polygon/curve tool state
#define POLY_MAX_PTS 32
int      polyPtCount = 0;
int16_t  polyX[POLY_MAX_PTS];
int16_t  polyY[POLY_MAX_PTS];
unsigned long polyLastTap = 0;
uint8_t  curvePhase = 0;  // TOOL_CURVE tap phase (0..2)
int      curveX0 = 0, curveY0 = 0, curveX1 = 0, curveY1 = 0;

// Text tool state
#define TEXT_MAX_LEN 128
char     textBuf[TEXT_MAX_LEN + 1] = "Hello";
int      textLen = 5;
int      textCursor = 5;
uint8_t  textFont = 0;       // 0=normal, 1=bold, 2=wide
#define TEXT_FONT_COUNT 3
bool     textLowerCase = false;


// Shared static row buffer for BMP I/O (max 200 pixels × 3 bytes = 600)
static uint8_t rowBuf[CANVAS_W * 3];

// Undo/Redo — RLE-compressed canvas snapshots
#define UNDO_MAX_SLOTS   20
#define UNDO_HEAP_RESERVE 20000  // keep at least 20KB free
struct UndoSlot { uint8_t *data; uint32_t size; };
UndoSlot undoStack[UNDO_MAX_SLOTS];
int      undoCount = 0;   // number of valid undo states
int      undoTop   = 0;   // write position (circular)
UndoSlot redoStack[UNDO_MAX_SLOTS];
int      redoCount = 0;
int      redoTop   = 0;

// Forward declarations
void drawMainScreen();
void drawBottomBar();
void drawCanvas();
void drawLeftStrip();
void drawRightStrip();
void handleMainTouch(int tx, int ty);
void handleColorPickTouch(int tx, int ty);
void handleGalleryTouch(int tx, int ty);
void handleConfirmTouch(int tx, int ty);
void drawColorPickScreen();
void drawToolSelectScreen();
void handleToolSelectTouch(int tx, int ty);
void drawBrushSelectScreen();
void drawTextInputScreen();
void handleTextInputTouch(int tx, int ty);
void stampText(int x, int y);
void handleBrushSelectTouch(int tx, int ty);
void drawGalleryScreen();
bool civpsExportBG(uint8_t bgIdx);
bool civpsExportSprite(uint8_t box, uint8_t slot);
void civpsImportBG(uint8_t bgIdx);
void civpsImportSprite(uint8_t box, uint8_t slot, int destX, int destY);
void drawCivpsScreen();
void handleCivpsTouch(int tx, int ty);
void civpsScanFiles(bool sprites);

// CIVPS screen state (defined later, declared here for forward reference)
enum { CIVPS_SCR = 99 };
#define CIVPS_MAX_FILES 32
extern char civpsFiles[CIVPS_MAX_FILES][24];
extern int civpsFileCount;
extern int civpsPage;
extern uint8_t civpsMode;

void drawConfirmScreen(const char *msg);
void toolApply(int cx, int cy);
void toolApplyLine(int x0, int y0, int x1, int y1);
void stampBrushAt(int cx, int cy, uint16_t color,
                  int &dirtyX1, int &dirtyY1, int &dirtyX2, int &dirtyY2);
void floodFill(int x, int y, uint16_t newColor);
void spray(int cx, int cy);
void drawShapeLine(int x0, int y0, int x1, int y1, uint16_t color);
void drawShapeRect(int x0, int y0, int x1, int y1, uint16_t color);
void drawShapeEllipse(int cx, int cy, int rx, int ry, uint16_t color);
void pushRegion(int x1, int y1, int x2, int y2);
void saveFile();
void loadFile(int idx);
void scanFiles();
void countFiles();
uint16_t rgb888to565(uint8_t r, uint8_t g, uint8_t b);
void rgb565to888(uint16_t c, uint8_t &r, uint8_t &g, uint8_t &b);
void drawSwatchStrip(int x, const uint16_t *colors, int count);
void drawButtonRect(int x, int y, int w, int h, uint16_t bg, uint16_t fg, const char *label);
void drawToggleBtn(int x, int y, int w, int h, bool active, uint16_t accentBg, const char *label);
void drawEnableBtn(int x, int y, int w, int h, bool enabled, const char *label);
bool rectHit(int tx, int ty, int x, int y, int w, int h);
uint16_t canvasGet(int x, int y);
void canvasSet(int x, int y, uint16_t c);
void pushCanvas();
void clearCanvas(uint16_t color);
// Animation
uint32_t rleCompress(const uint16_t *src, uint8_t *dst, uint32_t dstCap);
void rleDecompress(const uint8_t *src, uint32_t srcLen, uint16_t *dst);
bool animCompressAndStore(int slot);
void animLoadFromStore(int slot);
void animCommitFrame();
void animSyncToFrame(int frameIdx);
void animAddFrame();
void animDeleteFrame();
void animDrawThumb(int fi, int sx, int sy, int tw, int th, bool hi);
void animDrawFilmstrip();
void drawAnimScreen();
void handleAnimTouch(int tx, int ty);
void animPlay();
void animStop();
void animMoveFrame(int from, int to);
void animSwapFrames(int a, int b);
// Zoom
void zoomIn(int cx, int cy);
void zoomOut();
void panCanvas(int dx, int dy);
void canvasFlipH();
void canvasFlipV();
void canvasRotate90();
void pushCanvasZoomed();
int  screenToCanvasX(int sx);
int  screenToCanvasY(int sy);
// Status bar
void drawStatusBar();
void setStatus(const char *msg);
void updateStatusCounts();
// Gallery extras
void drawRenameScreen();
void handleRenameTouch(int tx, int ty);
void galleryClearSel();
// Undo/Redo
void undoPush();
void undoPerform();
void redoPerform();
void undoClearAll();
void redoClearAll();
// Selection
void selCancel();
void selFlipH();
void selFlipV();
void selRotate90();
// v24 helpers
int  colorDist565(uint16_t a, uint16_t b);
bool colorMatch(uint16_t a, uint16_t b);
bool colorMatch565(uint16_t a, uint16_t b);
bool patternCheck(int x, int y);
void wandSelect(int x, int y);
void drawGradientLine(int x0, int y0, int x1, int y1);
void gradientFillRegion(int seedX, int seedY, int x0, int y0, int x1, int y1);
void drawPolygon();
void drawBezierCurve(int x0, int y0, int x1, int y1, int cx, int cy);
void fillShapeRect(int x0, int y0, int x1, int y1);
void fillShapeEllipse(int cx, int cy, int rx, int ry);
void saveCYD();
void loadCYD(int idx);
void scanCYDs();
void animDuplicateFrame();
void selCaptureRect();
void selCaptureLasso();
void selPlace(int destX, int destY);
void selDrawOutline();
void selBuildLassoMask();
bool selMaskGet(int x, int y);


// ─────────────────────────────────────────────────────────────────────────────
// Optional Cardputer ADV remote (ESP-NOW, direct to CYD)
// - CYD UI stays fully local (touch UI unchanged).
// - Cardputer is optional: if it sends a packet, we learn its MAC and begin
//   sending status packets back (for the Cardputer HUD + auto TEXT mode).
// - Text tool integration: when CYD is on SCR_TEXT_INPUT, Cardputer keys can
//   type directly into the text buffer (RCMD_TEXT_*).
// ─────────────────────────────────────────────────────────────────────────────

static unsigned long lastStatusSend = 0;
#define STATUS_INTERVAL_MS 300

static uint8_t cardputerMAC[6] = {0};
static bool    cardputerKnown = false;
static bool    cardputerPeerAdded = false;
static esp_now_peer_info_t cardputerPeer;

static uint8_t lastRemoteSeq = 0xFF;

static RemoteCmd pendingCmd;
static volatile bool cmdPending = false;

static inline int remoteTextLineCount() {
    int n = 1;
    for (int i = 0; i < textLen; i++) if (textBuf[i] == '\n') n++;
    return n;
}

static inline bool remoteTextActive() {
    return currentScreen == SCR_TEXT_INPUT;
}

static inline void remoteTextInsert(char ch) {
    if (!remoteTextActive()) return;
    if (textLen >= TEXT_MAX_LEN) return;
    // Only accept ASCII printable (space..~). Space is allowed; newline handled separately.
    if ((uint8_t)ch < 32 || (uint8_t)ch > 126) return;

    for (int j = textLen; j > textCursor; j--) textBuf[j] = textBuf[j - 1];
    textBuf[textCursor] = ch;
    textLen++; textCursor++;
    textBuf[textLen] = 0;
    drawTextInputScreen();
}

static inline void remoteTextBackspace() {
    if (!remoteTextActive()) return;
    if (textCursor <= 0 || textLen <= 0) return;
    for (int j = textCursor - 1; j < textLen - 1; j++) textBuf[j] = textBuf[j + 1];
    textLen--; textCursor--;
    textBuf[textLen] = 0;
    drawTextInputScreen();
}

static inline void remoteTextNewline() {
    if (!remoteTextActive()) return;
    if (textLen >= TEXT_MAX_LEN) return;
    if (remoteTextLineCount() >= 8) return;

    for (int j = textLen; j > textCursor; j--) textBuf[j] = textBuf[j - 1];
    textBuf[textCursor] = '\n';
    textLen++; textCursor++;
    textBuf[textLen] = 0;
    drawTextInputScreen();
}

static inline void remoteTextConfirm() {
    if (!remoteTextActive()) return;
    if (textLen > 0) {
        undoPush();
        stampText(shapeOriginX, shapeOriginY);
        pushCanvas();
    }
    drawMainScreen();
}

static inline void remoteTextCancel() {
    if (!remoteTextActive()) return;
    // Exit text screen without stamping to canvas.
    drawMainScreen();
}

// ESP-NOW receive callback (runs on WiFi task)
    static void espNowRecvCb(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
        // Route WTP packets (magic byte 0xAA) to the Watchy transfer handler
        if (len >= 2 && data[0] == WTP_MAGIC) {
            wtpHandleIncoming(info, data, len);
            return;
        }
        if (len >= (int)sizeof(RemoteCmd)) {
        memcpy((void *)&pendingCmd, data, sizeof(RemoteCmd));
        cmdPending = true;

        // Learn Cardputer MAC from the first valid packet
        if (!cardputerKnown && info && info->src_addr) {
            memcpy(cardputerMAC, info->src_addr, 6);
            cardputerKnown = true;
            Serial.printf("Cardputer MAC learned: %02X:%02X:%02X:%02X:%02X:%02X\n",
                          cardputerMAC[0], cardputerMAC[1], cardputerMAC[2],
                          cardputerMAC[3], cardputerMAC[4], cardputerMAC[5]);
        }
    }
}

static void espNowSendStatus() {
    if (!cardputerKnown) return;

    if (!cardputerPeerAdded) {
        memset(&cardputerPeer, 0, sizeof(cardputerPeer));
        memcpy(cardputerPeer.peer_addr, cardputerMAC, 6);
        cardputerPeer.channel = 0;
        cardputerPeer.encrypt = false;
        if (esp_now_add_peer(&cardputerPeer) == ESP_OK) {
            cardputerPeerAdded = true;
        }
    }
    if (!cardputerPeerAdded) return;

    CydStatus st;
    memset(&st, 0, sizeof(st));
    st.tool      = (uint8_t)activeTool;
    st.brushSize = (uint8_t)brushSize;
    st.color     = activeColor;
    st.secColor  = secondColor;
    st.undoCount = (uint8_t)undoCount;
    st.redoCount = (uint8_t)redoCount;
    st.zoomLevel = (uint8_t)zoomLevel;
    st.pattern   = (uint8_t)patternMode;
    st.stabilizer= (uint8_t)stabilizerLevel;
    st.fillTol   = (uint8_t)fillTolerance;
    st.animFrames= (uint8_t)animFrameCount;
    st.animCur   = (uint8_t)animCurFrame;
    st.animFPS   = (uint8_t)animFPS;
    st.freeHeap  = (uint16_t)(ESP.getFreeHeap() / 64);

    uint16_t flags = 0;
    if (mirrorX) flags |= SF_MIRROR_X;
    if (mirrorY) flags |= SF_MIRROR_Y;
    if (gridOverlay) flags |= SF_GRID;
    if (constrainMode) flags |= SF_CONSTRAIN;
    if (selCutMode) flags |= SF_CUT_MODE;
    if (animPlaying) flags |= SF_ANIM_PLAY;
    if (remoteTextActive()) flags |= SF_TEXT_EDIT;
    st.flags = flags;

    esp_now_send(cardputerMAC, (const uint8_t *)&st, sizeof(st));
}

static void processRemoteCmd(const RemoteCmd &cmd) {
    // Sequence dedupe (Cardputer increments seq)
    if (cmd.seq == lastRemoteSeq) return;
    lastRemoteSeq = cmd.seq;

    // If we're in the text input screen, only accept text-related commands
    if (remoteTextActive()) {
        switch (cmd.cmd) {
        case RCMD_TEXT_CHAR:      remoteTextInsert((char)cmd.val8); break;
        case RCMD_TEXT_BACKSPACE: remoteTextBackspace(); break;
        case RCMD_TEXT_NEWLINE:   remoteTextNewline(); break;
        case RCMD_TEXT_CONFIRM:   remoteTextConfirm(); break;
        case RCMD_TEXT_CANCEL:    remoteTextCancel(); break;
        case RCMD_STATUS_REQ:     espNowSendStatus(); break;
        default: break;
        }
        return;
    }

    switch (cmd.cmd) {
    case RCMD_STATUS_REQ:
        espNowSendStatus();
        break;

    case RCMD_TOOL_SET:
        if (cmd.val8 < TOOL_COUNT) {
            activeTool = (Tool)cmd.val8;
            shapeHasOrigin = false;
            polyPtCount = 0;
            curvePhase = 0;
            drawBottomBar();
        }
        break;
    case RCMD_TOOL_NEXT:
        activeTool = (Tool)(((int)activeTool + 1) % TOOL_COUNT);
        shapeHasOrigin = false;
        polyPtCount = 0;
        curvePhase = 0;
        drawBottomBar();
        break;
    case RCMD_TOOL_PREV:
        activeTool = (Tool)(((int)activeTool + TOOL_COUNT - 1) % TOOL_COUNT);
        shapeHasOrigin = false;
        polyPtCount = 0;
        curvePhase = 0;
        drawBottomBar();
        break;

    case RCMD_BRUSH_SIZE: {
        int bs = brushSize + cmd.delta;
        brushSize = constrain(bs, 1, 20);
        drawBottomBar();
        break;
    }

    case RCMD_UNDO:
        if (currentScreen == SCR_ANIM) animStop(); // stop playback before mutating frames
        undoPerform();
        pushCanvas();
        drawBottomBar();
        drawStatusBar();
        break;
    case RCMD_REDO:
        if (currentScreen == SCR_ANIM) animStop();
        redoPerform();
        pushCanvas();
        drawBottomBar();
        drawStatusBar();
        break;

    case RCMD_COLOR_SET:
        activeColor = cmd.val16;
        drawBottomBar();
        break;
    case RCMD_COLOR_SEC:
        secondColor = cmd.val16;
        shapeFillAutoSync();
        drawBottomBar();
        break;
    case RCMD_COLOR_SWAP: {
        uint16_t tmp = activeColor;
        activeColor = secondColor;
        secondColor = tmp;
        shapeFillAutoSync();
        drawBottomBar();
        break;
    }
    case RCMD_COLOR_PRESET:
        if (cmd.val8 < NUM_PRESETS) {
            activeColor = PRESET_COLORS[cmd.val8];
            drawBottomBar();
        }
        break;

    case RCMD_CLEAR:
        if (currentScreen == SCR_MAIN) {
            undoPush();
            clearCanvas(C_WHITE);
            pushCanvas();
        }
        break;

    case RCMD_SAVE:
        saveFile();
        break;

    case RCMD_ZOOM:
        if (cmd.delta > 0) {
            if (zoomLevel < ZOOM_MAX_LEVEL && !zoomPending) {
                zoomPending = true;
                setStatus("Tap canvas to zoom");
            }
        } else {
            zoomOut();
            if (currentScreen == SCR_MAIN) pushCanvas();
        }
        break;

    case RCMD_MIRROR_X:
        mirrorX = !mirrorX;
        drawLeftStrip();
        break;
    case RCMD_MIRROR_Y:
        mirrorY = !mirrorY;
        drawLeftStrip();
        break;

    case RCMD_GRID:
        gridOverlay = !gridOverlay;
        if (currentScreen == SCR_MAIN) pushCanvas();
        break;

    case RCMD_CONSTRAIN:
        constrainMode = !constrainMode;
        drawBottomBar();
        break;

    case RCMD_CUT_COPY:
        selCutMode = !selCutMode;
        drawBottomBar();
        break;

    case RCMD_STABILIZER:
        stabilizerLevel = cmd.val8 % 3;
        drawBottomBar();
        break;

    case RCMD_BRUSH_PATTERN:
        patternMode = cmd.val8 % 6;
        drawBottomBar();
        break;

    case RCMD_FILL_TOL: {
        int ft = (int)fillTolerance + cmd.delta * 5;
        fillTolerance = constrain(ft, 0, 100);
        drawBottomBar();
        break;
    }

    case RCMD_ANIM_PLAY:
        if (currentScreen == SCR_ANIM) animPlay();
        break;
    case RCMD_ANIM_STOP:
        if (currentScreen == SCR_ANIM) animStop();
        break;
    case RCMD_ANIM_NEXT:
        if (animCurFrame < animFrameCount - 1) {
            animSyncToFrame(animCurFrame + 1);
            if (currentScreen == SCR_MAIN) pushCanvas();
        }
        break;
    case RCMD_ANIM_PREV:
        if (animCurFrame > 0) {
            animSyncToFrame(animCurFrame - 1);
            if (currentScreen == SCR_MAIN) pushCanvas();
        }
        break;
    case RCMD_ANIM_ADD:
        animAddFrame();
        if (currentScreen == SCR_MAIN) pushCanvas();
        break;
    case RCMD_ANIM_DEL:
        animDeleteFrame();
        if (currentScreen == SCR_MAIN) pushCanvas();
        break;
    case RCMD_ANIM_DUP:
        animDuplicateFrame();
        if (currentScreen == SCR_MAIN) pushCanvas();
        break;

    case RCMD_GALLERY:
        if (currentScreen == SCR_MAIN) {
            countFiles(); scanFiles(); drawGalleryScreen();
        }
        break;

    case RCMD_SEL_FLIP_H:
        if (selBuf) { selFlipH(); pushCanvas(); }
        break;
    case RCMD_SEL_FLIP_V:
        if (selBuf) { selFlipV(); pushCanvas(); }
        break;
    case RCMD_SEL_ROTATE:
        if (selBuf) { selRotate90(); pushCanvas(); }
        break;
    case RCMD_SEL_CANCEL:
        selCancel();
        if (currentScreen == SCR_MAIN) pushCanvas();
        break;

    case RCMD_COLOR_PICK:
        if (currentScreen == SCR_MAIN) {
            cpSlot = 0;
            uint8_t cr, cg, cb; rgb565to888(activeColor, cr, cg, cb);
            cpR = cr; cpG = cg; cpB = cb;
            drawColorPickScreen();
        }
        break;

    case RCMD_ANIM_SCREEN:
        if (currentScreen == SCR_MAIN) {
            animCommitFrame();
            drawAnimScreen();
        } else if (currentScreen == SCR_ANIM) {
            drawMainScreen();
        }
        break;

    // v25-only Cardputer UX toggles (no-ops in this hybrid build)
    case RCMD_STATUS_TOGGLE:
    case RCMD_KEY_LEGEND:
        break;

    // Text commands outside of text screen: ignore (Cardputer only sends them when SF_TEXT_EDIT is set)
    case RCMD_TEXT_CHAR:
    case RCMD_TEXT_BACKSPACE:
    case RCMD_TEXT_CONFIRM:
    case RCMD_TEXT_CANCEL:
    case RCMD_TEXT_NEWLINE:
        break;

    default:
        break;
    }
}

static void espNowInit() {
WiFi.mode(WIFI_STA);
WiFi.STA.begin();
delay(100);
WiFi.disconnect();
esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);

    Serial.printf("CYD WiFi MAC: %s\n", WiFi.macAddress().c_str());

    if (esp_now_init() != ESP_OK) {
        Serial.println("ESP-NOW init FAILED (Cardputer remote disabled)");
        return;
    }
    esp_now_register_recv_cb(espNowRecvCb);
    Serial.println("ESP-NOW ready (Cardputer remote optional)");
}

static void espNowUpdate() {
    // Consume pending command from callback
    if (cmdPending) {
        noInterrupts();
        RemoteCmd cmd = pendingCmd;
        cmdPending = false;
        interrupts();
        processRemoteCmd(cmd);
    }

    // Periodic status push (only after we've learned Cardputer MAC)
    unsigned long now = millis();
    if (cardputerKnown && (now - lastStatusSend) >= STATUS_INTERVAL_MS) {
        lastStatusSend = now;
        espNowSendStatus();
    }
}


// ─────────────────────────────────────────────────────────────────────────────
// setup / loop
// ─────────────────────────────────────────────────────────────────────────────
void setup() {
    Serial.begin(115200);

    // Backlight on
    pinMode(BL_PIN, OUTPUT);
    digitalWrite(BL_PIN, HIGH);

    // TFT
    tft.begin();
    tft.setRotation(0);  // portrait
    tft.setSwapBytes(true);
    tft.fillScreen(TFT_BLACK);

    // Touch HSPI
    touchSPI.begin(TOUCH_CLK, TOUCH_MISO, TOUCH_MOSI, TOUCH_CS);
    touch.begin(touchSPI);
    touch.setRotation(0);

    // SD (VSPI default pins 18/19/23/5)
    sdOK = SD.begin(SD_CS);
    if (!sdOK) Serial.println("SD failed");

    // Random seed from analog noise
    { uint32_t seed = 0;
      for (int i = 0; i < 32; i++) { seed = (seed << 1) | (analogRead(34) & 1); delayMicroseconds(50); }
      randomSeed(seed); }

    // DO NOT allocate canvas yet — hub is lightweight. Canvas alloc happens on PPP_PAINT enter.
    // For startup we just need pet init (loads master save from SD).
    petInit();

    // Load Care Points stats
    cpLoad();

    // Optional Cardputer ADV remote (ESP-NOW)
    espNowInit();

    // Start at the hub
    pppMode = PPP_HUB;
    pppHubDirty = true;
    pppDrawHub();
}

void loop() {
    // ── PPP Mode Dispatcher ──────────────────────────────────────────────────
    switch (pppMode) {
    case PPP_HUB:
        pppHubLoop();
        return;
    case PPP_PET:
        petLoop();
        return;
    case PPP_SUDOKU:
        sudokuLoop();
        return;
    case PPP_MINESWEEPER:
        minesweeperLoop();
        return;
    case PPP_MEMORY:
        memoryLoop();
        return;
    case PPP_SIMON:
        simonLoop();
        return;
    case PPP_PICROSS:
        picrossLoop();
        return;
    case PPP_SHOP:
        shopLoop();
        return;
    case PPP_PAINT:
        break; // fall through to original paint loop below
    }

    // ═══════════════════════════════════════════════════════════════════════════
    // ORIGINAL PAINT LOOP (PPP_PAINT mode)
    // ═══════════════════════════════════════════════════════════════════════════

    // Legacy pet mode check (for advanced edit return path)
    if (petMode) { petLoop(); return; }

    // Cardputer remote (optional)
    espNowUpdate();
    // WTP: Watchy Transfer Protocol state machine
    wtpUpdate();

    // ── Status bar message expiry ────────────────────────────────────────────
    if (statusMsg[0] && millis() > statusExpiry && currentScreen == SCR_MAIN) {
        statusMsg[0] = '\0';
        drawStatusBar();
    }

    // ── Animation playback tick ───────────────────────────────────────────────
    if (animPlaying && currentScreen == SCR_ANIM) {
        unsigned long now = millis();
        unsigned long frameInterval = (animFrameDelay[animCurFrame] > 0) ? animFrameDelay[animCurFrame] : (1000UL / animFPS);
        if (now - animLastFrameTime >= frameInterval) {
            animLastFrameTime = now;
            int next;
            if (animPingPong) {
                next = animCurFrame + animPlayDir;
                if (next >= animFrameCount) { animPlayDir = -1; next = animCurFrame - 1; }
                if (next < 0)               { animPlayDir = 1;  next = animCurFrame + 1; }
                if (next < 0 || next >= animFrameCount) next = 0;
            } else {
                next = (animCurFrame + 1) % animFrameCount;
            }
            animLoadFromStore(next);   // decompress next frame into canvas
            animCurFrame = next;
            tft.startWrite();
            tft.setAddrWindow(CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H);
            tft.pushPixels(canvas, CANVAS_W * CANVAS_H);
            tft.endWrite();
            tft.fillRect(0, 0, 110, 18, 0x1082);
            tft.setTextColor(C_YELLOW, 0x1082);
            tft.setTextSize(1);
            tft.setCursor(2, 4);
            tft.printf("ANIM F:%d/%d %dfps%s", animCurFrame + 1, animFrameCount, animFPS, animPingPong ? " PP" : "");
        }
    }
    bool touching = touch.tirqTouched() && touch.touched();

    if (!touching) {
        if (wasDrawing) {
            // If lasso was being drawn, complete it
            if (activeTool == TOOL_LASSO && selPhase == SEL_LASSO_DRAW && lassoPtCount >= 3) {
                undoPush();  // snapshot before lasso cut
                selCaptureLasso();
                selPhase = SEL_LASSO_PLACE;
                selDrawOutline();
                setStatus("Tap dest (inside=keep)");
            } else if (activeTool == TOOL_LASSO && selPhase == SEL_LASSO_DRAW) {
                // Too few points — cancel
                selPhase = SEL_NONE;
                lassoPtCount = 0;
                pushCanvas();
                setStatus("Lasso cancelled");
            }
            lastDrawX  = -1;
            lastDrawY  = -1;
            wasDrawing = false;
            if (currentScreen == SCR_MAIN) drawStatusBar();  // update undo count
        }
        return;
    }

    TS_Point p = touch.getPoint();
    int tx = map(p.x, 200, 3800, 0, 240);
    int ty = map(p.y, 200, 3800, 0, 320);
    tx = constrain(tx, 0, 239);
    ty = constrain(ty, 0, 319);

    // ── Touch sample averaging — reduces XPT2046 noise ───────────────────────
    // Take 3 rapid samples and average them. Discard if they spread too far
    // (usually means the stylus just lifted or landed — a transient spike).
    {
        TS_Point p2 = touch.getPoint();
        TS_Point p3 = touch.getPoint();
        // Raw average
        int rx = ((int)p.x + p2.x + p3.x) / 3;
        int ry = ((int)p.y + p2.y + p3.y) / 3;
        // Reject if any sample deviates more than 200 raw units (spike filter)
        int sx = max(abs((int)p.x - rx), max(abs((int)p2.x - rx), abs((int)p3.x - rx)));
        int sy = max(abs((int)p.y - ry), max(abs((int)p2.y - ry), abs((int)p3.y - ry)));
        if (sx > 200 || sy > 200) return;  // transient — skip this poll cycle
        tx = map(rx, 200, 3800, 0, 240);
        ty = map(ry, 200, 3800, 0, 320);
        tx = constrain(tx, 0, 239);
        ty = constrain(ty, 0, 319);
    }

    // ── WTP picker overlay intercepts ALL touches when visible ─────────────
    // Must be checked BEFORE canvas drawing paths, otherwise brush/fill/lasso
    // handlers consume the touch and the picker buttons are unreachable.
    if (wtpHandlePickerTouch(tx, ty)) return;

    // ── Smooth drawing path — only on SCR_MAIN ────────────────────────────────
    if (currentScreen == SCR_MAIN && !zoomPending &&
        rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H) &&
        isContinuousTool(activeTool))
    {
        int cx, cy;
        if ((zoomLevel > 0)) {
            cx = screenToCanvasX(tx);
            cy = screenToCanvasY(ty);
        } else {
            cx = tx - CANVAS_X;
            cy = ty - CANVAS_Y;
        }
        cx = constrain(cx, 0, CANVAS_W - 1);
        cy = constrain(cy, 0, CANVAS_H - 1);

        // Line stabilizer — smooths resistive touch jitter
        if (stabilizerLevel > 0 && lastDrawX >= 0) {
            // Lower factor = heavier smoothing (more lag, smoother line)
            float factor = (stabilizerLevel == 1) ? 0.3f : 0.12f;
            stabX = stabX + ((float)cx - stabX) * factor;
            stabY = stabY + ((float)cy - stabY) * factor;
            cx = (int)(stabX + 0.5f);
            cy = (int)(stabY + 0.5f);
        } else {
            stabX = cx;
            stabY = cy;
        }

        if (lastDrawX < 0) {
            stabX = cx; stabY = cy;  // reset accumulator on new stroke
            undoPush();
            toolApply(cx, cy);
        } else {
            int dx = cx - lastDrawX, dy = cy - lastDrawY;
            int minDist = (stabilizerLevel > 0) ? 1 : ((zoomLevel > 0) ? 2 : 8);
            if (dx*dx + dy*dy < minDist) return;
            toolApplyLine(lastDrawX, lastDrawY, cx, cy);
        }
        lastDrawX  = cx;
        lastDrawY  = cy;
        wasDrawing = true;
        return;
    }

    // ── Lasso drawing — continuous point collection ─────────────────────────
    if (currentScreen == SCR_MAIN && !zoomPending &&
        rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H) &&
        activeTool == TOOL_LASSO && selPhase == SEL_LASSO_DRAW)
    {
        int cx, cy;
        if ((zoomLevel > 0)) {
            cx = screenToCanvasX(tx);
            cy = screenToCanvasY(ty);
        } else {
            cx = tx - CANVAS_X;
            cy = ty - CANVAS_Y;
        }
        cx = constrain(cx, 0, CANVAS_W - 1);
        cy = constrain(cy, 0, CANVAS_H - 1);

        // Add point if moved enough and have room
        if (lassoPtCount < LASSO_MAX_PTS) {
            if (lassoPtCount == 0 || abs(cx - lassoX[lassoPtCount-1]) > 1 || abs(cy - lassoY[lassoPtCount-1]) > 1) {
                lassoX[lassoPtCount] = cx;
                lassoY[lassoPtCount] = cy;
                lassoPtCount++;
                // Draw point on screen as visual feedback
                int sx2, sy2;
                if ((zoomLevel > 0)) {
                    sx2 = CANVAS_X + (cx - zoomVX) * CANVAS_W / zoomVW;
                    sy2 = CANVAS_Y + (cy - zoomVY) * CANVAS_H / zoomVH;
                } else {
                    sx2 = CANVAS_X + cx;
                    sy2 = CANVAS_Y + cy;
                }
                tft.drawPixel(sx2, sy2, C_YELLOW);
            }
        }
        wasDrawing = true;
        return;
    }

    // ── Selection tap handling (rect corner1/corner2/place, lasso place) ────
    if (currentScreen == SCR_MAIN && !zoomPending &&
        rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H) &&
        isSelectionTool(activeTool) && selPhase != SEL_LASSO_DRAW)
    {
        unsigned long now = millis();
        if (now - lastCanvasTap < CANVAS_DEBOUNCE_MS) return;
        lastCanvasTap = now;

        int cx, cy;
        if ((zoomLevel > 0)) {
            cx = screenToCanvasX(tx);
            cy = screenToCanvasY(ty);
        } else {
            cx = tx - CANVAS_X;
            cy = ty - CANVAS_Y;
        }
        cx = constrain(cx, 0, CANVAS_W - 1);
        cy = constrain(cy, 0, CANVAS_H - 1);

        if (activeTool == TOOL_SEL_RECT) {
            if (selPhase == SEL_NONE || selPhase == SEL_CORNER1) {
                selX1 = cx; selY1 = cy;
                selPhase = SEL_CORNER2;
                // Draw crosshair for corner 1
                int ox, oy;
                if ((zoomLevel > 0)) {
                    ox = CANVAS_X + (cx - zoomVX) * CANVAS_W / zoomVW;
                    oy = CANVAS_Y + (cy - zoomVY) * CANVAS_H / zoomVH;
                } else { ox = CANVAS_X + cx; oy = CANVAS_Y + cy; }
                tft.drawLine(ox-5, oy, ox+5, oy, C_CYAN);
                tft.drawLine(ox, oy-5, ox, oy+5, C_CYAN);
                setStatus("Tap corner 2");
            } else if (selPhase == SEL_CORNER2) {
                selX2 = cx; selY2 = cy;
                // Normalize
                if (selX1 > selX2) { int t=selX1; selX1=selX2; selX2=t; }
                if (selY1 > selY2) { int t=selY1; selY1=selY2; selY2=t; }
                undoPush();  // snapshot before cut
                selCaptureRect();
                selPhase = SEL_PLACE;
                pushCanvas();  // show the cleared source area
                selDrawOutline();
                setStatus("Tap dest (inside=keep)");
            } else if (selPhase == SEL_PLACE) {
                if (cx >= selX1 && cx <= selX2 && cy >= selY1 && cy <= selY2) {
                    selPlace(selX1, selY1);
                } else {
                    selPlace(cx, cy);
                }
                pushCanvas();
                drawBottomBar();
                drawStatusBar();
            }
        } else if (activeTool == TOOL_LASSO) {
            if (selPhase == SEL_NONE) {
                // First tap starts lasso drawing
                selPhase = SEL_LASSO_DRAW;
                lassoPtCount = 0;
                lassoX[0] = cx; lassoY[0] = cy;
                lassoPtCount = 1;
                setStatus("Draw outline...");
            } else if (selPhase == SEL_LASSO_PLACE) {
                if (cx >= selX1 && cx <= selX2 && cy >= selY1 && cy <= selY2) {
                    selPlace(selX1, selY1);
                } else {
                    selPlace(cx, cy);
                }
                pushCanvas();
                drawBottomBar();
                drawStatusBar();
            }
        }
        return;
    }

    // ── Single-tap canvas tools (Fill / Eyedropper) ──────────────────────────
    // These need their own debounce, completely independent of the UI debounce,
    // so a tool-select tap doesn't block the very next canvas tap.
    if (currentScreen == SCR_MAIN && !zoomPending &&
        rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H) &&
        isSingleTapTool(activeTool))
    {
        lastDrawX  = -1;
        lastDrawY  = -1;
        wasDrawing = false;

        unsigned long now = millis();
        if (now - lastCanvasTap < CANVAS_DEBOUNCE_MS) return;
        lastCanvasTap = now;

        int cx, cy;
        if ((zoomLevel > 0)) {
            cx = screenToCanvasX(tx);
            cy = screenToCanvasY(ty);
        } else {
            cx = tx - CANVAS_X;
            cy = ty - CANVAS_Y;
        }
        cx = constrain(cx, 0, CANVAS_W - 1);
        cy = constrain(cy, 0, CANVAS_H - 1);

        if (activeTool == TOOL_FILL) {
            undoPush();
            floodFill(cx, cy, activeColor);
            pushCanvas();
        } else if (activeTool == TOOL_EYEDROP) {
            activeColor = canvasGet(cx, cy);
            drawBottomBar();
        } else if (activeTool == TOOL_COL_REPLACE) {
            // v24: Replace tapped color with active color
            uint16_t oldC = canvasGet(cx, cy);
            if (oldC != activeColor) {
                undoPush();
                for (int p = 0; p < CANVAS_W * CANVAS_H; p++) {
                    if (colorMatch565(canvas[p], oldC)) canvas[p] = activeColor;
                }
                pushCanvas();
                setStatus("Colors replaced");
            }
        } else if (activeTool == TOOL_WAND) {
            // v24: Magic wand selection
            undoPush();
            wandSelect(cx, cy);
        } else if (activeTool == TOOL_TEXT) {
            // Store placement position, open text input screen
            shapeOriginX = cx; shapeOriginY = cy;
            drawTextInputScreen();
        }
        return;
    }

    // ── Two-tap shape tools (also use canvas debounce) ───────────────────────
    if (currentScreen == SCR_MAIN && !zoomPending &&
        rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H) &&
        isTwoTapTool(activeTool))
    {
        lastDrawX  = -1;
        lastDrawY  = -1;
        wasDrawing = false;

        unsigned long now2 = millis();
        if (now2 - lastCanvasTap < CANVAS_DEBOUNCE_MS) return;
        lastCanvasTap = now2;

        // Delegate to handleMainTouch which has the two-tap state machine
        handleMainTouch(tx, ty);
        return;
    }


    // ── Multi-tap tools (polygon, curve) ──────────────────────────────────
    if (currentScreen == SCR_MAIN && !zoomPending &&
        rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H) &&
        isMultiTapTool(activeTool))
    {
        lastDrawX = -1; lastDrawY = -1; wasDrawing = false;
        unsigned long nowMT = millis();
        if (nowMT - lastCanvasTap < CANVAS_DEBOUNCE_MS) return;

        int cx, cy;
        if (zoomLevel > 0) { cx = screenToCanvasX(tx); cy = screenToCanvasY(ty); }
        else { cx = tx - CANVAS_X; cy = ty - CANVAS_Y; }
        cx = constrain(cx, 0, CANVAS_W - 1);
        cy = constrain(cy, 0, CANVAS_H - 1);

        if (activeTool == TOOL_POLYGON) {
            // Double-tap detection: close polygon if tapping near last point quickly
            if (polyPtCount >= 3 && (nowMT - polyLastTap < 450) &&
                abs(cx - polyX[polyPtCount-1]) < 8 && abs(cy - polyY[polyPtCount-1]) < 8) {
                undoPush();
                drawPolygon();
                pushCanvas();
                polyPtCount = 0;
                setStatus("Polygon done");
                lastCanvasTap = nowMT;
                return;
            }
            polyLastTap = nowMT;
            if (polyPtCount < POLY_MAX_PTS) {
                polyX[polyPtCount] = cx;
                polyY[polyPtCount] = cy;
                polyPtCount++;
                // Draw vertex marker on screen
                int sx2, sy2;
                if (zoomLevel > 0) {
                    sx2 = CANVAS_X + (cx - zoomVX) * CANVAS_W / zoomVW;
                    sy2 = CANVAS_Y + (cy - zoomVY) * CANVAS_H / zoomVH;
                } else { sx2 = CANVAS_X + cx; sy2 = CANVAS_Y + cy; }
                tft.fillCircle(sx2, sy2, 3, C_LIME);
                // Draw edge to previous point
                if (polyPtCount > 1) {
                    int px = polyX[polyPtCount-2], py = polyY[polyPtCount-2];
                    int psx, psy;
                    if (zoomLevel > 0) {
                        psx = CANVAS_X + (px - zoomVX) * CANVAS_W / zoomVW;
                        psy = CANVAS_Y + (py - zoomVY) * CANVAS_H / zoomVH;
                    } else { psx = CANVAS_X + px; psy = CANVAS_Y + py; }
                    tft.drawLine(psx, psy, sx2, sy2, C_LIME);
                }
                char pmsg[16]; snprintf(pmsg, 16, "Pt %d (x2=end)", polyPtCount);
                setStatus(pmsg);
            }
        } else if (activeTool == TOOL_CURVE) {
            if (curvePhase == 0) {
                curveX0 = cx; curveY0 = cy;
                curvePhase = 1;
                int sx2, sy2;
                if (zoomLevel > 0) { sx2 = CANVAS_X+(cx-zoomVX)*CANVAS_W/zoomVW; sy2 = CANVAS_Y+(cy-zoomVY)*CANVAS_H/zoomVH; }
                else { sx2 = CANVAS_X+cx; sy2 = CANVAS_Y+cy; }
                tft.drawLine(sx2-5, sy2, sx2+5, sy2, C_CYAN);
                tft.drawLine(sx2, sy2-5, sx2, sy2+5, C_CYAN);
                setStatus("Tap end point");
            } else if (curvePhase == 1) {
                curveX1 = cx; curveY1 = cy;
                curvePhase = 2;
                int sx2, sy2;
                if (zoomLevel > 0) { sx2 = CANVAS_X+(cx-zoomVX)*CANVAS_W/zoomVW; sy2 = CANVAS_Y+(cy-zoomVY)*CANVAS_H/zoomVH; }
                else { sx2 = CANVAS_X+cx; sy2 = CANVAS_Y+cy; }
                tft.drawLine(sx2-5, sy2, sx2+5, sy2, C_MAGENTA);
                tft.drawLine(sx2, sy2-5, sx2, sy2+5, C_MAGENTA);
                setStatus("Tap control pt");
            } else {
                undoPush();
                drawBezierCurve(curveX0, curveY0, curveX1, curveY1, cx, cy);
                pushCanvas();
                curvePhase = 0;
                setStatus("Curve drawn");
            }
        }
        lastCanvasTap = nowMT;
        return;
    }
    // ── UI / one-shot touch path (debounced) ─────────────────────────────────
    lastDrawX  = -1;
    lastDrawY  = -1;
    wasDrawing = false;

    unsigned long nowUI = millis();
    if (nowUI - lastTouch < TOUCH_DEBOUNCE_MS) return;
    lastTouch = nowUI;

    switch (currentScreen) {
        case SCR_MAIN:
        if (!wtpHandlePickerTouch(tx, ty)) handleMainTouch(tx, ty);
        break;
        case SCR_COLOR_PICK: handleColorPickTouch(tx, ty); break;
        case SCR_GALLERY:    handleGalleryTouch(tx, ty); break;
        case SCR_CONFIRM:    handleConfirmTouch(tx, ty); break;
        case SCR_ANIM:       handleAnimTouch(tx, ty); break;
        case SCR_RENAME:     handleRenameTouch(tx, ty); break;
        case SCR_TOOL_SEL:   handleToolSelectTouch(tx, ty); break;
        case SCR_BRUSH_SEL:  handleBrushSelectTouch(tx, ty); break;
        case SCR_TEXT_INPUT:  handleTextInputTouch(tx, ty); break;
        default:
            if ((int)currentScreen == CIVPS_SCR) handleCivpsTouch(tx, ty);
            break;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Canvas helpers
// ─────────────────────────────────────────────────────────────────────────────
inline uint16_t canvasGet(int x, int y) {
    return canvas[y * CANVAS_W + x];
}
inline void canvasSet(int x, int y, uint16_t c) {
    canvas[y * CANVAS_W + x] = c;
}
void clearCanvas(uint16_t color) {
    for (int i = 0; i < CANVAS_W * CANVAS_H; i++) canvas[i] = color;
}
void pushCanvas() {
    if ((zoomLevel > 0)) {
        pushCanvasZoomed(); return;
    }
    static uint16_t lb[CANVAS_W];
    tft.startWrite();
    tft.setAddrWindow(CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H);
    for (int y = 0; y < CANVAS_H; y++) {
        const uint16_t *row = &canvas[y * CANVAS_W];
        bool hasTransparent = false;
        for (int x = 0; x < CANVAS_W; x++) {
            if (row[x] == CIVPS_TRANS) { hasTransparent = true; break; }
        }
        if (!hasTransparent) {
            tft.pushPixels((uint16_t *)row, CANVAS_W);
        } else {
            for (int x = 0; x < CANVAS_W; x++) {
                if (row[x] == CIVPS_TRANS)
                    lb[x] = ((x ^ y) & 1) ? 0xCE79 : 0x8410;
                else
                    lb[x] = row[x];
            }
            tft.pushPixels(lb, CANVAS_W);
        }
    }
    tft.endWrite();
}

// ─────────────────────────────────────────────────────────────────────────────
// Zoom helpers
// ─────────────────────────────────────────────────────────────────────────────

// Convert screen pixel to canvas coordinate (accounts for zoom viewport)
int screenToCanvasX(int sx) {
    return zoomVX + (sx - CANVAS_X) * zoomVW / CANVAS_W;
}
int screenToCanvasY(int sy) {
    return zoomVY + (sy - CANVAS_Y) * zoomVH / CANVAS_H;
}

void zoomIn(int cx, int cy) {
    // cx,cy are in canvas space; zoom in centred on that point
    if (zoomLevel >= ZOOM_MAX_LEVEL) { zoomPending = false; return; }
    zoomLevel++;
    zoomPending = false;

    // New viewport size depends on zoom level:
    // 0:200, 1:100, 2:50, 3:25, 4:16 (12.5×), 5:12 (~16×)
    int newW;
    if      (zoomLevel <= 3) newW = CANVAS_W >> zoomLevel;
    else if (zoomLevel == 4) newW = 16;
    else                     newW = 12;
    int newH = newW;

    zoomVX = constrain(cx - newW / 2, 0, CANVAS_W - newW);
    zoomVY = constrain(cy - newH / 2, 0, CANVAS_H - newH);
    zoomVW = newW;
    zoomVH = newH;
}

void zoomOut() {
    zoomPending = false;
    if (zoomLevel <= 0) return;

    // Remember the centre of the current viewport so we can re-centre the wider view
    int cx = zoomVX + zoomVW / 2;
    int cy = zoomVY + zoomVH / 2;

    zoomLevel--;
    if (zoomLevel == 0) {
        zoomVX = 0; zoomVY = 0;
        zoomVW = CANVAS_W; zoomVH = CANVAS_H;
        return;
    }

    int newW;
    if      (zoomLevel <= 3) newW = CANVAS_W >> zoomLevel;
    else if (zoomLevel == 4) newW = 16;
    else                     newW = 12;
    int newH = newW;

    zoomVX = constrain(cx - newW / 2, 0, CANVAS_W - newW);
    zoomVY = constrain(cy - newH / 2, 0, CANVAS_H - newH);
    zoomVW = newW;
    zoomVH = newH;
}

// Push canvas to TFT with zoom (nearest-neighbour scaling)
void pushCanvasZoomed() {
    static uint16_t lb[CANVAS_W];
    tft.startWrite();
    tft.setAddrWindow(CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H);
    for (int sy = 0; sy < CANVAS_H; sy++) {
        int srcY = zoomVY + sy * zoomVH / CANVAS_H;
        if (srcY >= CANVAS_H) srcY = CANVAS_H - 1;
        for (int sx = 0; sx < CANVAS_W; sx++) {
            int srcX = zoomVX + sx * zoomVW / CANVAS_W;
            if (srcX >= CANVAS_W) srcX = CANVAS_W - 1;
            uint16_t c = canvas[srcY * CANVAS_W + srcX];
            // Transparent pixels show as checkerboard
            if (c == CIVPS_TRANS) {
                c = ((srcX ^ srcY) & 1) ? 0xCE79 : 0x8410;  // light/dark gray checker
            }
            lb[sx] = c;
        }
        // Grid overlay at zoom >= 2 (4x and above only)
// Grid overlay aligned to actual viewport sampling (fixes 16x drift)
if (gridOverlay && zoomLevel >= 2) {
    static int prevSrcY = -1;
    bool newRow = (srcY != prevSrcY);
    prevSrcY = srcY;

    int prevSrcX = -1;
    for (int sx = 0; sx < CANVAS_W; sx++) {
        int srcX = zoomVX + sx * zoomVW / CANVAS_W;

        bool newCol = (srcX != prevSrcX);
        prevSrcX = srcX;

        if (newCol || newRow) {
            // XOR with gray for visibility on any background
            lb[sx] ^= 0x4208;
        }
    }
}
        tft.pushPixels(lb, CANVAS_W);
    }
    tft.endWrite();
}

// ─────────────────────────────────────────────────────────────────────────────
// Undo / Redo
// ─────────────────────────────────────────────────────────────────────────────

static void undoFreeSlot(UndoSlot *s) {
    if (s->data) { free(s->data); s->data = nullptr; s->size = 0; }
}

void undoClearAll() {
    for (int i = 0; i < UNDO_MAX_SLOTS; i++) undoFreeSlot(&undoStack[i]);
    undoCount = 0; undoTop = 0;
}

void redoClearAll() {
    for (int i = 0; i < UNDO_MAX_SLOTS; i++) undoFreeSlot(&redoStack[i]);
    redoCount = 0; redoTop = 0;
}

// Push current canvas state onto undo stack (call BEFORE modifying canvas)
void undoPush() {
    // Dry-run to get compressed size
    uint32_t sz = rleCompress(canvas, nullptr, 0);
    if (sz == 0) return;
    // Check heap budget
    if (ESP.getFreeHeap() - sz < UNDO_HEAP_RESERVE) {
        // Drop oldest undo to make room
        if (undoCount > 0) {
            int oldest = (undoTop - undoCount + UNDO_MAX_SLOTS) % UNDO_MAX_SLOTS;
            undoFreeSlot(&undoStack[oldest]);
            undoCount--;
        }
        if (ESP.getFreeHeap() - sz < UNDO_HEAP_RESERVE) return;  // still not enough
    }
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return;
    rleCompress(canvas, buf, sz);
    // Free the slot we're about to overwrite
    undoFreeSlot(&undoStack[undoTop]);
    undoStack[undoTop].data = buf;
    undoStack[undoTop].size = sz;
    undoTop = (undoTop + 1) % UNDO_MAX_SLOTS;
    if (undoCount < UNDO_MAX_SLOTS) undoCount++;
    // Any new action invalidates the redo stack
    redoClearAll();
}

// Undo: restore previous canvas state
void undoPerform() {
    if (undoCount <= 0) return;
    // Push current state to redo stack before restoring
    uint32_t rsz = rleCompress(canvas, nullptr, 0);
    if (rsz > 0 && ESP.getFreeHeap() - rsz >= UNDO_HEAP_RESERVE) {
        uint8_t *rbuf = (uint8_t *)malloc(rsz);
        if (rbuf) {
            rleCompress(canvas, rbuf, rsz);
            undoFreeSlot(&redoStack[redoTop]);
            redoStack[redoTop].data = rbuf;
            redoStack[redoTop].size = rsz;
            redoTop = (redoTop + 1) % UNDO_MAX_SLOTS;
            if (redoCount < UNDO_MAX_SLOTS) redoCount++;
        }
    }
    // Pop from undo stack
    undoTop = (undoTop - 1 + UNDO_MAX_SLOTS) % UNDO_MAX_SLOTS;
    undoCount--;
    rleDecompress(undoStack[undoTop].data, undoStack[undoTop].size, canvas);
    undoFreeSlot(&undoStack[undoTop]);
    pushCanvas();
    if (currentScreen == SCR_MAIN) drawStatusBar();
}

// Redo: restore next canvas state
void redoPerform() {
    if (redoCount <= 0) return;
    // Push current state back to undo stack
    uint32_t usz = rleCompress(canvas, nullptr, 0);
    if (usz > 0) {
        uint8_t *ubuf = (uint8_t *)malloc(usz);
        if (ubuf) {
            rleCompress(canvas, ubuf, usz);
            undoFreeSlot(&undoStack[undoTop]);
            undoStack[undoTop].data = ubuf;
            undoStack[undoTop].size = usz;
            undoTop = (undoTop + 1) % UNDO_MAX_SLOTS;
            if (undoCount < UNDO_MAX_SLOTS) undoCount++;
        }
    }
    // Pop from redo stack
    redoTop = (redoTop - 1 + UNDO_MAX_SLOTS) % UNDO_MAX_SLOTS;
    redoCount--;
    rleDecompress(redoStack[redoTop].data, redoStack[redoTop].size, canvas);
    undoFreeSlot(&redoStack[redoTop]);
    pushCanvas();
    if (currentScreen == SCR_MAIN) drawStatusBar();
}

// ─────────────────────────────────────────────────────────────────────────────
// Selection tools
// ─────────────────────────────────────────────────────────────────────────────

void selCancel() {
    selPhase = SEL_NONE;
    lassoPtCount = 0;
    if (selBuf) { free(selBuf); selBuf = nullptr; }
    if (selMask) { free(selMask); selMask = nullptr; }
    selW = 0; selH = 0;
}

// Get a bit from the lasso mask (packed 8 pixels per byte)
bool selMaskGet(int x, int y) {
    if (!selMask || x < 0 || x >= selW || y < 0 || y >= selH) return false;
    int bit = y * selW + x;
    return (selMask[bit >> 3] >> (bit & 7)) & 1;
}

// Set a bit in the lasso mask
static void selMaskSet(uint8_t *mask, int w, int x, int y) {
    int bit = y * w + x;
    mask[bit >> 3] |= (1 << (bit & 7));
}

// Capture rectangular selection from canvas
void selCaptureRect() {
    selW = selX2 - selX1 + 1;
    selH = selY2 - selY1 + 1;
    if (selW <= 0 || selH <= 0) { selCancel(); return; }


    // If an older selection buffer is still around, free it (safe no-op).
    if (selBuf) { free(selBuf); selBuf = nullptr; }
    if (selMask) { free(selMask); selMask = nullptr; }
    size_t sz = selW * selH * sizeof(uint16_t);
    selBuf = (uint16_t *)malloc(sz);
    if (!selBuf) { setStatus("No mem for sel"); selCancel(); return; }


    // v24 upgrade: always keep a 1-bit mask for selections.
    // Rect selections are fully opaque, so all bits are 1.
    int maskBytes = (selW * selH + 7) / 8;
    selMask = (uint8_t *)malloc(maskBytes);
    if (!selMask) { setStatus("No mem for mask"); selCancel(); return; }
    memset(selMask, 0xFF, maskBytes);
    // Copy pixels from canvas
    for (int y = 0; y < selH; y++) {
        for (int x = 0; x < selW; x++) {
            selBuf[y * selW + x] = canvas[(selY1 + y) * CANVAS_W + (selX1 + x)];
        }
    }
    // v24: Clear source only in cut mode
    if (selCutMode) {
        for (int y = selY1; y <= selY2; y++)
            for (int x = selX1; x <= selX2; x++)
                canvas[y * CANVAS_W + x] = C_WHITE;
    }
}

// Build the lasso mask from the outline points using scanline fill
void selBuildLassoMask() {
    if (lassoPtCount < 3) return;

    // Find bounding box
    int minX = CANVAS_W, minY = CANVAS_H, maxX = 0, maxY = 0;
    for (int i = 0; i < lassoPtCount; i++) {
        if (lassoX[i] < minX) minX = lassoX[i];
        if (lassoY[i] < minY) minY = lassoY[i];
        if (lassoX[i] > maxX) maxX = lassoX[i];
        if (lassoY[i] > maxY) maxY = lassoY[i];
    }
    selX1 = minX; selY1 = minY; selX2 = maxX; selY2 = maxY;
    selW = selX2 - selX1 + 1;
    selH = selY2 - selY1 + 1;
    if (selW <= 0 || selH <= 0) return;

    // Allocate mask (1 bit per pixel, packed)
    int maskBytes = (selW * selH + 7) / 8;
    selMask = (uint8_t *)calloc(maskBytes, 1);
    if (!selMask) { setStatus("No mem for mask"); return; }

    // First: mark all edge pixels on the lasso outline
    for (int i = 0; i < lassoPtCount; i++) {
        int j = (i + 1) % lassoPtCount;
        // Bresenham line between consecutive lasso points
        int ax = lassoX[i] - selX1, ay = lassoY[i] - selY1;
        int bx = lassoX[j] - selX1, by = lassoY[j] - selY1;
        int dx = abs(bx - ax), sx = ax < bx ? 1 : -1;
        int dy = -abs(by - ay), sy = ay < by ? 1 : -1;
        int err = dx + dy;
        while (true) {
            if (ax >= 0 && ax < selW && ay >= 0 && ay < selH)
                selMaskSet(selMask, selW, ax, ay);
            if (ax == bx && ay == by) break;
            int e2 = 2 * err;
            if (e2 >= dy) { err += dy; ax += sx; }
            if (e2 <= dx) { err += dx; ay += sy; }
        }
    }

    // Scanline fill: for each row, use ray-casting to determine inside/outside
    for (int row = 0; row < selH; row++) {
        // Count edge crossings from left using the polygon edges
        // Simple even-odd rule scanline
        int canvasRow = selY1 + row;
        for (int col = 0; col < selW; col++) {
            int canvasCol = selX1 + col;
            // Ray-cast from this point to the left — count polygon edge crossings
            int crossings = 0;
            for (int i = 0; i < lassoPtCount; i++) {
                int j = (i + 1) % lassoPtCount;
                int yi = lassoY[i], yj = lassoY[j];
                int xi = lassoX[i], xj = lassoX[j];
                // Does this edge cross the horizontal ray at canvasRow going left from canvasCol?
                if ((yi <= canvasRow && yj > canvasRow) || (yj <= canvasRow && yi > canvasRow)) {
                    float xIntersect = xi + (float)(canvasRow - yi) / (yj - yi) * (xj - xi);
                    if (xIntersect < canvasCol) crossings++;
                }
            }
            if (crossings & 1) {
                selMaskSet(selMask, selW, col, row);
            }
        }
    }
}

// Capture lasso selection from canvas using mask
void selCaptureLasso() {
    
    // Free any existing selection buffers (safe no-op).
    if (selBuf) { free(selBuf); selBuf = nullptr; }
    if (selMask) { free(selMask); selMask = nullptr; }
selBuildLassoMask();
    if (!selMask || selW <= 0 || selH <= 0) { selCancel(); return; }

    size_t sz = selW * selH * sizeof(uint16_t);
    selBuf = (uint16_t *)malloc(sz);
    if (!selBuf) { setStatus("No mem for sel"); selCancel(); return; }

    // Copy masked pixels, clear source
    for (int y = 0; y < selH; y++) {
        for (int x = 0; x < selW; x++) {
            if (selMaskGet(x, y)) {
                selBuf[y * selW + x] = canvas[(selY1 + y) * CANVAS_W + (selX1 + x)];
                if (selCutMode) canvas[(selY1 + y) * CANVAS_W + (selX1 + x)] = C_WHITE;
            } else {
                selBuf[y * selW + x] = C_WHITE;  // transparent
            }
        }
    }
}

// Place selection at destination
void selPlace(int destX, int destY) {
    if (!selBuf || selW <= 0 || selH <= 0) { selCancel(); return; }

    for (int y = 0; y < selH; y++) {
        for (int x = 0; x < selW; x++) {
            int dx = destX + x, dy = destY + y;
            if (dx < 0 || dx >= CANVAS_W || dy < 0 || dy >= CANVAS_H) continue;
            bool masked = selMask ? selMaskGet(x, y) : true;
            if (masked) {
                canvas[dy * CANVAS_W + dx] = selBuf[y * selW + x];
            }
        }
    }
    selCancel();
    setStatus("Placed");
}

// Draw dashed outline of selection on TFT (overlay, doesn't modify canvas)
void selDrawOutline() {
    if (selW <= 0 || selH <= 0) return;
    // Map selection bounds to screen coords
    int sx1, sy1, sx2, sy2;
    if ((zoomLevel > 0)) {
        sx1 = CANVAS_X + (selX1 - zoomVX) * CANVAS_W / zoomVW;
        sy1 = CANVAS_Y + (selY1 - zoomVY) * CANVAS_H / zoomVH;
        sx2 = CANVAS_X + (selX2 - zoomVX) * CANVAS_W / zoomVW;
        sy2 = CANVAS_Y + (selY2 - zoomVY) * CANVAS_H / zoomVH;
    } else {
        sx1 = CANVAS_X + selX1; sy1 = CANVAS_Y + selY1;
        sx2 = CANVAS_X + selX2; sy2 = CANVAS_Y + selY2;
    }
    // Draw dashed rect
    for (int x = sx1; x <= sx2; x++) {
        if ((x & 3) < 2) { tft.drawPixel(x, sy1, C_CYAN); tft.drawPixel(x, sy2, C_CYAN); }
    }
    for (int y = sy1; y <= sy2; y++) {
        if ((y & 3) < 2) { tft.drawPixel(sx1, y, C_CYAN); tft.drawPixel(sx2, y, C_CYAN); }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// v24: Helper functions
// ─────────────────────────────────────────────────────────────────────────────

// Color distance for tolerance
int colorDist565(uint16_t a, uint16_t b) {
    int dR = abs(((a >> 11) & 0x1F) - ((b >> 11) & 0x1F));
    int dG = abs(((a >> 5) & 0x3F)  - ((b >> 5) & 0x3F));
    int dB = abs((a & 0x1F) - (b & 0x1F));
    return dR + dG + dB;
}

bool colorMatch(uint16_t a, uint16_t b) {
    if (fillTolerance == 0) return a == b;
    return colorDist565(a, b) <= (int)fillTolerance;
}

// v24: colorMatch565 for color replace (always uses tolerance)
bool colorMatch565(uint16_t a, uint16_t b) {
    return colorMatch(a, b);
}

bool patternCheck(int x, int y) {
    switch (patternMode) {
        case 0: return true;
        case 1: return ((x + y) & 1) == 0;
        case 2: return (x % 3 == 0) && (y % 3 == 0);
        case 3: return (y % 3 == 0);
        case 4: return (x % 3 == 0);
        case 5: return ((x + y) % 4 == 0);
        default: return true;
    }
}



void selFlipH() {
    if (!selBuf || selW <= 0 || selH <= 0) return;
    for (int y = 0; y < selH; y++) {
        for (int x = 0; x < selW / 2; x++) {
            int mx = selW - 1 - x;
            uint16_t tmp = selBuf[y * selW + x];
            selBuf[y * selW + x] = selBuf[y * selW + mx];
            selBuf[y * selW + mx] = tmp;
            if (selMask) {
                bool a = selMaskGet(x, y), b = selMaskGet(mx, y);
                int bitA = y * selW + x, bitB = y * selW + mx;
                if (a) selMask[bitB >> 3] |= (1 << (bitB & 7)); else selMask[bitB >> 3] &= ~(1 << (bitB & 7));
                if (b) selMask[bitA >> 3] |= (1 << (bitA & 7)); else selMask[bitA >> 3] &= ~(1 << (bitA & 7));
            }
        }
    }
    setStatus("Flipped H");
}

void selFlipV() {
    if (!selBuf || selW <= 0 || selH <= 0) return;
    for (int y = 0; y < selH / 2; y++) {
        int my = selH - 1 - y;
        for (int x = 0; x < selW; x++) {
            uint16_t tmp = selBuf[y * selW + x];
            selBuf[y * selW + x] = selBuf[my * selW + x];
            selBuf[my * selW + x] = tmp;
            if (selMask) {
                bool a = selMaskGet(x, y), b = selMaskGet(x, my);
                int bitA = y * selW + x, bitB = my * selW + x;
                if (a) selMask[bitB >> 3] |= (1 << (bitB & 7)); else selMask[bitB >> 3] &= ~(1 << (bitB & 7));
                if (b) selMask[bitA >> 3] |= (1 << (bitA & 7)); else selMask[bitA >> 3] &= ~(1 << (bitA & 7));
            }
        }
    }
    setStatus("Flipped V");
}



void selRotate90() {
    if (!selBuf || selW <= 0 || selH <= 0) return;

    // Rotate selection 90° clockwise (CW). This keeps top-left anchored.
    int newW = selH;
    int newH = selW;

    size_t pixBytes = (size_t)newW * (size_t)newH * sizeof(uint16_t);
    uint16_t *newBuf = (uint16_t *)malloc(pixBytes);
    if (!newBuf) { setStatus("No mem rot"); return; }

    uint8_t *newMask = nullptr;
    if (selMask) {
        int maskBytes = (newW * newH + 7) / 8;
        newMask = (uint8_t *)calloc(maskBytes, 1);
        if (!newMask) { free(newBuf); setStatus("No mem rot"); return; }
    }

    for (int y = 0; y < selH; y++) {
        for (int x = 0; x < selW; x++) {
            int nx = (selH - 1 - y);
            int ny = x;
            newBuf[ny * newW + nx] = selBuf[y * selW + x];
            if (selMask && selMaskGet(x, y)) {
                selMaskSet(newMask, newW, nx, ny);
            }
        }
    }

    free(selBuf);
    selBuf = newBuf;
    if (selMask) {
        free(selMask);
        selMask = newMask;
    }

    selW = newW;
    selH = newH;
    selX2 = selX1 + selW - 1;
    selY2 = selY1 + selH - 1;

    setStatus("Rot 90");
}

// v24: Magic wand — flood-fill to build a selection
void wandSelect(int x, int y) {
    if (x < 0 || x >= CANVAS_W || y < 0 || y >= CANVAS_H) return;

    // Free any existing selection buffers before creating a new wand selection.
    if (selBuf) { free(selBuf); selBuf = nullptr; }
    if (selMask) { free(selMask); selMask = nullptr; }
    lassoPtCount = 0;
    uint16_t target = canvasGet(x, y);
    int maskBytes = (CANVAS_W * CANVAS_H + 7) / 8;
    uint8_t *vis = (uint8_t *)calloc(maskBytes, 1);
    if (!vis) { setStatus("No mem for wand"); return; }

    struct Span { int16_t x1, x2, row, dy; };
    static Span wq[800];
    int head = 0, tail = 0;
    #define WPU(a,b,r,d) { wq[tail]={int16_t(a),int16_t(b),int16_t(r),int16_t(d)}; tail=(tail+1)%800; }
    #define WPO(s) { s=wq[head]; head=(head+1)%800; }
    #define WEM (head==tail)
    #define VS(px,py) { int _b=(py)*CANVAS_W+(px); vis[_b>>3]|=(1<<(_b&7)); }
    #define VG(px,py) ((vis[((py)*CANVAS_W+(px))>>3]>>(((py)*CANVAS_W+(px))&7))&1)

    int lx=x, rx=x;
    while(lx>0 && colorMatch(canvasGet(lx-1,y),target) && !VG(lx-1,y)) lx--;
    while(rx<CANVAS_W-1 && colorMatch(canvasGet(rx+1,y),target) && !VG(rx+1,y)) rx++;
    for(int i=lx;i<=rx;i++) VS(i,y);
    if(y>0) WPU(lx,rx,y-1,-1) if(y<CANVAS_H-1) WPU(lx,rx,y+1,+1)
    int minX=lx,maxX=rx,minY=y,maxY=y;

    while(!WEM) {
        Span s; WPO(s)
        int i=s.x1;
        while(i<=s.x2) {
            if(!colorMatch(canvasGet(i,s.row),target)||VG(i,s.row)){i++;continue;}
            int sL=i;
            while(i<=s.x2 && colorMatch(canvasGet(i,s.row),target) && !VG(i,s.row)){VS(i,s.row);i++;}
            int sR=i-1, xl=sL, xr=sR;
            while(xl>0 && colorMatch(canvasGet(xl-1,s.row),target) && !VG(xl-1,s.row)){xl--;VS(xl,s.row);}
            while(xr<CANVAS_W-1 && colorMatch(canvasGet(xr+1,s.row),target) && !VG(xr+1,s.row)){xr++;VS(xr,s.row);}
            if(xl<minX)minX=xl; if(xr>maxX)maxX=xr;
            if(s.row<minY)minY=s.row; if(s.row>maxY)maxY=s.row;
            int nr=s.row+s.dy; if(nr>=0&&nr<CANVAS_H) WPU(xl,xr,nr,s.dy)
            int pr=s.row-s.dy; if(pr>=0&&pr<CANVAS_H&&(xl<s.x1||xr>s.x2)) WPU(xl,xr,pr,-s.dy)
        }
    }
    #undef WPU
    #undef WPO
    #undef WEM

    selX1=minX; selY1=minY; selX2=maxX; selY2=maxY;
    selW=selX2-selX1+1; selH=selY2-selY1+1;
    if(selW<=0||selH<=0){free(vis);selCancel();return;}

    selBuf=(uint16_t*)malloc(selW*selH*sizeof(uint16_t));
    int smb=(selW*selH+7)/8;
    selMask=(uint8_t*)calloc(smb,1);
    if(!selBuf||!selMask){free(vis);setStatus("No mem wand");selCancel();return;}

    for(int row=0;row<selH;row++){
        for(int col=0;col<selW;col++){
            int cx2=selX1+col, cy2=selY1+row;
            if(VG(cx2,cy2)){
                selBuf[row*selW+col]=canvas[cy2*CANVAS_W+cx2];
                int bit=row*selW+col; selMask[bit>>3]|=(1<<(bit&7));
                if(selCutMode) canvas[cy2*CANVAS_W+cx2]=C_WHITE;
            } else {
                selBuf[row*selW+col]=C_WHITE;
            }
        }
    }
    free(vis);
    #undef VS
    #undef VG
    selPhase=SEL_PLACE;
    pushCanvas();
    selDrawOutline();
    setStatus(selCutMode?"Wand cut: tap dest/keep":"Wand copy: tap dest/keep");
}



// v24: Native .CYD project format save
// Header: "CYD1" (4) + width:u16 + height:u16 + frameCount:u8 + fps:u8
//         + frameDelay[MAX_FRAMES]:u16 (16 bytes) + frameSizes[MAX_FRAMES]:u32 (32 bytes)
// Then concatenated RLE blobs
void saveCYD() {
    if (!sdOK) return;
    // Compress live frame
    animCompressAndStore(animCurFrame);

    char path[20]; int n = 0;
    for (; n < 1000; n++) {
        snprintf(path, 20, "/PRJ%03d.CYD", n);
        if (!SD.exists(path)) break;
    }
    File f = SD.open(path, FILE_WRITE);
    if (!f) { setStatus("Save CYD fail"); return; }

    // Header
    f.write((uint8_t*)"CYD1", 4);
    uint16_t w = CANVAS_W, h = CANVAS_H;
    f.write((uint8_t*)&w, 2);
    f.write((uint8_t*)&h, 2);
    uint8_t fc = animFrameCount, fps = animFPS;
    f.write(&fc, 1);
    f.write(&fps, 1);
    // Per-frame delays
    for (int i = 0; i < MAX_FRAMES; i++) {
        f.write((uint8_t*)&animFrameDelay[i], 2);
    }
    // Per-frame RLE sizes
    uint32_t sizes[MAX_FRAMES];
    for (int i = 0; i < MAX_FRAMES; i++) {
        sizes[i] = (i < animFrameCount && animStore[i].data) ? animStore[i].size : 0;
    }
    f.write((uint8_t*)sizes, sizeof(sizes));

    // RLE data
    for (int i = 0; i < animFrameCount; i++) {
        if (animStore[i].data && animStore[i].size > 0) {
            f.write(animStore[i].data, animStore[i].size);
        }
    }
    f.close();

    // Restore live frame
    animLoadFromStore(animCurFrame);
    if (animStore[animCurFrame].data) { free(animStore[animCurFrame].data); animStore[animCurFrame].data = nullptr; animStore[animCurFrame].size = 0; }

    countFiles(); updateStatusCounts();
    setStatus("CYD saved OK");
}

// v24: Load a .CYD project file
void loadCYD(int idx) {
    if (!sdOK || idx < 0 || idx >= galleryCount) return;
    char path[20];
    snprintf(path, 20, "/%s", galleryFiles[idx]);
    File f = SD.open(path);
    if (!f) { setStatus("Can't open CYD"); return; }

    // Read header
    uint8_t hdr[58];
    if (f.read(hdr, 58) != 58 || hdr[0]!='C' || hdr[1]!='Y' || hdr[2]!='D' || hdr[3]!='1') {
        f.close(); setStatus("Bad CYD file"); return;
    }
    uint16_t w = hdr[4] | (hdr[5]<<8);
    uint16_t h = hdr[6] | (hdr[7]<<8);
    if (w != CANVAS_W || h != CANVAS_H) {
        f.close(); setStatus("Wrong CYD size"); return;
    }
    uint8_t fc = hdr[8], fps = hdr[9];
    if (fc < 1 || fc > MAX_FRAMES) fc = 1;

    // Per-frame delays
    for (int i = 0; i < MAX_FRAMES; i++) {
        animFrameDelay[i] = hdr[10 + i*2] | (hdr[11 + i*2]<<8);
    }
    // Per-frame RLE sizes
    uint32_t sizes[MAX_FRAMES];
    for (int i = 0; i < MAX_FRAMES; i++) {
        int off = 26 + i*4;
        sizes[i] = hdr[off] | (hdr[off+1]<<8) | (hdr[off+2]<<16) | (hdr[off+3]<<24);
    }

    // Clear current animation
    for (int i = 0; i < MAX_FRAMES; i++) {
        if (animStore[i].data) { free(animStore[i].data); animStore[i].data = nullptr; animStore[i].size = 0; }
    }
    undoClearAll(); redoClearAll();

    animFrameCount = 0;
    animFPS = fps;
    // Read RLE blobs
    for (int i = 0; i < fc; i++) {
        if (sizes[i] == 0 || sizes[i] > ANIM_MAX_RLE_BYTES) break;
        uint8_t *buf = (uint8_t *)malloc(sizes[i]);
        if (!buf) break;
        if (f.read(buf, sizes[i]) != (int)sizes[i]) { free(buf); break; }
        animStore[i].data = buf;
        animStore[i].size = sizes[i];
        animFrameCount++;
    }
    f.close();

    if (animFrameCount == 0) {
        clearCanvas(C_WHITE);
        animFrameCount = 1;
        animCurFrame = 0;
        setStatus("CYD empty?");
        return;
    }
    // Load frame 0 as live
    animLoadFromStore(0);
    if (animStore[0].data) { free(animStore[0].data); animStore[0].data = nullptr; animStore[0].size = 0; }
    animCurFrame = 0;
    animStripScroll = 0;
    setStatus("CYD loaded OK");
}

// v24: Scan for .CYD project files
void scanCYDs() {
    galleryCount = 0;
    if (!sdOK) return;
    File root = SD.open("/");
    while (galleryCount < 128) {
        File f = root.openNextFile();
        if (!f) break;
        if (!f.isDirectory()) {
            const char *nm = f.name();
            int len = strlen(nm);
            if (len > 4 && strcasecmp(nm + len - 4, ".cyd") == 0) {
                strncpy(galleryFiles[galleryCount], nm, 15);
                galleryFiles[galleryCount][15] = 0;
                galleryCount++;
            }
        }
        f.close();
    }
    root.close();
}

// v24: Duplicate current frame (insert copy after current)
void animDuplicateFrame() {
    if (animFrameCount >= MAX_FRAMES) {
        setStatus("Max frames!"); return;
    }
    animAddFrame();  // already duplicates current frame
    setStatus("Frame duplicated");
}

// ─────────────────────────────────────────────────────────────────────────────
uint16_t rgb888to565(uint8_t r, uint8_t g, uint8_t b) {
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
void rgb565to888(uint16_t c, uint8_t &r, uint8_t &g, uint8_t &b) {
    r = (c >> 8) & 0xF8;
    g = (c >> 3) & 0xFC;
    b = (c << 3) & 0xF8;
}

bool rectHit(int tx, int ty, int x, int y, int w, int h) {
    return tx >= x && tx < x + w && ty >= y && ty < y + h;
}

void drawButtonRect(int x, int y, int w, int h,
                    uint16_t bg, uint16_t fg, const char *label) {
    tft.fillRect(x, y, w, h, bg);
    tft.drawRect(x, y, w, h, fg);
    tft.setTextColor(fg, bg);
    tft.setTextSize(1);
    int tw = strlen(label) * 6;
    tft.setCursor(x + (w - tw) / 2, y + (h - 8) / 2);
    tft.print(label);
}

// Toggle button: active → accentBg/black, inactive → dim bg/gray
void drawToggleBtn(int x, int y, int w, int h,
                   bool active, uint16_t accentBg, const char *label) {
    uint16_t bg = active ? accentBg : C_BTN_BG;
    uint16_t fg = active ? C_BLACK  : C_DKGRAY;
    drawButtonRect(x, y, w, h, bg, fg, label);
}

// Enabled/disabled button: enabled → normal bg/white, disabled → dim bg/gray
void drawEnableBtn(int x, int y, int w, int h,
                   bool enabled, const char *label) {
    uint16_t bg = enabled ? C_BTN_BG    : C_BTN_BG_DK;
    uint16_t fg = enabled ? C_WHITE     : C_DKGRAY;
    drawButtonRect(x, y, w, h, bg, fg, label);
}

void drawSwatchStrip(int x, const uint16_t *colors, int count) {
    int sh = CANVAS_H / count;
    for (int i = 0; i < count; i++) {
        if (colors[i] == CIVPS_TRANS) {
            // Checkerboard for transparent
            for (int dy = 0; dy < sh; dy++)
                for (int dx = 0; dx < 16; dx++)
                    tft.drawPixel(x + dx, i * sh + dy, ((dx ^ dy) & 2) ? 0xCE79 : 0x8410);
        } else {
            tft.fillRect(x, i * sh, 16, sh, colors[i]);
        }
        tft.drawRect(x, i * sh, 16, sh, C_DKGRAY);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Main screen draw
// ─────────────────────────────────────────────────────────────────────────────

void drawMainScreen() {
    tft.fillScreen(C_DKGRAY);
    drawLeftStrip();
    drawRightStrip();
    drawStatusBar();
    pushCanvas();
    drawBottomBar();
    currentScreen = SCR_MAIN;
}

// ── Status bar (top gap, y=0..19) ───────────────────────────────────────────

void drawStatusBar() {
    tft.fillRect(CANVAS_X, STATUS_Y, CANVAS_W, STATUS_H, C_DKGRAY);
    tft.setTextSize(1);
    tft.setCursor(CANVAS_X + 2, STATUS_Y + 6);
    if (statusMsg[0]) {
        tft.setTextColor(C_GREEN, C_DKGRAY);
        tft.print(statusMsg);
    } else {
        tft.setTextColor(C_GRAY, C_DKGRAY);
        tft.printf("I:%d C:%d U:%d %dKB",
                   imgCount, cydCount, undoCount, (int)(ESP.getFreeHeap() / 1024));
    }
}

void setStatus(const char *msg) {
    strncpy(statusMsg, msg, 31);
    statusMsg[31] = '\0';
    statusExpiry = millis() + 2000;
    if (currentScreen == SCR_MAIN) drawStatusBar();
}

void updateStatusCounts() {
    imgCount = 0;
    cydCount = 0;
    if (!sdOK) return;
    File root = SD.open("/");
    while (true) {
        File f = root.openNextFile();
        if (!f) break;
        if (!f.isDirectory()) {
            const char *nm = f.name();
            int len = strlen(nm);
            if (len > 4 && strcasecmp(nm + len - 4, ".bmp") == 0) {
                bool isAFrame = (len == 13 && strncasecmp(nm, "ANM", 3) == 0 && nm[6] == '_');
                if (!isAFrame) imgCount++;
            }
        }
        f.close();
    }
    root.close();
}

// ── Side colour strips & mirror buttons ─────────────────────────────────────

void drawLeftStrip() {
    drawSwatchStrip(0, PRESET_COLORS, NUM_PRESETS);
}

void drawRightStrip() {
    drawSwatchStrip(224, customColors, 12);
}

void drawCanvas() {
    pushCanvas();
}

// ── Tab-based bottom bar ────────────────────────────────────────────────────
// Row 1 (tabs — always visible): [TOOL] [OPS] [OPTS] ... [ANIM]
// Rows 2-3 change based on active tab.
//
// TOOL tab:  Row2: [PEN] [ToolSelect] [PriColor→picker] [SecColor→swap]
//            Row3: [B-] [B#] [B+] [PAT]
// OPS tab:   Row2: [UN] [RE] [Z+] [Z-] [FH] [FV] [R90]
//            Row3: [SV] [LD] [NEW] [CLR] [◀] [▶] [▲] [▼]
// OPTS tab:  Row2: [STB] [MX] [MY] [GRD] [LIN/RAD]
//            Row3: [OS] [TOL] [CON] [X/C] [FIL]

uint8_t activeTab = 0;  // 0=Tool, 1=Ops, 2=Opts

// Helper: draw colour swatch button (checkerboard when transparent)
static void drawColorSwatchBtn(int x, int y, int w, uint16_t c) {
    tft.fillRect(x, y, w, ROW_H, C_BTN_BG);
    int pad = 3;
    int sx = x + pad, sy = y + pad;
    int sw = w - pad * 2, sh = ROW_H - pad * 2;
    if (sw < 1) sw = 1; if (sh < 1) sh = 1;
    if (c == CIVPS_TRANS) {
        for (int dy = 0; dy < sh; dy++)
            for (int dx = 0; dx < sw; dx++)
                tft.drawPixel(sx + dx, sy + dy, ((dx ^ dy) & 2) ? 0xCE79 : 0x8410);
    } else {
        tft.fillRect(sx, sy, sw, sh, c);
    }
    tft.drawRect(sx, sy, sw, sh, C_WHITE);
    tft.drawRect(x, y, w, ROW_H, C_DKGRAY);
}

// Helper: short tool label
static void toolShortLabel(char out[4]) {
    const char *tn = activeToolName();
    if (!tn || !tn[0]) { strcpy(out, "TL"); return; }
    out[0] = tn[0]; out[1] = tn[1] ? tn[1] : ' '; out[2] = tn[2] ? tn[2] : ' '; out[3] = 0;
}

// ── Row 1: Tab bar (always visible) ─────────────────────────────────────────
static void drawTabRow(int ry) {
    int tw = 48;  // tab button width
    uint16_t tbg0 = (activeTab == 0) ? C_CYAN    : C_BTN_BG;
    uint16_t tfg0 = (activeTab == 0) ? C_BLACK   : C_WHITE;
    uint16_t tbg1 = (activeTab == 1) ? C_ORANGE  : C_BTN_BG;
    uint16_t tfg1 = (activeTab == 1) ? C_BLACK   : C_WHITE;
    uint16_t tbg2 = (activeTab == 2) ? C_LIME    : C_BTN_BG;
    uint16_t tfg2 = (activeTab == 2) ? C_BLACK   : C_WHITE;

    drawButtonRect(0,    ry, tw, ROW_H, tbg0, tfg0, "TOOL");
    drawButtonRect(tw,   ry, tw, ROW_H, tbg1, tfg1, "OPS");
    drawButtonRect(tw*2, ry, tw, ROW_H, tbg2, tfg2, "OPTS");

    // Animation button
    char albl[6];
    snprintf(albl, sizeof(albl), "A:%d", animFrameCount);
    drawButtonRect(tw*3, ry, tw, ROW_H, C_BTN_BG, C_LIME, albl);

    // PPP Hub button (far right) — replaces old PET-only button
    drawButtonRect(tw*4, ry, tw, ROW_H, 0x780F, C_WHITE, "HUB");
}

// ── TOOL tab rows ────────────────────────────────────────────────────────────
static void drawToolRow2(int ry) {
    int w = SCREEN_W / 4;  // 60px each, 4 buttons
    drawButtonRect(0,   ry, w, ROW_H, C_BTN_BG, C_CYAN, "PEN");
    char tl[4]; toolShortLabel(tl);
    drawButtonRect(w,   ry, w, ROW_H, C_ORANGE, C_BLACK, tl);
    drawColorSwatchBtn(w*2, ry, w, activeColor);
    drawColorSwatchBtn(w*3, ry, w, secondColor);
}
static void drawToolRow3(int ry) {
    int w = SCREEN_W / 4;
    drawButtonRect(0, ry, w, ROW_H, C_BTN_BG, C_WHITE, "-");
    char bs[6]; snprintf(bs, sizeof(bs), "B:%d", brushSize);
    drawButtonRect(w, ry, w, ROW_H, C_BTN_BG_DK, C_CYAN, bs);
    drawButtonRect(w*2, ry, w, ROW_H, C_BTN_BG, C_WHITE, "+");
    const char *patLbl[] = { "SOL", "CHK", "DOT", "H--", "V||", "DIA" };
    drawToggleBtn(w*3, ry, w, ROW_H, patternMode > 0, C_LIME, patLbl[patternMode]);
}

// ── OPS tab rows ─────────────────────────────────────────────────────────────
static void drawOpsRow2(int ry) {
    // 7 buttons — some narrower to fit: split evenly
    int n = 7;
    int w = SCREEN_W / n;  // ~34px each
    int rem = SCREEN_W - w * n;  // leftover pixels go to last button
    drawEnableBtn(0*w, ry, w, ROW_H, undoCount > 0, "UN");
    drawEnableBtn(1*w, ry, w, ROW_H, redoCount > 0, "RE");

    uint16_t ziBg = zoomPending ? C_YELLOW : (zoomLevel > 0 ? C_CYAN : C_BTN_BG);
    uint16_t ziFg = (zoomPending || zoomLevel > 0) ? C_BLACK : C_WHITE;
    char zlbl[5];
    if (zoomLevel == 0) strcpy(zlbl, "Z+");
    else snprintf(zlbl, sizeof(zlbl), "%dX", 1 << zoomLevel);
    drawButtonRect(2*w, ry, w, ROW_H, ziBg, ziFg, zlbl);

    drawToggleBtn(3*w, ry, w, ROW_H, zoomLevel > 0, C_ORANGE, "Z-");

    bool selActive = selBuf && (selPhase == SEL_PLACE || selPhase == SEL_LASSO_PLACE);
    drawEnableBtn(4*w, ry, w, ROW_H, selActive || true, "FH");
    drawEnableBtn(5*w, ry, w, ROW_H, selActive || true, "FV");
    drawEnableBtn(6*w, ry, w + rem, ROW_H, selActive || true, "R90");
}
    static void drawOpsRow3(int ry) {
        // 9 buttons: SV LD NEW CLR < > ^ v WTY
        int n = 9;
        int w = SCREEN_W / n;           // 26px for 8 buttons
        int lastW = SCREEN_W - w * 8;  // last button takes remaining pixels
        drawButtonRect(0*w, ry, w, ROW_H, C_BTN_BG, C_WHITE,  "SV");
        drawButtonRect(1*w, ry, w, ROW_H, C_BTN_BG, C_WHITE,  "LD");
        drawButtonRect(2*w, ry, w, ROW_H, C_BTN_BG, C_ORANGE, "NW");
        drawButtonRect(3*w, ry, w, ROW_H, C_BTN_BG, C_RED,    "CL");
        bool canPan = (zoomLevel > 0);
        drawEnableBtn(4*w, ry, w, ROW_H, canPan, "<");
        drawEnableBtn(5*w, ry, w, ROW_H, canPan, ">");
        drawEnableBtn(6*w, ry, w, ROW_H, canPan, "^");
        drawEnableBtn(7*w, ry, w, ROW_H, canPan, "v");
        wtpDrawButton(8*w, ry, lastW);  // WTP send button (colour shows state)
    }

// ── OPTS tab rows ────────────────────────────────────────────────────────────
static void drawOptsRow2(int ry) {
    int n = 5;
    int w = SCREEN_W / n;  // 48px each
    char slbl[4]; snprintf(slbl, sizeof(slbl), "S%d", stabilizerLevel);
    drawToggleBtn(0*w, ry, w, ROW_H, stabilizerLevel > 0, C_CYAN, slbl);
    drawToggleBtn(1*w, ry, w, ROW_H, mirrorX, C_CYAN, "MX");
    drawToggleBtn(2*w, ry, w, ROW_H, mirrorY, C_MAGENTA, "MY");
    drawToggleBtn(3*w, ry, w, ROW_H, gridOverlay, C_LIME, "GRD");
    if (activeTool == TOOL_GRADIENT) {
        drawToggleBtn(4*w, ry, w, ROW_H, gradientRadial, C_ORANGE,
                      gradientRadial ? "RAD" : "LIN");
    } else {
        drawEnableBtn(4*w, ry, w, ROW_H, false, "LIN");
    }
}
static void drawOptsRow3(int ry) {
    int n = 5;
    int w = SCREEN_W / n;
    drawToggleBtn(0*w, ry, w, ROW_H, onionSkin, C_MAGENTA, "OS");
    char tolbl[5]; snprintf(tolbl, sizeof(tolbl), "T%u", (unsigned)fillTolerance);
    drawToggleBtn(1*w, ry, w, ROW_H, fillTolerance > 0, C_YELLOW, tolbl);
    drawToggleBtn(2*w, ry, w, ROW_H, constrainMode, C_YELLOW, "CON");
    drawButtonRect(3*w, ry, w, ROW_H,
                   selCutMode ? C_CUT_BG : C_COPY_BG, C_WHITE,
                   selCutMode ? "CUT" : "CPY");
    bool hasFill = (activeTool == TOOL_RECT || activeTool == TOOL_ELLIPSE || activeTool == TOOL_POLYGON);
    if (hasFill) {
        drawToggleBtn(4*w, ry, w, ROW_H, shapeFillEnabled, C_CYAN,
                      shapeFillEnabled ? "FIL" : "NOF");
    } else {
        drawEnableBtn(4*w, ry, w, ROW_H, false, "FIL");
    }
}

// ── Pan helper ──────────────────────────────────────────────────────────────
void panCanvas(int dx, int dy) {
    if (zoomLevel <= 0) return;
    int step = (zoomVW <= 16) ? 1 : max(1, zoomVW / 4);
    zoomVX = constrain(zoomVX + dx * step, 0, CANVAS_W - zoomVW);
    zoomVY = constrain(zoomVY + dy * step, 0, CANVAS_H - zoomVH);
    pushCanvas();
    drawBottomBar();
}

// ── Canvas flip/rotate (whole canvas, not selection) ────────────────────────
void canvasFlipH() {
    undoPush();
    for (int y = 0; y < CANVAS_H; y++)
        for (int x = 0; x < CANVAS_W / 2; x++) {
            int mx = CANVAS_W - 1 - x;
            uint16_t t = canvasGet(x, y);
            canvasSet(x, y, canvasGet(mx, y));
            canvasSet(mx, y, t);
        }
    pushCanvas();
}
void canvasFlipV() {
    undoPush();
    for (int y = 0; y < CANVAS_H / 2; y++)
        for (int x = 0; x < CANVAS_W; x++) {
            int my = CANVAS_H - 1 - y;
            uint16_t t = canvasGet(x, y);
            canvasSet(x, y, canvasGet(x, my));
            canvasSet(x, my, t);
        }
    pushCanvas();
}
void canvasRotate90() {
    undoPush();
    // In-place 90° CW rotation for square canvas: transpose then reverse each row
    // Step 1: Transpose (swap across diagonal)
    for (int y = 0; y < CANVAS_H; y++)
        for (int x = y + 1; x < CANVAS_W; x++) {
            uint16_t t = canvasGet(x, y);
            canvasSet(x, y, canvasGet(y, x));
            canvasSet(y, x, t);
        }
    // Step 2: Reverse each row
    for (int y = 0; y < CANVAS_H; y++)
        for (int x = 0; x < CANVAS_W / 2; x++) {
            int mx = CANVAS_W - 1 - x;
            uint16_t t = canvasGet(x, y);
            canvasSet(x, y, canvasGet(mx, y));
            canvasSet(mx, y, t);
        }
    pushCanvas();
}

// ── Master drawBottomBar ────────────────────────────────────────────────────
void drawBottomBar() {
    tft.fillRect(0, BOTTOM_Y, SCREEN_W, ROW_H * 3 + 10, C_BAR_BG);
    drawTabRow(BOTTOM_Y);
    int r2y = BOTTOM_Y + ROW_H;
    int r3y = BOTTOM_Y + ROW_H * 2;
    switch (activeTab) {
        case 0: drawToolRow2(r2y); drawToolRow3(r3y); break;
        case 1: drawOpsRow2(r2y);  drawOpsRow3(r3y);  break;
        case 2: drawOptsRow2(r2y); drawOptsRow3(r3y); break;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Tool application
// ─────────────────────────────────────────────────────────────────────────────

// stampBrushAt — write pixels into canvas[] for one brush circle (or one spray
// burst) at (cx,cy). Does NOT push to the TFT; caller handles that.
// Returns the axis-aligned bounding box that was dirtied via out-params so the
// caller can do a single tight push rather than one per stamp.
void stampBrushAt(int cx, int cy, uint16_t color,
                  int &dirtyX1, int &dirtyY1, int &dirtyX2, int &dirtyY2) {
    if (activeTool == TOOL_SPRAY) {
        int r = brushSize * 4;
        int dots = brushSize * 5;
        for (int i = 0; i < dots; i++) {
            int dx = random(-r, r + 1);
            int dy = random(-r, r + 1);
            if (dx * dx + dy * dy <= r * r) {
                int nx = cx + dx, ny = cy + dy;
                if (nx >= 0 && nx < CANVAS_W && ny >= 0 && ny < CANVAS_H) {
                    if (patternCheck(nx, ny)) canvasSet(nx, ny, color);
                }
            }
        }
        dirtyX1 = max(0, cx - r);
        dirtyY1 = max(0, cy - r);
        dirtyX2 = min(CANVAS_W - 1, cx + r);
        dirtyY2 = min(CANVAS_H - 1, cy + r);
    } else {
        // Pen / Eraser — filled circle
        int r = max(0, (int)brushSize - 1);
        for (int dy = -r; dy <= r; dy++) {
            for (int dx = -r; dx <= r; dx++) {
                if (dx * dx + dy * dy <= r * r) {
                    int nx = cx + dx, ny = cy + dy;
                    if (nx >= 0 && nx < CANVAS_W && ny >= 0 && ny < CANVAS_H) {
                        if (patternCheck(nx, ny)) canvasSet(nx, ny, color);
                    }
                }
            }
        }
        dirtyX1 = max(0, cx - r);
        dirtyY1 = max(0, cy - r);
        dirtyX2 = min(CANVAS_W - 1, cx + r);
        dirtyY2 = min(CANVAS_H - 1, cy + r);
    }
}

// ── Mirror helper ──────────────────────────────────────────────────────────
// Stamp the brush at (cx,cy) PLUS any mirror copies demanded by mirrorX/mirrorY.
// Expands the caller's dirty rect for a single TFT push.
void stampMirrored(int cx, int cy, uint16_t color,
                   int &dX1, int &dY1, int &dX2, int &dY2) {
    int mx = CANVAS_W - 1 - cx;   // mirror x
    int my = CANVAS_H - 1 - cy;   // mirror y

    // Helper lambda-ish macro: stamp and expand dirty rect
    #define STAMP_AND_EXPAND(X,Y) { \
        int bx1,by1,bx2,by2; \
        stampBrushAt((X),(Y),color,bx1,by1,bx2,by2); \
        if(bx1<dX1)dX1=bx1; if(by1<dY1)dY1=by1; \
        if(bx2>dX2)dX2=bx2; if(by2>dY2)dY2=by2; \
    }

    STAMP_AND_EXPAND(cx, cy)
    if (mirrorX)                    STAMP_AND_EXPAND(mx, cy)
    if (mirrorY)                    STAMP_AND_EXPAND(cx, my)
    if (mirrorX && mirrorY)         STAMP_AND_EXPAND(mx, my)
    #undef STAMP_AND_EXPAND
}

// toolApply — single-point application (used for Fill, and as the first sample
// of a new stroke before we have a previous point to interpolate from).
void toolApply(int cx, int cy) {
    if (cx < 0 || cx >= CANVAS_W || cy < 0 || cy >= CANVAS_H) return;

    if (activeTool == TOOL_FILL) {
        floodFill(cx, cy, activeColor);
        pushCanvas();
        return;
    }

    uint16_t drawColor = (activeTool == TOOL_ERASER) ? C_WHITE : activeColor;
    int x1 = CANVAS_W, y1 = CANVAS_H, x2 = 0, y2 = 0;
    stampMirrored(cx, cy, drawColor, x1, y1, x2, y2);

    // Push the combined dirty rectangle
    if (x2 >= x1 && y2 >= y1) {
        if ((zoomLevel > 0)) {
            pushCanvasZoomed();
        } else {
            int pw = x2 - x1 + 1;
            tft.startWrite();
            for (int row = y1; row <= y2; row++) {
                tft.setAddrWindow(CANVAS_X + x1, CANVAS_Y + row, pw, 1);
                tft.pushPixels(&canvas[row * CANVAS_W + x1], pw);
            }
            tft.endWrite();
        }
    }
}

// toolApplyLine — Bresenham walk from (x0,y0) to (x1,y1), stamping the brush
// at every step, then pushes the entire bounding box in one TFT transaction.
// This is what makes strokes look continuous when the touch controller gives
// us spaced-out samples.
void toolApplyLine(int x0, int y0, int x1, int y1) {
    uint16_t drawColor = (activeTool == TOOL_ERASER) ? C_WHITE : activeColor;

    // Bounding box of everything dirtied — start maximally inverted
    int dX1 = CANVAS_W, dY1 = CANVAS_H, dX2 = 0, dY2 = 0;

    // Helper: Bresenham walk from (ax0,ay0) to (ax1,ay1), stamping brush,
    // expanding the shared dirty rect.
    auto walkLine = [&](int ax0, int ay0, int ax1, int ay1) {
        int dx  =  abs(ax1 - ax0), sx = (ax0 < ax1) ? 1 : -1;
        int dy  = -abs(ay1 - ay0), sy = (ay0 < ay1) ? 1 : -1;
        int err = dx + dy;
        int cx  = ax0, cy = ay0;
        while (true) {
            int scx = constrain(cx, 0, CANVAS_W - 1);
            int scy = constrain(cy, 0, CANVAS_H - 1);
            int bx1, by1, bx2, by2;
            stampBrushAt(scx, scy, drawColor, bx1, by1, bx2, by2);
            if (bx1 < dX1) dX1 = bx1;
            if (by1 < dY1) dY1 = by1;
            if (bx2 > dX2) dX2 = bx2;
            if (by2 > dY2) dY2 = by2;
            if (cx == ax1 && cy == ay1) break;
            int e2 = 2 * err;
            if (e2 >= dy) { err += dy; cx += sx; }
            if (e2 <= dx) { err += dx; cy += sy; }
        }
    };

    walkLine(x0, y0, x1, y1);
    if (mirrorX) walkLine(CANVAS_W-1-x0, y0, CANVAS_W-1-x1, y1);
    if (mirrorY) walkLine(x0, CANVAS_H-1-y0, x1, CANVAS_H-1-y1);
    if (mirrorX && mirrorY) walkLine(CANVAS_W-1-x0, CANVAS_H-1-y0, CANVAS_W-1-x1, CANVAS_H-1-y1);

    // Single TFT push covering the whole stroke segment
    if (dX2 >= dX1 && dY2 >= dY1) {
        if ((zoomLevel > 0)) {
            pushCanvasZoomed();
        } else {
            int pw = dX2 - dX1 + 1;
            tft.startWrite();
            for (int row = dY1; row <= dY2; row++) {
                tft.setAddrWindow(CANVAS_X + dX1, CANVAS_Y + row, pw, 1);
                tft.pushPixels(&canvas[row * CANVAS_W + dX1], pw);
            }
            tft.endWrite();
        }
    }
}

void spray(int cx, int cy) {
    // Legacy stub — stampBrushAt handles spray logic now; kept for any
    // direct callers that may be added in future.
    int r = brushSize * 4;
    int dots = brushSize * 5;
    for (int i = 0; i < dots; i++) {
        int dx = random(-r, r + 1);
        int dy = random(-r, r + 1);
        if (dx * dx + dy * dy <= r * r) {
            int nx = cx + dx, ny = cy + dy;
            if (nx >= 0 && nx < CANVAS_W && ny >= 0 && ny < CANVAS_H) {
                canvasSet(nx, ny, activeColor);
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// pushRegion — push a rectangle of canvas pixels to the TFT.
// Clamps to canvas bounds automatically.
// ─────────────────────────────────────────────────────────────────────────────
void pushRegion(int x1, int y1, int x2, int y2) {
    if ((zoomLevel > 0)) { pushCanvasZoomed(); return; }  // in zoom mode, just repaint whole viewport
    x1 = constrain(x1, 0, CANVAS_W - 1);
    y1 = constrain(y1, 0, CANVAS_H - 1);
    x2 = constrain(x2, 0, CANVAS_W - 1);
    y2 = constrain(y2, 0, CANVAS_H - 1);
    if (x2 < x1 || y2 < y1) return;
    int pw = x2 - x1 + 1;
    tft.startWrite();
    for (int row = y1; row <= y2; row++) {
        tft.setAddrWindow(CANVAS_X + x1, CANVAS_Y + row, pw, 1);
        tft.pushPixels(&canvas[row * CANVAS_W + x1], pw);
    }
    tft.endWrite();
}

// ─────────────────────────────────────────────────────────────────────────────
// Shape drawing — all write into canvas[] only; caller must pushCanvas/pushRegion
// ─────────────────────────────────────────────────────────────────────────────

// Bresenham line into canvas (reuses the same algorithm as toolApplyLine but
// without brush stamping — just single pixels for clean shape outlines)
void canvasLine(int x0, int y0, int x1, int y1, uint16_t color) {
    int dx =  abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (true) {
        if (x0 >= 0 && x0 < CANVAS_W && y0 >= 0 && y0 < CANVAS_H)
            canvasSet(x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

// Line tool — draws with brush thickness (stamps circles along a Bresenham line)
void drawShapeLine(int x0, int y0, int x1, int y1, uint16_t color) {
    // For brush size 1, use pixel-perfect line; otherwise stamp circles
    if (brushSize <= 1) {
        canvasLine(x0, y0, x1, y1, color);
    } else {
        // Reuse toolApplyLine machinery: temporarily we just call it directly
        // since the active color and brush are already set
        toolApplyLine(x0, y0, x1, y1);
    }
}

// Rectangle outline — thickness = brushSize (draws inset filled bands)
void drawShapeRect(int x0, int y0, int x1, int y1, uint16_t color) {
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    int t = max(1, (int)brushSize - 1);  // border thickness in pixels
    for (int i = 0; i < t; i++) {
        int lx0 = x0 + i, ly0 = y0 + i, lx1 = x1 - i, ly1 = y1 - i;
        if (lx0 > lx1 || ly0 > ly1) break;
        canvasLine(lx0, ly0, lx1, ly0, color);  // top
        canvasLine(lx0, ly1, lx1, ly1, color);  // bottom
        canvasLine(lx0, ly0, lx0, ly1, color);  // left
        canvasLine(lx1, ly0, lx1, ly1, color);  // right
    }
}

// Midpoint ellipse algorithm — single outline ring, no lambdas
void drawEllipseRing(int cx, int cy, int rx, int ry, uint16_t color) {
    if (rx <= 0 || ry <= 0) {
        if (cx >= 0 && cx < CANVAS_W && cy >= 0 && cy < CANVAS_H)
            canvasSet(cx, cy, color);
        return;
    }
    long rx2 = (long)rx * rx, ry2 = (long)ry * ry;
    long twoRx2 = 2 * rx2, twoRy2 = 2 * ry2;
    long p, ex = 0, ey = ry;
    long ppx = 0, ppy = twoRx2 * ey;

    #define EP4(px2,py2) { \
        int _xs[4]={(int)(cx+(px2)),(int)(cx-(px2)),(int)(cx+(px2)),(int)(cx-(px2))}; \
        int _ys[4]={(int)(cy+(py2)),(int)(cy+(py2)),(int)(cy-(py2)),(int)(cy-(py2))}; \
        for(int _i=0;_i<4;_i++) \
            if(_xs[_i]>=0&&_xs[_i]<CANVAS_W&&_ys[_i]>=0&&_ys[_i]<CANVAS_H) \
                canvasSet(_xs[_i],_ys[_i],color); \
    }

    p = (long)ry2 - (long)rx2 * ry + (long)(rx2) / 4;
    while (ppx < ppy) {
        EP4(ex, ey);
        ex++;
        ppx += twoRy2;
        if (p < 0) {
            p += ry2 + ppx;
        } else {
            ey--;
            ppy -= twoRx2;
            p += ry2 + ppx - ppy;
        }
    }
    p = (long)ry2 * (ex + 1) * (ex + 1) + (long)rx2 * (ey - 1) * (ey - 1) - (long)rx2 * ry2;
    while (ey >= 0) {
        EP4(ex, ey);
        ey--;
        ppy -= twoRx2;
        if (p > 0) {
            p += rx2 - ppy;
        } else {
            ex++;
            ppx += twoRy2;
            p += rx2 - ppy + ppx;
        }
    }
    #undef EP4
}

// Ellipse outline — thickness = brushSize
// Uses scanline annulus: fills pixels between outer and inner ellipses — no gaps
void drawShapeEllipse(int cx, int cy, int rx, int ry, uint16_t color) {
    if (brushSize <= 1) {
        drawEllipseRing(cx, cy, rx, ry, color);
        return;
    }
    int t = (int)brushSize;
    int orx = rx, ory = ry;              // outer radii
    int irx = rx - t, iry = ry - t;      // inner radii
    // Scan bounding box of outer ellipse
    int yMin = max(0, cy - ory), yMax = min(CANVAS_H - 1, cy + ory);
    int xMin = max(0, cx - orx), xMax = min(CANVAS_W - 1, cx + orx);
    // Precompute squared radii as floats to avoid overflow
    float orx2 = (float)orx * orx, ory2 = (float)ory * ory;
    float irx2 = (irx > 0) ? (float)irx * irx : 0;
    float iry2 = (iry > 0) ? (float)iry * iry : 0;
    bool hasInner = (irx > 0 && iry > 0);
    for (int py = yMin; py <= yMax; py++) {
        float dy = (float)(py - cy);
        for (int px = xMin; px <= xMax; px++) {
            float dxf = (float)(px - cx);
            // Test: inside outer ellipse?
            float outerTest = (dxf * dxf) / orx2 + (dy * dy) / ory2;
            if (outerTest > 1.0f) continue;
            // Test: outside inner ellipse?
            if (hasInner) {
                float innerTest = (dxf * dxf) / irx2 + (dy * dy) / iry2;
                if (innerTest < 1.0f) continue;  // inside inner = hollow
            }
            canvasSet(px, py, color);
        }
    }
}
// Scanline flood fill — span queue algorithm.
// Processes whole horizontal spans instead of individual pixels, so the queue
// stays tiny (max ~800 spans for a 200x200 canvas) while covering all 40,000
// pixels reliably.  No heap allocation — uses a fixed static circular queue.
void floodFill(int x, int y, uint16_t newColor) {
    if (x < 0 || x >= CANVAS_W || y < 0 || y >= CANVAS_H) return;
    uint16_t oldColor = canvasGet(x, y);
    if (fillTolerance == 0 && oldColor == newColor) return;

    // v24: When using tolerance, need a visited bitmap
    uint8_t *visited = nullptr;
    if (fillTolerance > 0) {
        int maskBytes = (CANVAS_W * CANVAS_H + 7) / 8;
        visited = (uint8_t *)calloc(maskBytes, 1);
        // If alloc fails, fall back to exact mode
    }

    // Each queue entry encodes one horizontal span to process:
    //   x1  — leftmost pixel of span
    //   x2  — rightmost pixel of span
    //   row — the row this span is on
    //   dy  — which neighbour rows to check (+1, -1, or both)
    struct Span { int16_t x1, x2, row, dy; };

    // 800 entries is more than enough for 200-wide canvas (max ~400 active spans)
    static Span q[800];
    int head = 0, tail = 0;
    #define Q_PUSH(a,b,r,d) { q[tail] = {(int16_t)(a),(int16_t)(b),(int16_t)(r),(int16_t)(d)}; tail = (tail+1)%800; }
    #define Q_POP(s)        { s = q[head]; head = (head+1)%800; }
    #define Q_EMPTY         (head == tail)

    // Scan right and left from seed to find the initial span
    int lx = x, rx = x;
    auto fmatch = [&](int px, int py) -> bool {
        if (visited) { int b=py*CANVAS_W+px; if((visited[b>>3]>>(b&7))&1) return false; }
        return colorMatch(canvasGet(px,py), oldColor);
    };
    auto fpaint = [&](int px, int py) {
        if (patternMode > 0) {
            if (patternCheck(px, py)) canvasSet(px, py, newColor);
            else canvasSet(px, py, secondColor);  // fill pattern gaps with secondary
        } else {
            canvasSet(px, py, newColor);
        }
        if (visited) { int b=py*CANVAS_W+px; visited[b>>3]|=(1<<(b&7)); }
    };
    while (lx > 0            && fmatch(lx-1, y)) lx--;
    while (rx < CANVAS_W-1   && fmatch(rx+1, y)) rx++;
    for (int i = lx; i <= rx; i++) fpaint(i, y);
    // Seed both neighbour rows
    if (y > 0)            Q_PUSH(lx, rx, y-1, -1)
    if (y < CANVAS_H-1)   Q_PUSH(lx, rx, y+1, +1)

    while (!Q_EMPTY) {
        Span s;
        Q_POP(s)
        // Walk along this span's range looking for unpainted segments
        int i = s.x1;
        while (i <= s.x2) {
            // Skip already-painted or wrong-colour pixels
            if (!fmatch(i, s.row)) { i++; continue; }
            int segL = i;
            while (i <= s.x2 && fmatch(i, s.row)) {
                fpaint(i, s.row);
                i++;
            }
            int segR = i - 1;
            int xl = segL, xr = segR;
            while (xl > 0          && fmatch(xl-1, s.row)) { xl--; fpaint(xl, s.row); }
            while (xr < CANVAS_W-1 && fmatch(xr+1, s.row)) { xr++; fpaint(xr, s.row); }
            // Push this segment's neighbour in the same direction
            int nr = s.row + s.dy;
            if (nr >= 0 && nr < CANVAS_H)
                Q_PUSH(xl, xr, nr, s.dy)
            // Also push the opposite-direction row if segment extended beyond parent
            int pr = s.row - s.dy;
            if (pr >= 0 && pr < CANVAS_H && (xl < s.x1 || xr > s.x2))
                Q_PUSH(xl, xr, pr, -s.dy)
        }
    }
    #undef Q_PUSH
    #undef Q_POP
    #undef Q_EMPTY
    if (visited) free(visited);
}

// ─────────────────────────────────────────────────────────────────────────────
// Main touch handler
// ─────────────────────────────────────────────────────────────────────────────
void handleMainTouch(int tx, int ty) {
    // Mirror-X toggle (left strip gap, y=200..219)
    if (rectHit(tx, ty, 0, 200, 20, 20)) {
        mirrorX = !mirrorX;
        drawLeftStrip();
        return;
    }

    // Mirror-Y toggle (right strip gap, y=200..219)
    if (rectHit(tx, ty, 220, 200, 20, 20)) {
        mirrorY = !mirrorY;
        drawRightStrip();
        return;
    }

    // Left strip (preset colors)
    if (rectHit(tx, ty, 0, 0, 20, CANVAS_H)) {
        int idx = ty / (CANVAS_H / NUM_PRESETS);
        idx = constrain(idx, 0, NUM_PRESETS - 1);
        activeColor = PRESET_COLORS[idx];
        drawBottomBar();
        return;
    }

    // Right strip (custom slots)
    if (rectHit(tx, ty, 220, 0, 20, CANVAS_H)) {
        int idx = ty / (CANVAS_H / 12);
        idx = constrain(idx, 0, 11);
        // Short tap = select color, long tap handled via button
        activeColor = customColors[idx];
        drawBottomBar();
        return;
    }

    // Canvas area — zoom pending: second tap to confirm zoom location
    if (rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H) && zoomPending) {
        int cx, cy;
        if ((zoomLevel > 0)) {
            cx = screenToCanvasX(tx);
            cy = screenToCanvasY(ty);
        } else {
            cx = tx - CANVAS_X;
            cy = ty - CANVAS_Y;
        }
        zoomIn(cx, cy);
        pushCanvas();
        drawBottomBar();
        return;
    }

    // Canvas area — only two-tap shape tools reach here via handleMainTouch.
    // Fill/Eyedropper are handled in loop() before debounce check.
    // Continuous tools (pen/eraser/spray) are also handled in loop().
    if (rectHit(tx, ty, CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H)) {
        if (isTwoTapTool(activeTool)) {
            int cx, cy;
            if ((zoomLevel > 0)) {
                cx = screenToCanvasX(tx);
                cy = screenToCanvasY(ty);
            } else {
                cx = tx - CANVAS_X;
                cy = ty - CANVAS_Y;
            }
            cx = constrain(cx, 0, CANVAS_W - 1);
            cy = constrain(cy, 0, CANVAS_H - 1);

            if (!shapeHasOrigin) {
                shapeOriginX   = cx;
                shapeOriginY   = cy;
                shapeHasOrigin = true;
                // Draw crosshair at screen position (map canvas→screen if zoomed)
                int ox, oy;
                if ((zoomLevel > 0)) {
                    ox = CANVAS_X + (cx - zoomVX) * CANVAS_W / zoomVW;
                    oy = CANVAS_Y + (cy - zoomVY) * CANVAS_H / zoomVH;
                } else {
                    ox = CANVAS_X + cx;
                    oy = CANVAS_Y + cy;
                }
                tft.drawLine(ox - 5, oy, ox + 5, oy, C_ORANGE);
                tft.drawLine(ox, oy - 5, ox, oy + 5, C_ORANGE);
                drawBottomBar();
            } else {
                // Second tap: draw shape into canvas[], then push
                shapeHasOrigin = false; selCancel();
                undoPush();
                int ox = shapeOriginX, oy = shapeOriginY;
                // v24: Constrain mode
                if (constrainMode) {
                    int dx2 = abs(cx - ox), dy2 = abs(cy - oy);
                    if (activeTool == TOOL_RECT) {
                        // Square: use max dimension
                        int side = max(dx2, dy2);
                        cx = ox + (cx >= ox ? side : -side);
                        cy = oy + (cy >= oy ? side : -side);
                    } else if (activeTool == TOOL_ELLIPSE) {
                        // Circle: use average radius
                        int rad = (dx2 + dy2) / 2;
                        cx = ox + (cx >= ox ? rad : -rad);
                        cy = oy + (cy >= oy ? rad : -rad);
                    } else if (activeTool == TOOL_LINE) {
                        // Snap to nearest 45°
                        if (dx2 > dy2 * 2) cy = oy;           // horizontal
                        else if (dy2 > dx2 * 2) cx = ox;      // vertical
                        else { int d = (dx2+dy2)/2; cx = ox + (cx>=ox?d:-d); cy = oy + (cy>=oy?d:-d); }
                    }
                }
                int mx0 = CANVAS_W-1-ox, mx1 = CANVAS_W-1-cx;
                int my0 = CANVAS_H-1-oy, my1 = CANVAS_H-1-cy;

                auto drawShape = [&](int ax0, int ay0, int ax1, int ay1) {
                    if (activeTool == TOOL_LINE) {
                        drawShapeLine(ax0, ay0, ax1, ay1, activeColor);
                    } else if (activeTool == TOOL_RECT) {
                        // Fill with secondary color first, then outline
                        if (shapeFillEnabled) fillShapeRect(ax0, ay0, ax1, ay1);
                        drawShapeRect(ax0, ay0, ax1, ay1, activeColor);
                    } else if (activeTool == TOOL_ELLIPSE) {
                        int erx = abs(ax1 - ax0) / 2;
                        int ery = abs(ay1 - ay0) / 2;
                        int ecx = (ax0 + ax1) / 2;
                        int ecy = (ay0 + ay1) / 2;
                        if (shapeFillEnabled) fillShapeEllipse(ecx, ecy, erx, ery);
                        drawShapeEllipse(ecx, ecy, erx, ery, activeColor);
                    } else if (activeTool == TOOL_GRADIENT) {
                        if (constrainMode) {
                            // Gradient fill: flood-fill region under first tap, apply gradient
                            gradientFillRegion(ax0, ay0, ax0, ay0, ax1, ay1);
                        } else {
                            drawGradientLine(ax0, ay0, ax1, ay1);
                        }
                    }
                };

                drawShape(ox,  oy,  cx,  cy);
                if (mirrorX)           drawShape(mx0, oy,  mx1, cy);
                if (mirrorY)           drawShape(ox,  my0, cx,  my1);
                if (mirrorX && mirrorY) drawShape(mx0, my0, mx1, my1);

                pushCanvas();
                drawBottomBar();
            }
        }
        // (Fill, Eyedrop, Pen, Eraser, Spray all handled in loop() — nothing to do here)
        return;
    }

        // Bottom bar
    if (ty < BOTTOM_Y) return;
    int ry = ty - BOTTOM_Y;
    int row = ry / ROW_H;
    if (row < 0 || row >= 3) return;

    // ── Row 0: Tab bar (always) ──────────────────────────────────────────────
    if (row == 0) {
        int tw = 48;
        if (tx < tw)        { activeTab = 0; drawBottomBar(); return; }
        if (tx < tw * 2)    { activeTab = 1; drawBottomBar(); return; }
        if (tx < tw * 3)    { activeTab = 2; drawBottomBar(); return; }
        if (tx < tw * 4)    { animCommitFrame(); drawAnimScreen(); return; }
        if (tx < tw * 5)    { if (advEditActive) returnFromAdvancedEdit(); else pppReturnToHub(); return; }
        return;
    }

    // ── TOOL tab (rows 1-2) ──────────────────────────────────────────────────
    if (activeTab == 0) {
        int w = SCREEN_W / 4;
        int col = tx / w;
        if (col > 3) col = 3;

        if (row == 1) {
            switch (col) {
                case 0: // PEN
                    activeTool = TOOL_PEN;
                    shapeHasOrigin = false; selCancel();
                    drawBottomBar(); return;
                case 1: // Tool select
                    drawToolSelectScreen(); return;
                case 2: // Primary color → picker
                    cpSlot = 0;
                    { uint8_t r, g, b; rgb565to888(activeColor, r, g, b); cpR = r; cpG = g; cpB = b; }
                    drawColorPickScreen(); return;
                case 3: // Secondary color → swap
                    { uint16_t tmp = activeColor; activeColor = secondColor; secondColor = tmp; }
                    shapeFillAutoSync(); drawBottomBar(); return;
            }
        }
        if (row == 2) {
            switch (col) {
                case 0: if (brushSize > 1) brushSize--; drawBottomBar(); return;
                case 1: drawBrushSelectScreen(); return;
                case 2: if (brushSize < 20) brushSize++; drawBottomBar(); return;
                case 3: patternMode = (patternMode + 1) % PATTERN_COUNT; drawBottomBar(); return;
            }
        }
        return;
    }

    // ── OPS tab (rows 1-2) ───────────────────────────────────────────────────
    if (activeTab == 1) {
        if (row == 1) {
            int n = 7, w = SCREEN_W / n;
            int col = tx / w; if (col >= n) col = n - 1;
            bool selActive = selBuf && (selPhase == SEL_PLACE || selPhase == SEL_LASSO_PLACE);

            switch (col) {
                case 0: undoPerform(); drawBottomBar(); return;
                case 1: redoPerform(); drawBottomBar(); return;
                case 2: // Zoom in
                    if (zoomLevel < ZOOM_MAX_LEVEL && !zoomPending) { zoomPending = true; drawBottomBar(); }
                    else if (zoomPending) { zoomPending = false; drawBottomBar(); }
                    return;
                case 3: // Zoom out
                    if (zoomLevel > 0) { zoomOut(); pushCanvas(); drawBottomBar(); }
                    else if (zoomPending) { zoomPending = false; drawBottomBar(); }
                    return;
                case 4: // Flip H
                    if (selActive) { selFlipH(); pushCanvas(); selDrawOutline(); }
                    else canvasFlipH();
                    drawBottomBar(); return;
                case 5: // Flip V
                    if (selActive) { selFlipV(); pushCanvas(); selDrawOutline(); }
                    else canvasFlipV();
                    drawBottomBar(); return;
                case 6: // Rotate 90
                    if (selActive) { selRotate90(); pushCanvas(); selDrawOutline(); }
                    else canvasRotate90();
                    drawBottomBar(); return;
            }
        }
        if (row == 2) {
            int n = 9, w = SCREEN_W / n;
            int col = tx / w; if (col >= n) col = n - 1;
            switch (col) {
                case 0: saveFile(); drawBottomBar(); return;
                case 1: // Load/Gallery
                    galleryMode = 0; galleryPage = 0; scanFiles();
                    drawGalleryScreen(); return;
                case 2: // New
                    confirmAction = CA_NEW;
                    drawConfirmScreen("New canvas? Unsaved work lost."); return;
                case 3: // Clear
                    confirmAction = CA_CLR;
                    drawConfirmScreen("Clear to white?"); return;
                case 4: panCanvas(-1, 0); return;
                case 5: panCanvas(+1, 0); return;
                case 6: panCanvas(0, -1); return;
                case 7: panCanvas(0, +1); return;
                case 8: wtpOpenPicker(); return;   // WTP: send to Watchy
            }
        }
        return;
    }

    // ── OPTS tab (rows 1-2) ──────────────────────────────────────────────────
    if (activeTab == 2) {
        int n = 5, w = SCREEN_W / n;
        int col = tx / w; if (col >= n) col = n - 1;

        if (row == 1) {
            switch (col) {
                case 0: stabilizerLevel = (stabilizerLevel + 1) % 3; drawBottomBar(); return;
                case 1: mirrorX = !mirrorX; drawLeftStrip(); drawBottomBar(); return;
                case 2: mirrorY = !mirrorY; drawRightStrip(); drawBottomBar(); return;
                case 3: gridOverlay = !gridOverlay; pushCanvas(); drawBottomBar(); return;
                case 4: // Gradient linear/radial
                    if (activeTool == TOOL_GRADIENT) {
                        gradientRadial = !gradientRadial; drawBottomBar();
                    }
                    return;
            }
        }
        if (row == 2) {
            switch (col) {
                case 0: onionSkin = !onionSkin; pushCanvas(); drawBottomBar(); return;
                case 1: fillTolerance = (fillTolerance + 4) % 28; drawBottomBar(); return;
                case 2: constrainMode = !constrainMode; drawBottomBar(); return;
                case 3: selCutMode = !selCutMode; drawBottomBar(); return;
                case 4: // Shape fill toggle
                    if (activeTool == TOOL_RECT || activeTool == TOOL_ELLIPSE || activeTool == TOOL_POLYGON) {
                        shapeFillEnabled = !shapeFillEnabled;
                        shapeFillManual = true;
                        drawBottomBar();
                    }
                    return;
            }
        }
        return;
    }

}


// ─────────────────────────────────────────────────────────────────────────────
// v24: Gradient, Polygon, Curve, Shape Fill
// NOTE: We represent CIVPS transparency using the special RGB565 value CIVPS_TRANS (0x1082).
// When drawing normal gradients (where neither endpoint is CIVPS_TRANS), we must avoid
// accidentally generating that exact value, otherwise it will render as checkerboard.
// This can happen in black→white gradients due to rounding.
static inline uint16_t gradientSafeColor(uint16_t c) {
    if (c == CIVPS_TRANS && activeColor != CIVPS_TRANS && secondColor != CIVPS_TRANS) {
        // Nudge by 1 LSB in blue to avoid the sentinel while staying visually identical.
        if ((c & 0x001F) < 31) c += 1;
        else c -= 1;
    }
    return c;
}

// ─────────────────────────────────────────────────────────────────────────────

// Gradient tool — fills canvas rect between two points with color interpolation
void drawGradientLine(int x0, int y0, int x1, int y1) {
    // Extract RGB565 components
    int r0 = (activeColor >> 11) & 0x1F, g0 = (activeColor >> 5) & 0x3F, b0 = activeColor & 0x1F;
    int r1 = (secondColor >> 11) & 0x1F, g1 = (secondColor >> 5) & 0x3F, b1 = secondColor & 0x1F;

    if (gradientRadial) {
        // Radial gradient: point 1 = center, point 2 = edge
        int cxR = x0, cyR = y0;
        float maxDist = sqrtf((float)(x1-x0)*(x1-x0) + (float)(y1-y0)*(y1-y0));
        if (maxDist < 1.0f) maxDist = 1.0f;
        for (int py = 0; py < CANVAS_H; py++) {
            for (int px = 0; px < CANVAS_W; px++) {
                float dist = sqrtf((float)(px-cxR)*(px-cxR) + (float)(py-cyR)*(py-cyR));
                float t = dist / maxDist;
                if (t > 1.0f) t = 1.0f;
                int rr = r0 + (int)((r1-r0)*t);
                int gg = g0 + (int)((g1-g0)*t);
                int bb = b0 + (int)((b1-b0)*t);
                rr = constrain(rr, 0, 31); gg = constrain(gg, 0, 63); bb = constrain(bb, 0, 31);
                uint16_t c = (rr<<11)|(gg<<5)|bb;
                c = gradientSafeColor(c);
                canvasSet(px, py, c);
            }
        }
    } else {
        // Linear gradient: fills entire canvas along the direction from p1 to p2
        // Project each pixel onto the line p1→p2
        float dx = (float)(x1 - x0), dy = (float)(y1 - y0);
        float lenSq = dx*dx + dy*dy;
        if (lenSq < 1.0f) lenSq = 1.0f;
        for (int py = 0; py < CANVAS_H; py++) {
            for (int px = 0; px < CANVAS_W; px++) {
                // Project (px,py) onto the gradient line
                float proj = ((px-x0)*dx + (py-y0)*dy) / lenSq;
                if (proj < 0.0f) proj = 0.0f;
                if (proj > 1.0f) proj = 1.0f;
                int rr = r0 + (int)((r1-r0)*proj);
                int gg = g0 + (int)((g1-g0)*proj);
                int bb = b0 + (int)((b1-b0)*proj);
                rr = constrain(rr, 0, 31); gg = constrain(gg, 0, 63); bb = constrain(bb, 0, 31);
                uint16_t c = (rr<<11)|(gg<<5)|bb;
                c = gradientSafeColor(c);
                canvasSet(px, py, c);
            }
        }
    }
}

// Gradient fill — flood-fill a region, then apply gradient to only those pixels
void gradientFillRegion(int seedX, int seedY, int x0, int y0, int x1, int y1) {
    if (seedX < 0 || seedX >= CANVAS_W || seedY < 0 || seedY >= CANVAS_H) return;
    uint16_t target = canvasGet(seedX, seedY);

    // Build visited mask via flood fill
    int maskBytes = (CANVAS_W * CANVAS_H + 7) / 8;
    uint8_t *vis = (uint8_t *)calloc(maskBytes, 1);
    if (!vis) { setStatus("No mem"); return; }

    struct Span { int16_t x1, x2, row, dy; };
    static Span fq[800];
    int head = 0, tail = 0;
    #define GFQ_PUSH(a,b,r,d) { fq[tail]={int16_t(a),int16_t(b),int16_t(r),int16_t(d)}; tail=(tail+1)%800; }
    #define GFQ_POP(s) { s=fq[head]; head=(head+1)%800; }
    #define GFQ_EMPTY (head==tail)
    #define GFV_SET(px,py) { int _b=(py)*CANVAS_W+(px); vis[_b>>3]|=(1<<(_b&7)); }
    #define GFV_GET(px,py) ((vis[((py)*CANVAS_W+(px))>>3]>>(((py)*CANVAS_W+(px))&7))&1)

    auto gfMatch = [&](int px, int py) -> bool {
        if (GFV_GET(px,py)) return false;
        return colorMatch(canvasGet(px,py), target);
    };

    int lx=seedX, rx=seedX;
    while(lx>0 && gfMatch(lx-1,seedY)) lx--;
    while(rx<CANVAS_W-1 && gfMatch(rx+1,seedY)) rx++;
    for(int i=lx;i<=rx;i++) GFV_SET(i,seedY);
    if(seedY>0) GFQ_PUSH(lx,rx,seedY-1,-1)
    if(seedY<CANVAS_H-1) GFQ_PUSH(lx,rx,seedY+1,+1)

    while(!GFQ_EMPTY) {
        Span s; GFQ_POP(s)
        int i=s.x1;
        while(i<=s.x2) {
            if(!gfMatch(i,s.row)){i++;continue;}
            int sL=i;
            while(i<=s.x2 && gfMatch(i,s.row)){GFV_SET(i,s.row);i++;}
            int sR=i-1, xl=sL, xr=sR;
            while(xl>0 && gfMatch(xl-1,s.row)){xl--;GFV_SET(xl,s.row);}
            while(xr<CANVAS_W-1 && gfMatch(xr+1,s.row)){xr++;GFV_SET(xr,s.row);}
            int nr=s.row+s.dy; if(nr>=0&&nr<CANVAS_H) GFQ_PUSH(xl,xr,nr,s.dy)
            int pr=s.row-s.dy; if(pr>=0&&pr<CANVAS_H&&(xl<s.x1||xr>s.x2)) GFQ_PUSH(xl,xr,pr,-s.dy)
        }
    }
    #undef GFQ_PUSH
    #undef GFQ_POP
    #undef GFQ_EMPTY

    // Now apply gradient only to visited pixels
    int r0c = (activeColor >> 11) & 0x1F, g0c = (activeColor >> 5) & 0x3F, b0c = activeColor & 0x1F;
    int r1c = (secondColor >> 11) & 0x1F, g1c = (secondColor >> 5) & 0x3F, b1c = secondColor & 0x1F;

    if (gradientRadial) {
        float maxDist = sqrtf((float)(x1-x0)*(x1-x0) + (float)(y1-y0)*(y1-y0));
        if (maxDist < 1.0f) maxDist = 1.0f;
        for (int py = 0; py < CANVAS_H; py++) {
            for (int px = 0; px < CANVAS_W; px++) {
                if (!GFV_GET(px,py)) continue;
                float dist = sqrtf((float)(px-x0)*(px-x0) + (float)(py-y0)*(py-y0));
                float t = dist / maxDist;
                if (t > 1.0f) t = 1.0f;
                int rr = r0c+(int)((r1c-r0c)*t), gg = g0c+(int)((g1c-g0c)*t), bb = b0c+(int)((b1c-b0c)*t);
                uint16_t c = (constrain(rr,0,31)<<11)|(constrain(gg,0,63)<<5)|constrain(bb,0,31);
                c = gradientSafeColor(c);
                canvasSet(px, py, c);
            }
        }
    } else {
        float dxf = (float)(x1-x0), dyf = (float)(y1-y0);
        float lenSq = dxf*dxf + dyf*dyf;
        if (lenSq < 1.0f) lenSq = 1.0f;
        for (int py = 0; py < CANVAS_H; py++) {
            for (int px = 0; px < CANVAS_W; px++) {
                if (!GFV_GET(px,py)) continue;
                float proj = ((px-x0)*dxf + (py-y0)*dyf) / lenSq;
                if (proj < 0.0f) proj = 0.0f;
                if (proj > 1.0f) proj = 1.0f;
                int rr = r0c+(int)((r1c-r0c)*proj), gg = g0c+(int)((g1c-g0c)*proj), bb = b0c+(int)((b1c-b0c)*proj);
                uint16_t c = (constrain(rr,0,31)<<11)|(constrain(gg,0,63)<<5)|constrain(bb,0,31);
                c = gradientSafeColor(c);
                canvasSet(px, py, c);
            }
        }
    }
    free(vis);
    #undef GFV_SET
    #undef GFV_GET
}

// Polygon tool — draw edges between all vertices
void drawPolygon() {
    if (polyPtCount < 2) return;

    // Fill interior with secondary color (controlled by Fill toggle)
    if (polyPtCount >= 3 && shapeFillEnabled) {
        int minY = CANVAS_H - 1, maxY = 0;
        for (int i = 0; i < polyPtCount; i++) {
            if (polyY[i] < minY) minY = polyY[i];
            if (polyY[i] > maxY) maxY = polyY[i];
        }
        if (minY < 0) minY = 0;
        if (maxY >= CANVAS_H) maxY = CANVAS_H - 1;

        // Scanline fill using even-odd rule; intersections are stored in 16.16 fixed-point
        int32_t xs[POLY_MAX_PTS];

        for (int y = minY; y <= maxY; y++) {
            int n = 0;
            int32_t scanY = (y << 16) + 0x8000; // y + 0.5 (pixel center)

            for (int i = 0; i < polyPtCount; i++) {
                int j = (i + 1) % polyPtCount;

                int y1 = polyY[i], y2 = polyY[j];
                int x1 = polyX[i], x2 = polyX[j];

                if (y1 == y2) continue; // ignore horizontal edges

                int yMin = (y1 < y2) ? y1 : y2;
                int yMax = (y1 > y2) ? y1 : y2;

                // Half-open interval [yMin, yMax) to avoid double-counting shared vertices
                if (scanY < (yMin << 16) || scanY >= (yMax << 16)) continue;

                int32_t y1f = (int32_t)y1 << 16;
                int32_t y2f = (int32_t)y2 << 16;
                int32_t dy  = y2f - y1f;              // signed
                int32_t dx  = (int32_t)(x2 - x1) << 16;

                int64_t num = (int64_t)(scanY - y1f) * (int64_t)dx;
                int32_t xf  = ((int32_t)x1 << 16) + (int32_t)(num / dy);

                if (n < POLY_MAX_PTS) xs[n++] = xf;
            }

            if (n < 2) continue;

            // Insertion sort (n <= POLY_MAX_PTS)
            for (int a = 1; a < n; a++) {
                int32_t v = xs[a];
                int b = a - 1;
                while (b >= 0 && xs[b] > v) { xs[b + 1] = xs[b]; b--; }
                xs[b + 1] = v;
            }

            // Fill between pairs of intersections
            for (int k = 0; k + 1 < n; k += 2) {
                int xStart = (xs[k] + 0xFFFF) >> 16;  // ceil
                int xEnd   = xs[k + 1] >> 16;         // floor

                if (xEnd < 0 || xStart >= CANVAS_W) continue;
                if (xStart < 0) xStart = 0;
                if (xEnd >= CANVAS_W) xEnd = CANVAS_W - 1;

                for (int x = xStart; x <= xEnd; x++) {
                    canvasSet(x, y, secondColor);
                }
            }
        }
    }

    // Outline (primary color)
    for (int i = 0; i < polyPtCount; i++) {
        int j = (i + 1) % polyPtCount;
        drawShapeLine(polyX[i], polyY[i], polyX[j], polyY[j], activeColor);
    }
}

// Bezier curve (quadratic: start, end, control point)
void drawBezierCurve(int x0, int y0, int x1, int y1, int cx, int cy) {
    int prevX = x0, prevY = y0;
    int steps = 40;
    for (int i = 1; i <= steps; i++) {
        float t = (float)i / steps;
        float u = 1.0f - t;
        int bx = (int)(u*u*x0 + 2*u*t*cx + t*t*x1 + 0.5f);
        int by = (int)(u*u*y0 + 2*u*t*cy + t*t*y1 + 0.5f);
        drawShapeLine(prevX, prevY, bx, by, activeColor);
        prevX = bx; prevY = by;
    }
}

// Fill rectangle interior with secondary color
void fillShapeRect(int x0, int y0, int x1, int y1) {
    if (x0 > x1) { int t=x0; x0=x1; x1=t; }
    if (y0 > y1) { int t=y0; y0=y1; y1=t; }
    int t = max(1, (int)brushSize - 1);
    int fx0 = x0+t, fy0 = y0+t, fx1 = x1-t, fy1 = y1-t;
    for (int y = fy0; y <= fy1; y++) {
        for (int x = fx0; x <= fx1; x++) {
            if (x >= 0 && x < CANVAS_W && y >= 0 && y < CANVAS_H)
                canvasSet(x, y, secondColor);
        }
    }
}

// Fill ellipse interior with secondary color (inside the stroke border)
void fillShapeEllipse(int cx, int cy, int rx, int ry) {
    int t = (int)brushSize;
    int irx = rx - t, iry = ry - t;
    if (irx <= 0 || iry <= 0) return;
    float irx2 = (float)irx * irx, iry2 = (float)iry * iry;
    int yMin = max(0, cy - iry), yMax = min(CANVAS_H - 1, cy + iry);
    int xMin = max(0, cx - irx), xMax = min(CANVAS_W - 1, cx + irx);
    for (int py = yMin; py <= yMax; py++) {
        float dy = (float)(py - cy);
        for (int px = xMin; px <= xMax; px++) {
            float dxf = (float)(px - cx);
            if ((dxf * dxf) / irx2 + (dy * dy) / iry2 <= 1.0f)
                canvasSet(px, py, secondColor);
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Tool Select Screen — grid of all tools, tap to select
// ─────────────────────────────────────────────────────────────────────────────
void drawToolSelectScreen() {
    currentScreen = SCR_TOOL_SEL;
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082); tft.setTextSize(1);
    tft.setCursor(4, 4); tft.print("SELECT TOOL");

    int cols = 3, bw = 78, bh = 32, gap = 2, startY = 20;
    for (int i = 0; i < TOOL_COUNT; i++) {
        int col = i % cols;
        int row = i / cols;
        int bx = col * (bw + gap) + 2;
        int by = startY + row * (bh + gap);
        bool active = (toolDisplayOrder[i] == activeTool);
        uint16_t bg = active ? toolDisplayColors[i] : 0x4208;
        uint16_t fg = active ? C_BLACK : toolDisplayColors[i];
        drawButtonRect(bx, by, bw, bh, bg, fg, toolDisplayNames[i]);
    }

    drawButtonRect(60, 280, 120, 30, 0x4208, C_WHITE, "CANCEL");
}

void handleToolSelectTouch(int tx, int ty) {
    int cols = 3, bw = 78, bh = 32, gap = 2, startY = 20;
    for (int i = 0; i < TOOL_COUNT; i++) {
        int col = i % cols;
        int row = i / cols;
        int bx = col * (bw + gap) + 2;
        int by = startY + row * (bh + gap);
        if (rectHit(tx, ty, bx, by, bw, bh)) {
            activeTool = toolDisplayOrder[i];
            shapeHasOrigin = false; selCancel(); polyPtCount = 0; curvePhase = 0;
            drawMainScreen();
            return;
        }
    }
    if (rectHit(tx, ty, 60, 280, 120, 30)) {
        drawMainScreen();
        return;
    }
}


// ─────────────────────────────────────────────────────────────────────────────
// Text Input Screen — on-screen keyboard + preview
// ─────────────────────────────────────────────────────────────────────────────

// Render text into canvas at (x,y). Supports newlines (\n).
// Font size linked to brushSize: 1-3=small(1), 4-7=med(2), 8+=large(3).
// textFont: 0=normal, 1=bold(double-strike), 2=wide.
void stampText(int tx2, int ty2) {
    if (textLen <= 0) return;
    int sz;
    if (brushSize <= 3) sz = 1;
    else if (brushSize <= 7) sz = 2;
    else sz = 3;
    int renderSz = sz;
    bool bold = (textFont == 1);
    if (textFont == 2) renderSz = sz + 1;

    // Embedded 5x7 font (ASCII 32-126), 5 bytes per char, each byte = column, LSB = top row
    static const uint8_t font5x7[] PROGMEM = {
        0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x5F,0x00,0x00, // sp !
        0x00,0x07,0x00,0x07,0x00, 0x14,0x7F,0x14,0x7F,0x14, // " #
        0x24,0x2A,0x7F,0x2A,0x12, 0x23,0x13,0x08,0x64,0x62, // $ %
        0x36,0x49,0x55,0x22,0x50, 0x00,0x05,0x03,0x00,0x00, // & '
        0x00,0x1C,0x22,0x41,0x00, 0x00,0x41,0x22,0x1C,0x00, // ( )
        0x08,0x2A,0x1C,0x2A,0x08, 0x08,0x08,0x3E,0x08,0x08, // * +
        0x00,0x50,0x30,0x00,0x00, 0x08,0x08,0x08,0x08,0x08, // , -
        0x00,0x60,0x60,0x00,0x00, 0x20,0x10,0x08,0x04,0x02, // . /
        0x3E,0x51,0x49,0x45,0x3E, 0x00,0x42,0x7F,0x40,0x00, // 0 1
        0x42,0x61,0x51,0x49,0x46, 0x21,0x41,0x45,0x4B,0x31, // 2 3
        0x18,0x14,0x12,0x7F,0x10, 0x27,0x45,0x45,0x45,0x39, // 4 5
        0x3C,0x4A,0x49,0x49,0x30, 0x01,0x71,0x09,0x05,0x03, // 6 7
        0x36,0x49,0x49,0x49,0x36, 0x06,0x49,0x49,0x29,0x1E, // 8 9
        0x00,0x36,0x36,0x00,0x00, 0x00,0x56,0x36,0x00,0x00, // : ;
        0x00,0x08,0x14,0x22,0x41, 0x14,0x14,0x14,0x14,0x14, // < =
        0x41,0x22,0x14,0x08,0x00, 0x02,0x01,0x51,0x09,0x06, // > ?
        0x32,0x49,0x79,0x41,0x3E, // @
        0x7E,0x11,0x11,0x11,0x7E, 0x7F,0x49,0x49,0x49,0x36, // A B
        0x3E,0x41,0x41,0x41,0x22, 0x7F,0x41,0x41,0x22,0x1C, // C D
        0x7F,0x49,0x49,0x49,0x41, 0x7F,0x09,0x09,0x01,0x01, // E F
        0x3E,0x41,0x41,0x51,0x32, 0x7F,0x08,0x08,0x08,0x7F, // G H
        0x00,0x41,0x7F,0x41,0x00, 0x20,0x40,0x41,0x3F,0x01, // I J
        0x7F,0x08,0x14,0x22,0x41, 0x7F,0x40,0x40,0x40,0x40, // K L
        0x7F,0x02,0x04,0x02,0x7F, 0x7F,0x04,0x08,0x10,0x7F, // M N
        0x3E,0x41,0x41,0x41,0x3E, 0x7F,0x09,0x09,0x09,0x06, // O P
        0x3E,0x41,0x51,0x21,0x5E, 0x7F,0x09,0x19,0x29,0x46, // Q R
        0x46,0x49,0x49,0x49,0x31, 0x01,0x01,0x7F,0x01,0x01, // S T
        0x3F,0x40,0x40,0x40,0x3F, 0x1F,0x20,0x40,0x20,0x1F, // U V
        0x7F,0x20,0x18,0x20,0x7F, 0x63,0x14,0x08,0x14,0x63, // W X
        0x03,0x04,0x78,0x04,0x03, 0x61,0x51,0x49,0x45,0x43, // Y Z
        0x00,0x00,0x7F,0x41,0x41, 0x02,0x04,0x08,0x10,0x20, // [ bkslash
        0x41,0x41,0x7F,0x00,0x00, 0x04,0x02,0x01,0x02,0x04, // ] ^
        0x40,0x40,0x40,0x40,0x40, 0x00,0x01,0x02,0x04,0x00, // _ `
        0x20,0x54,0x54,0x54,0x78, 0x7F,0x48,0x44,0x44,0x38, // a b
        0x38,0x44,0x44,0x44,0x20, 0x38,0x44,0x44,0x48,0x7F, // c d
        0x38,0x54,0x54,0x54,0x18, 0x08,0x7E,0x09,0x01,0x02, // e f
        0x08,0x14,0x54,0x54,0x3C, 0x7F,0x08,0x04,0x04,0x78, // g h
        0x00,0x44,0x7D,0x40,0x00, 0x20,0x40,0x44,0x3D,0x00, // i j
        0x00,0x7F,0x10,0x28,0x44, 0x00,0x41,0x7F,0x40,0x00, // k l
        0x7C,0x04,0x18,0x04,0x78, 0x7C,0x08,0x04,0x04,0x78, // m n
        0x38,0x44,0x44,0x44,0x38, 0x7C,0x14,0x14,0x14,0x08, // o p
        0x08,0x14,0x14,0x18,0x7C, 0x7C,0x08,0x04,0x04,0x08, // q r
        0x48,0x54,0x54,0x54,0x20, 0x04,0x3F,0x44,0x40,0x20, // s t
        0x3C,0x40,0x40,0x20,0x7C, 0x1C,0x20,0x40,0x20,0x1C, // u v
        0x3C,0x40,0x30,0x40,0x3C, 0x44,0x28,0x10,0x28,0x44, // w x
        0x0C,0x50,0x50,0x50,0x3C, 0x44,0x64,0x54,0x4C,0x44, // y z
        0x00,0x08,0x36,0x41,0x00, 0x00,0x00,0x7F,0x00,0x00, // { |
        0x00,0x41,0x36,0x08,0x00, 0x08,0x08,0x2A,0x1C,0x08, // } ~
    };

    int charW = 6 * renderSz;
    int charH = 8 * renderSz;
    int lineH = charH + renderSz;  // line spacing
    int curX = tx2, curY = ty2;

    for (int ci = 0; ci < textLen; ci++) {
        char ch = textBuf[ci];
        if (ch == '\n') { curX = tx2; curY += lineH; continue; }
        if (ch < 32 || ch > 126) ch = '?';
        for (int col = 0; col < 5; col++) {
            uint8_t colBits = pgm_read_byte(&font5x7[(ch - 32) * 5 + col]);
            for (int row = 0; row < 7; row++) {
                if (colBits & (1 << row)) {
                    for (int sy = 0; sy < renderSz; sy++) {
                        for (int sx = 0; sx < renderSz; sx++) {
                            int px = curX + col * renderSz + sx;
                            int py = curY + row * renderSz + sy;
                            if (px >= 0 && px < CANVAS_W && py >= 0 && py < CANVAS_H)
                                canvasSet(px, py, activeColor);
                            if (bold && px+1 >= 0 && px+1 < CANVAS_W && py >= 0 && py < CANVAS_H)
                                canvasSet(px + 1, py, activeColor);
                        }
                    }
                }
            }
        }
        curX += charW;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Text Input Screen — on-screen keyboard with multiline support
// ─────────────────────────────────────────────────────────────────────────────

// Helper: count lines and find line starts
static int textLineCount() {
    int n = 1;
    for (int i = 0; i < textLen; i++) if (textBuf[i] == '\n') n++;
    return n;
}

void drawTextInputScreen() {
    currentScreen = SCR_TEXT_INPUT;
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082); tft.setTextSize(1);
    tft.setCursor(4, 2); tft.print("TEXT TOOL");

    // Preview area — multiline, up to 8 visible lines
    int prevH = 82;
    tft.fillRect(4, 14, 232, prevH, 0x2104);
    tft.drawRect(4, 14, 232, prevH, C_DKGRAY);
    tft.setTextColor(activeColor, 0x2104);
    tft.setTextSize(1);
    int px = 8, py = 17, charIdx = 0;
    for (int i = 0; i < textLen; i++) {
        if (i == textCursor) {
            tft.drawFastVLine(px, py - 1, 10, C_CYAN);  // cursor
        }
        if (textBuf[i] == '\n') {
            px = 8; py += 10;
        } else {
            if (px < 230) { tft.setCursor(px, py); tft.print(textBuf[i]); }
            px += 6;
        }
    }
    if (textCursor == textLen) {
        tft.drawFastVLine(px, py - 1, 10, C_CYAN);
    }

    // Font selector row
    int fontY = 14 + prevH + 2;
    const char *fontLbl[] = {"Normal", "Bold", "Wide"};
    for (int fi = 0; fi < TEXT_FONT_COUNT; fi++) {
        uint16_t bg = (textFont == fi) ? C_CYAN : 0x4208;
        uint16_t fg = (textFont == fi) ? C_BLACK : C_WHITE;
        drawButtonRect(4 + fi * 78, fontY, 76, 16, bg, fg, fontLbl[fi]);
    }

    // Keyboard — 7 rows of character keys (max 10 keys/row so no clipping)
    //   Row 0: 1 2 3 4 5 6 7 8 9 0
    //   Row 1: Q W E R T Y U I O P
    //   Row 2: A S D F G H J K L
    //   Row 3: Z X C V B N M
    //   Row 4: . , ? ! : ; ' - _ "
    //   Row 5: / @ # $ % & * ( ) =
    //   Row 6: + = < > [ ] { } \ `
    static const char *kbRows[] = {
        "1234567890",
        "QWERTYUIOP",
        "ASDFGHJKL",
        "ZXCVBNM",
        ".,?!:;'-_\"",
        "/@#$%&*()=",
        "+=<>[]{}\\`"
    };
    int kbRowCount = (int)(sizeof(kbRows) / sizeof(kbRows[0]));
    int kbY = fontY + 19;
    int keyW = 22, keyH = 18, kgap = 1;
    for (int r = 0; r < kbRowCount; r++) {
        const char *row = kbRows[r];
        int rlen = strlen(row);
        int rowX = (240 - rlen * (keyW + kgap)) / 2;
        for (int k = 0; k < rlen; k++) {
            char ch = row[k];
            char lbl[2] = {ch, 0};
            // Show lowercase on letter keys when lowercase mode
            if (textLowerCase && ch >= 'A' && ch <= 'Z') lbl[0] = ch + 32;
            drawButtonRect(rowX + k * (keyW + kgap), kbY + r * (keyH + kgap),
                           keyW, keyH, 0x4208, C_WHITE, lbl);
        }
    }

    // Action buttons row
    int btnY = kbY + kbRowCount * (keyH + kgap) + 2;
    drawButtonRect(4,   btnY, 38, 24, 0x4208, C_WHITE,  "SPC");
    drawButtonRect(44,  btnY, 28, 24, 0x4208, C_LIME,   "ENT");
    drawButtonRect(74,  btnY, 38, 24, 0x4208, C_ORANGE, "BKSP");
    drawButtonRect(114, btnY, 34, 24, 0x4208, C_RED,    "CLR");
    // Shift indicator: highlight when uppercase (default), dim when lowercase
    uint16_t shBg = textLowerCase ? 0x4208 : C_YELLOW;
    uint16_t shFg = textLowerCase ? C_DKGRAY : C_BLACK;
    const char *shLbl = textLowerCase ? "abc" : "ABC";
    drawButtonRect(150, btnY, 36, 24, shBg, shFg, shLbl);
    drawButtonRect(188, btnY, 48, 24, C_GREEN, C_BLACK,  "OK");
}

void handleTextInputTouch(int tx, int ty) {
    int prevH = 82;
    int fontY = 14 + prevH + 2;

    // Font selector
    for (int fi = 0; fi < TEXT_FONT_COUNT; fi++) {
        if (rectHit(tx, ty, 4 + fi * 78, fontY, 76, 16)) {
            textFont = fi;
            drawTextInputScreen(); return;
        }
    }

    // Keyboard
    static const char *kbRows[] = {
        "1234567890",
        "QWERTYUIOP",
        "ASDFGHJKL",
        "ZXCVBNM",
        ".,?!:;'-_\"",
        "/@#$%&*()=",
        "+=<>[]{}\\`"
    };
    int kbRowCount = (int)(sizeof(kbRows) / sizeof(kbRows[0]));
    int kbY = fontY + 19;
    int keyW = 22, keyH = 18, kgap = 1;
    for (int r = 0; r < kbRowCount; r++) {
        const char *row = kbRows[r];
        int rlen = strlen(row);
        int rowX = (240 - rlen * (keyW + kgap)) / 2;
        for (int k = 0; k < rlen; k++) {
            int bx = rowX + k * (keyW + kgap);
            int byK = kbY + r * (keyH + kgap);
            if (rectHit(tx, ty, bx, byK, keyW, keyH)) {
                if (textLen < TEXT_MAX_LEN) {
                    char ch = row[k];
                    if (textLowerCase && ch >= 'A' && ch <= 'Z') ch += 32;
                    for (int j = textLen; j > textCursor; j--) textBuf[j] = textBuf[j-1];
                    textBuf[textCursor] = ch;
                    textLen++; textCursor++;
                    textBuf[textLen] = 0;
                }
                drawTextInputScreen(); return;
            }
        }
    }

    // Action buttons
    int btnY = kbY + kbRowCount * (keyH + kgap) + 2;

    // SPC
    if (rectHit(tx, ty, 4, btnY, 38, 24)) {
        if (textLen < TEXT_MAX_LEN) {
            for (int j = textLen; j > textCursor; j--) textBuf[j] = textBuf[j-1];
            textBuf[textCursor] = ' ';
            textLen++; textCursor++;
            textBuf[textLen] = 0;
        }
        drawTextInputScreen(); return;
    }
    // ENT (newline)
    if (rectHit(tx, ty, 44, btnY, 28, 24)) {
        if (textLen < TEXT_MAX_LEN && textLineCount() < 8) {
            for (int j = textLen; j > textCursor; j--) textBuf[j] = textBuf[j-1];
            textBuf[textCursor] = '\n';
            textLen++; textCursor++;
            textBuf[textLen] = 0;
        }
        drawTextInputScreen(); return;
    }
    // BKSP
    if (rectHit(tx, ty, 74, btnY, 38, 24)) {
        if (textCursor > 0 && textLen > 0) {
            for (int j = textCursor - 1; j < textLen - 1; j++) textBuf[j] = textBuf[j+1];
            textLen--; textCursor--;
            textBuf[textLen] = 0;
        }
        drawTextInputScreen(); return;
    }
    // CLR
    if (rectHit(tx, ty, 114, btnY, 34, 24)) {
        textLen = 0; textCursor = 0; textBuf[0] = 0;
        drawTextInputScreen(); return;
    }
    // Shift toggle (ABC/abc)
    if (rectHit(tx, ty, 150, btnY, 36, 24)) {
        textLowerCase = !textLowerCase;
        drawTextInputScreen(); return;
    }
    // OK
    if (rectHit(tx, ty, 188, btnY, 48, 24)) {
        if (textLen > 0) {
            undoPush();
            stampText(shapeOriginX, shapeOriginY);
            pushCanvas();
        }
        drawMainScreen(); return;
    }

    // Tap on preview area moves cursor
    if (rectHit(tx, ty, 4, 14, 232, prevH)) {
        // Approximate cursor from tap position
        int tapLine = (ty - 17) / 10;
        int tapCol = (tx - 8) / 6;
        if (tapCol < 0) tapCol = 0;
        // Walk through buffer to find matching position
        int line = 0, col = 0;
        int bestI = 0;
        for (int i = 0; i <= textLen; i++) {
            if (line == tapLine && col >= tapCol) { bestI = i; break; }
            if (i == textLen) { bestI = textLen; break; }
            if (textBuf[i] == '\n') {
                if (line == tapLine) { bestI = i; break; }
                line++; col = 0;
            } else {
                col++;
            }
            bestI = i + 1;
        }
        if (bestI > textLen) bestI = textLen;
        textCursor = bestI;
        drawTextInputScreen(); return;
    }
}


// ─────────────────────────────────────────────────────────────────────────────
// Brush Size Select Screen — grid of sizes + preview
// ─────────────────────────────────────────────────────────────────────────────
void drawBrushSelectScreen() {
    currentScreen = SCR_BRUSH_SEL;
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082); tft.setTextSize(1);
    tft.setCursor(4, 4); tft.print("BRUSH SIZE");

    // Size buttons: 1-20 in a grid
    int cols = 5, bw = 46, bh = 30, gap = 2, startY = 24;
    for (int sz = 1; sz <= 20; sz++) {
        int idx = sz - 1;
        int col = idx % cols;
        int row = idx / cols;
        int bx = col * (bw + gap) + 2;
        int by = startY + row * (bh + gap);
        bool active = (brushSize == sz);
        char lbl[4]; snprintf(lbl, 4, "%d", sz);
        drawButtonRect(bx, by, bw, bh, active ? C_CYAN : 0x4208,
                       active ? C_BLACK : C_WHITE, lbl);
    }

    // Preview area
    int prevY = startY + 4 * (bh + gap) + 8;
    tft.fillRect(10, prevY, 220, 60, 0x2104);
    tft.drawRect(10, prevY, 220, 60, C_DKGRAY);
    int prevR = min((int)brushSize - 1, 28);
    if (prevR < 0) prevR = 0;
    tft.fillCircle(120, prevY + 30, prevR, activeColor);
    tft.drawCircle(120, prevY + 30, prevR, C_WHITE);
    tft.setTextColor(C_WHITE, 0x2104);
    tft.setCursor(14, prevY + 4);
    tft.printf("Size: %d px", brushSize);

    // OK button
    drawButtonRect(60, 280, 120, 30, C_GREEN, C_BLACK, "OK");
}

void handleBrushSelectTouch(int tx, int ty) {
    int cols = 5, bw = 46, bh = 30, gap = 2, startY = 24;
    for (int sz = 1; sz <= 20; sz++) {
        int idx = sz - 1;
        int col = idx % cols;
        int row = idx / cols;
        int bx = col * (bw + gap) + 2;
        int by = startY + row * (bh + gap);
        if (rectHit(tx, ty, bx, by, bw, bh)) {
            brushSize = sz;
            drawBrushSelectScreen();
            return;
        }
    }
    // OK
    if (rectHit(tx, ty, 60, 280, 120, 30)) {
        drawMainScreen();
        return;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Colour Picker Screen
// ─────────────────────────────────────────────────────────────────────────────
void drawColorPickScreen() {
    currentScreen = SCR_COLOR_PICK;
    zoomPending = false;  // cancel any pending zoom
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082);
    tft.setTextSize(1);
    tft.setCursor(4, 4);
    tft.print("COLOUR PICKER");

    // RGB sliders (horizontal bars)
    // R slider at y=30, G at y=80, B at y=130
    // Each 220px wide, mapped 0-255
    auto drawSlider = [&](int y, uint8_t val, uint16_t barColor, const char *lbl) {
        tft.drawString(lbl, 2, y);
        tft.fillRect(20, y, 200, 20, 0x2104);
        int filled = map(val, 0, 255, 0, 200);
        tft.fillRect(20, y, filled, 20, barColor);
        tft.drawRect(20, y, 200, 20, C_WHITE);
        tft.setTextColor(C_WHITE, 0x2104);
        char buf[5]; sprintf(buf, "%3d", val);
        tft.drawString(buf, 222, y + 6);
    };

    drawSlider(30,  cpR, C_RED,   "R");
    drawSlider(80,  cpG, C_GREEN, "G");
    drawSlider(130, cpB, C_BLUE,  "B");

    // Preview
    uint16_t preview = rgb888to565(cpR, cpG, cpB);
    tft.fillRect(20, 160, 80, 50, preview);
    tft.drawRect(20, 160, 80, 50, C_WHITE);
    tft.setTextColor(C_WHITE, 0x1082);
    tft.drawString("Preview", 22, 215);

    // Slot selector (which custom slot to assign to)
    tft.drawString("Slot:", 110, 165);
    char slotBuf[4]; sprintf(slotBuf, "%2d", cpSlot + 1);
    tft.setTextSize(2);
    tft.setTextColor(C_YELLOW, 0x1082);
    tft.drawString(slotBuf, 145, 160);
    tft.setTextSize(1);
    tft.setTextColor(C_WHITE, 0x1082);
    drawButtonRect(110, 178, 30, 20, 0x4208, C_WHITE, "<");
    drawButtonRect(145, 178, 30, 20, 0x4208, C_WHITE, ">");

    // Buttons
    drawButtonRect(10,  270, 100, 36, C_GREEN,  C_BLACK, "OK");
    drawButtonRect(130, 270, 100, 36, 0x4208,   C_WHITE, "CANCEL");

    // Use as active
    drawButtonRect(10, 230, 220, 36, 0x4208, C_YELLOW, "USE AS ACTIVE COLOR");
}

void handleColorPickTouch(int tx, int ty) {
    // R slider
    if (rectHit(tx, ty, 20, 30, 200, 20)) {
        cpR = map(tx - 20, 0, 200, 0, 255);
        drawColorPickScreen(); return;
    }
    // G slider
    if (rectHit(tx, ty, 20, 80, 200, 20)) {
        cpG = map(tx - 20, 0, 200, 0, 255);
        drawColorPickScreen(); return;
    }
    // B slider
    if (rectHit(tx, ty, 20, 130, 200, 20)) {
        cpB = map(tx - 20, 0, 200, 0, 255);
        drawColorPickScreen(); return;
    }
    // Slot < >
    if (rectHit(tx, ty, 110, 178, 30, 20)) {
        cpSlot = (cpSlot + 11) % 12;
        drawColorPickScreen(); return;
    }
    if (rectHit(tx, ty, 145, 178, 30, 20)) {
        cpSlot = (cpSlot + 1) % 12;
        drawColorPickScreen(); return;
    }
    // Use as active
    if (rectHit(tx, ty, 10, 230, 220, 36)) {
        activeColor = rgb888to565(cpR, cpG, cpB);
        drawMainScreen(); return;
    }
    // OK — save to slot and set active
    if (rectHit(tx, ty, 10, 270, 100, 36)) {
        customColors[cpSlot] = rgb888to565(cpR, cpG, cpB);
        activeColor = customColors[cpSlot];
        drawMainScreen(); return;
    }
    // Cancel
    if (rectHit(tx, ty, 130, 270, 100, 36)) {
        drawMainScreen(); return;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Gallery Screen
// ─────────────────────────────────────────────────────────────────────────────

// scanFiles — populate galleryFiles with PAINT*.BMP filenames
void scanFiles() {
    galleryCount = 0;
    if (!sdOK) return;
    File root = SD.open("/");
    while (galleryCount < 128) {
        File f = root.openNextFile();
        if (!f) break;
        if (!f.isDirectory()) {
            const char *nm = f.name();
            int len = strlen(nm);
            if (len > 4 && strcasecmp(nm + len - 4, ".bmp") == 0) {
                // Show all BMPs EXCEPT animation frames (ANMnnn_ff.BMP)
                bool isAnimFrame = (len == 13 && strncasecmp(nm, "ANM", 3) == 0 && nm[6] == '_');
                if (!isAnimFrame) {
                    strncpy(galleryFiles[galleryCount], nm, 15);
                    galleryFiles[galleryCount][15] = 0;
                    galleryCount++;
                }
            }
        }
        f.close();
    }
    root.close();
}

void countFiles() {
    fileCount = 0;
    if (!sdOK) return;
    File root = SD.open("/");
    while (true) {
        File f = root.openNextFile();
        if (!f) break;
        if (!f.isDirectory()) {
            const char *nm = f.name();
            int len = strlen(nm);
            if (len > 4 && strcasecmp(nm + len - 4, ".bmp") == 0) fileCount++;
            if (len > 4 && strcasecmp(nm + len - 4, ".cyd") == 0) cydCount++;
        }
        f.close();
    }
    root.close();
}

#define GALLERY_PER_PAGE 10   // text list — fits 10 items per page (room for extra nav row)

void galleryClearSel() {
    for (int i = 0; i < 128; i++) gallerySel[i] = false;
    gallerySelMode = false;
}

void drawGalleryScreen() {
    currentScreen = SCR_GALLERY;
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082);
    tft.setTextSize(1);
    tft.setCursor(4, 2);
    int totalPages = max(1, (galleryCount + GALLERY_PER_PAGE - 1) / GALLERY_PER_PAGE);
    const char *modeLabels[] = {"IMG", "CYD"};
    const char *modeLabel = modeLabels[galleryMode];
    tft.printf("%s pg%d/%d (%d)", modeLabel, galleryPage + 1, totalPages, galleryCount);

    // Text list — each row is 22px tall
    int startIdx = galleryPage * GALLERY_PER_PAGE;
    int listY = 14;
    for (int i = 0; i < GALLERY_PER_PAGE && startIdx + i < galleryCount; i++) {
        int ey = listY + i * 22;
        int idx = startIdx + i;
        uint16_t rowBg = (i & 1) ? 0x18E3 : 0x1082;
        if (gallerySelMode && gallerySel[idx]) rowBg = 0x3186;  // highlight selected
        tft.fillRect(0, ey, SCREEN_W, 22, rowBg);
        // Selection checkbox or file name
        if (gallerySelMode) {
            tft.drawRect(2, ey + 5, 12, 12, C_WHITE);
            if (gallerySel[idx]) {
                tft.drawLine(4, ey+11, 8, ey+15, C_GREEN);
                tft.drawLine(8, ey+15, 12, ey+7, C_GREEN);
            }
            tft.setTextColor(galleryMode > 0 ? C_CYAN : C_WHITE, rowBg);
            tft.setCursor(16, ey + 7);
        } else {
            tft.setTextColor(galleryMode > 0 ? C_CYAN : C_WHITE, rowBg);
            tft.setCursor(2, ey + 7);
        }
        tft.print(galleryFiles[idx]);
        // Buttons on right: LD / RN / DEL (or just checkbox area in sel mode)
        if (!gallerySelMode) {
            drawButtonRect(144, ey + 1, 32, 20, 0x4208, C_GREEN,  "LD");
            drawButtonRect(176, ey + 1, 32, 20, 0x4208, C_YELLOW, "RN");
            drawButtonRect(208, ey + 1, 32, 20, 0x4208, C_RED,    "DEL");
        }
    }

    // Nav bar row 1
    int navY = listY + GALLERY_PER_PAGE * 22 + 2;
    if (navY > 276) navY = 276;
    drawButtonRect(0,   navY, 48, 22, 0x4208, C_WHITE,  "<PRV");
    { const char *modeBtnLbl[] = {"IMAGES", "CYD"};
      uint16_t modeBtnBg = galleryMode > 0 ? C_CYAN : 0x4208;
      uint16_t modeBtnFg = galleryMode > 0 ? C_BLACK : C_CYAN;
      drawButtonRect(48, navY, 72, 22, modeBtnBg, modeBtnFg, modeBtnLbl[galleryMode]); }
    drawButtonRect(120, navY, 48, 22, 0x4208, C_WHITE,  "NXT>");
    drawButtonRect(168, navY, 72, 22, 0x4208, C_ORANGE, "BACK");

    // Nav bar row 2 — batch ops
    int nav2Y = navY + 24;
    drawButtonRect(0,   nav2Y, 80, 22, gallerySelMode ? C_YELLOW : 0x4208,
                   gallerySelMode ? C_BLACK : C_WHITE, gallerySelMode ? "CANCEL" : "SELECT");
    if (gallerySelMode) {
        drawButtonRect(80,  nav2Y, 80, 22, 0x4208, C_GREEN,  "SEL ALL");
        drawButtonRect(160, nav2Y, 80, 22, C_RED,   C_WHITE,  "DEL SEL");
    }

    // Nav bar row 3 — CIVPS import/export
    int nav3Y = nav2Y + 24;
    drawButtonRect(0,   nav3Y, 60, 22, 0x2104, 0x07FF, "IMP BG");
    drawButtonRect(60,  nav3Y, 60, 22, 0x2104, 0xF81F, "IMP PET");
    drawButtonRect(120, nav3Y, 60, 22, 0x2104, 0x07E0, "EXP BG");
    drawButtonRect(180, nav3Y, 60, 22, 0x2104, 0xFFE0, "EXP PET");
}

void handleGalleryTouch(int tx, int ty) {
    int listY = 14;
    int navY = listY + GALLERY_PER_PAGE * 22 + 2;
    if (navY > 276) navY = 276;
    int nav2Y = navY + 24;

    // Nav bar row 1
    if (rectHit(tx, ty, 168, navY, 72, 22)) { galleryClearSel(); drawMainScreen(); return; }  // BACK
    if (rectHit(tx, ty, 0, navY, 48, 22)) {
        if (galleryPage > 0) { galleryPage--; drawGalleryScreen(); }
        return;
    }
    if (rectHit(tx, ty, 120, navY, 48, 22)) {
        if ((galleryPage + 1) * GALLERY_PER_PAGE < galleryCount) { galleryPage++; drawGalleryScreen(); }
        return;
    }
    if (rectHit(tx, ty, 48, navY, 72, 22)) {
        galleryMode = (galleryMode + 1) % 2;
        galleryPage = 0;
        galleryClearSel();
        if (galleryMode == 0) scanFiles();
        else scanCYDs();
        drawGalleryScreen();
        return;
    }

    // Nav bar row 2 — batch ops
    if (rectHit(tx, ty, 0, nav2Y, 80, 22)) {
        if (gallerySelMode) { galleryClearSel(); } else { gallerySelMode = true; }
        drawGalleryScreen();
        return;
    }
    if (gallerySelMode && rectHit(tx, ty, 80, nav2Y, 80, 22)) {
        // SELECT ALL
        for (int i = 0; i < galleryCount; i++) gallerySel[i] = true;
        drawGalleryScreen();
        return;
    }
    if (gallerySelMode && rectHit(tx, ty, 160, nav2Y, 80, 22)) {
        // DEL SELECTED — count and confirm
        int cnt = 0;
        for (int i = 0; i < galleryCount; i++) if (gallerySel[i]) cnt++;
        if (cnt > 0) {
            confirmAction = CA_BATCH_DEL;
            char msg[40]; snprintf(msg, 40, "Delete %d selected?", cnt);
            drawConfirmScreen(msg);
        }
        return;
    }

    // List entries
    int startIdx = galleryPage * GALLERY_PER_PAGE;
    for (int i = 0; i < GALLERY_PER_PAGE && startIdx + i < galleryCount; i++) {
        int ey = listY + i * 22;
        int idx = startIdx + i;

        if (gallerySelMode) {
            // Tap anywhere on row toggles selection
            if (rectHit(tx, ty, 0, ey, SCREEN_W, 22)) {
                gallerySel[idx] = !gallerySel[idx];
                drawGalleryScreen();
                return;
            }
        } else {
            // LD button
            if (rectHit(tx, ty, 144, ey + 1, 32, 20)) {
                if (galleryMode == 1) {
                    loadCYD(idx);
                    if (animFrameCount > 1) drawAnimScreen();
                    else drawMainScreen();
                } else {
                    loadFile(idx);
                    drawMainScreen();
                }
                return;
            }
            // RN (rename) button
            if (rectHit(tx, ty, 176, ey + 1, 32, 20)) {
                renameIdx = idx;
                strncpy(renameBuf, galleryFiles[idx], 15);
                renameBuf[15] = '\0';
                // Strip .BMP extension for editing if it's an image
                if (galleryMode == 0) {  // single file rename for images
                    int ln = strlen(renameBuf);
                    if (ln > 4 && strcasecmp(renameBuf + ln - 4, ".BMP") == 0) renameBuf[ln-4] = '\0';
                }
                renameCursor = strlen(renameBuf);
                drawRenameScreen();
                return;
            }
            // DEL button
            if (rectHit(tx, ty, 208, ey + 1, 32, 20)) {
                confirmFileIdx = idx;
                char msg[40];
                {
                    confirmAction = CA_DEL_FILE;
                    snprintf(msg, 40, "Delete %s?", galleryFiles[idx]);
                }
                drawConfirmScreen(msg);
                return;
            }
        }
    }

    // CIVPS row (row 3)
    int nav3Y = nav2Y + 24;
    if (ty >= nav3Y && ty < nav3Y + 22) {
        if (tx >= 0 && tx < 60) {
            // Import BG
            civpsMode = 2;
            civpsScanFiles(false);
            civpsPage = 0;
            drawCivpsScreen();
            return;
        }
        if (tx >= 60 && tx < 120) {
            // Import Pet
            civpsMode = 3;
            civpsScanFiles(true);
            civpsPage = 0;
            drawCivpsScreen();
            return;
        }
        if (tx >= 120 && tx < 180) {
            // Export BG
            civpsMode = 0;
            drawCivpsScreen();
            return;
        }
        if (tx >= 180 && tx < 240) {
            // Export Pet (need selection)
            civpsMode = 1;
            drawCivpsScreen();
            return;
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Confirm Screen
// ─────────────────────────────────────────────────────────────────────────────
void drawConfirmScreen(const char *msg) {
    currentScreen = SCR_CONFIRM;
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082);
    tft.setTextSize(1);
    tft.setCursor(10, 100);
    tft.println(msg);
    drawButtonRect(20,  200, 90, 40, C_GREEN, C_BLACK, "YES");
    drawButtonRect(130, 200, 90, 40, C_RED,   C_WHITE, "NO");
}

void handleConfirmTouch(int tx, int ty) {
    bool yes = rectHit(tx, ty, 20, 200, 90, 40);
    bool no  = rectHit(tx, ty, 130, 200, 90, 40);
    if (!yes && !no) return;

    if (yes) {
        switch (confirmAction) {
            case CA_NEW:
            case CA_CLR:
                undoPush();
                clearCanvas(C_WHITE);
                break;
            case CA_DEL_FILE:
                if (sdOK && confirmFileIdx >= 0 && confirmFileIdx < galleryCount) {
                    char path[20];
                    snprintf(path, 20, "/%s", galleryFiles[confirmFileIdx]);
                    SD.remove(path);
                    countFiles();
                    updateStatusCounts();
                }
                break;
            case CA_DEL_ANIM:
                // Delete all ANMnnn_ff.BMP frames for this sequence
                if (sdOK && confirmFileIdx >= 0 && confirmFileIdx < galleryCount) {
                    char path[20];
                    for (int ff = 0; ff < MAX_FRAMES; ff++) {
                        snprintf(path, 20, "/%s_%02d.BMP", galleryFiles[confirmFileIdx], ff);
                        SD.remove(path);  // silently ignores if not found
                    }
                    countFiles();
                    updateStatusCounts();
                }
                break;
            case CA_BATCH_DEL:
                // Delete all selected items
                if (sdOK) {
                    for (int i = 0; i < galleryCount; i++) {
                        if (!gallerySel[i]) continue;
                        {
                            char path[20];
                            snprintf(path, 20, "/%s", galleryFiles[i]);
                            SD.remove(path);
                        }
                    }
                    countFiles();
                    updateStatusCounts();
                }
                break;
        }
    }

    if ((confirmAction == CA_DEL_FILE || confirmAction == CA_BATCH_DEL) && yes) {
        galleryPage = 0;
        gallerySelMode = false;
        if (galleryMode == 0) scanFiles(); else scanCYDs();
        drawGalleryScreen();
    } else {
        drawMainScreen();
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Rename Screen — simple on-screen keyboard for renaming files/anims
// ─────────────────────────────────────────────────────────────────────────────
static const char *kbRows[] = {
    "ABCDEFGHIJ",
    "KLMNOPQRST",
    "UVWXYZ0123",
    "456789_-  "
};
#define KB_ROWS 4
#define KB_COLS 10
#define KB_KEY_W 24
#define KB_KEY_H 28
#define KB_START_Y 100

void drawRenameScreen() {
    currentScreen = SCR_RENAME;
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082);
    tft.setTextSize(1);
    tft.setCursor(4, 4);
    { const char *rnLbl[] = {"RENAME IMAGE","RENAME CYD"}; tft.print(rnLbl[galleryMode]); }

    // Current name display
    tft.fillRect(10, 30, 220, 30, 0x2104);
    tft.drawRect(10, 30, 220, 30, C_YELLOW);
    tft.setTextColor(C_WHITE, 0x2104);
    tft.setTextSize(2);
    tft.setCursor(14, 37);
    tft.print(renameBuf);
    // Cursor indicator
    int curX = 14 + renameCursor * 12;
    tft.drawFastVLine(curX, 35, 20, C_YELLOW);
    tft.setTextSize(1);

    // Original name
    tft.setTextColor(C_GRAY, 0x1082);
    tft.setCursor(10, 68);
    tft.printf("Was: %s", galleryFiles[renameIdx]);

    // Keyboard
    for (int r = 0; r < KB_ROWS; r++) {
        int y = KB_START_Y + r * KB_KEY_H;
        for (int c = 0; c < KB_COLS; c++) {
            char ch = kbRows[r][c];
            if (ch == ' ') continue;
            int x = c * KB_KEY_W;
            char lbl[2] = {ch, 0};
            drawButtonRect(x, y, KB_KEY_W, KB_KEY_H, 0x4208, C_WHITE, lbl);
        }
    }

    // Action buttons
    int abY = KB_START_Y + KB_ROWS * KB_KEY_H + 4;
    drawButtonRect(0,   abY, 60, 28, 0x4208, C_RED,    "BKSP");
    drawButtonRect(60,  abY, 60, 28, C_GREEN, C_BLACK,  "OK");
    drawButtonRect(120, abY, 60, 28, 0x4208, C_WHITE,   "CANCEL");
    drawButtonRect(180, abY, 60, 28, 0x4208, C_ORANGE,  "CLR");
}

void handleRenameTouch(int tx, int ty) {
    int abY = KB_START_Y + KB_ROWS * KB_KEY_H + 4;

    // Keyboard
    for (int r = 0; r < KB_ROWS; r++) {
        int y = KB_START_Y + r * KB_KEY_H;
        if (ty >= y && ty < y + KB_KEY_H) {
            int c = tx / KB_KEY_W;
            if (c >= 0 && c < KB_COLS) {
                char ch = kbRows[r][c];
                if (ch != ' ' && renameCursor < 11) {  // max 11 chars for 8.3 name safety
                    renameBuf[renameCursor++] = ch;
                    renameBuf[renameCursor] = '\0';
                    drawRenameScreen();
                }
            }
            return;
        }
    }

    // Action buttons
    if (rectHit(tx, ty, 0, abY, 60, 28)) {
        // BKSP
        if (renameCursor > 0) { renameBuf[--renameCursor] = '\0'; drawRenameScreen(); }
        return;
    }
    if (rectHit(tx, ty, 180, abY, 60, 28)) {
        // CLR
        renameBuf[0] = '\0'; renameCursor = 0; drawRenameScreen();
        return;
    }
    if (rectHit(tx, ty, 120, abY, 60, 28)) {
        // CANCEL
        galleryPage = 0;
        if (galleryMode == 0) scanFiles(); else scanCYDs();
        drawGalleryScreen();
        return;
    }
    if (rectHit(tx, ty, 60, abY, 60, 28)) {
        // OK — perform rename
        if (renameCursor == 0) return;  // can't rename to empty
        if (sdOK && renameIdx >= 0 && renameIdx < galleryCount) {
            if (0) {
                // (old anim rename removed)
                // renameBuf is the new prefix (up to 6 chars)
                char newPfx[7]; strncpy(newPfx, renameBuf, 6); newPfx[6] = '\0';
                for (int ff = 0; ff < MAX_FRAMES; ff++) {
                    char oldP[20], newP[20];
                    snprintf(oldP, 20, "/%s_%02d.BMP", galleryFiles[renameIdx], ff);
                    snprintf(newP, 20, "/%s_%02d.BMP", newPfx, ff);
                    if (SD.exists(oldP)) SD.rename(oldP, newP);
                }
            } else {
                // Rename PAINT*.BMP → newname.BMP
                char oldP[20], newP[20];
                snprintf(oldP, 20, "/%s", galleryFiles[renameIdx]);
                snprintf(newP, 20, "/%s.BMP", renameBuf);
                if (SD.exists(oldP)) SD.rename(oldP, newP);
            }
            updateStatusCounts();
        }
        galleryPage = 0;
        if (galleryMode == 0) scanFiles(); else scanCYDs();
        drawGalleryScreen();
        return;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// BMP Save / Load
// ─────────────────────────────────────────────────────────────────────────────
// BMP is stored bottom-up; rows padded to 4-byte boundary.
// 200*3 = 600 bytes per row — already a multiple of 4, so no padding.

void saveFile() {
    if (!sdOK || !canvas) return;
    // Find next free filename PAINT_NNN.bmp
    char path[20];
    for (int n = 0; n < 1000; n++) {
        snprintf(path, 20, "/PAINT%03d.BMP", n);
        if (!SD.exists(path)) break;
    }

    File f = SD.open(path, FILE_WRITE);
    if (!f) return;

    uint32_t rowStride = CANVAS_W * 3;  // 600, multiple of 4
    uint32_t dataSize  = rowStride * CANVAS_H;
    uint32_t fileSize  = 54 + dataSize;

    // BMP file header (14 bytes)
    uint8_t hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = fileSize & 0xFF; hdr[3] = (fileSize >> 8) & 0xFF;
    hdr[4] = (fileSize >> 16) & 0xFF; hdr[5] = (fileSize >> 24) & 0xFF;
    hdr[10] = 54; // pixel data offset
    // DIB header (40 bytes)
    hdr[14] = 40; // header size
    hdr[18] = CANVAS_W & 0xFF; hdr[19] = (CANVAS_W >> 8) & 0xFF;
    hdr[22] = CANVAS_H & 0xFF; hdr[23] = (CANVAS_H >> 8) & 0xFF;
    hdr[26] = 1;   // color planes
    hdr[28] = 24;  // bits per pixel
    hdr[34] = dataSize & 0xFF; hdr[35] = (dataSize >> 8) & 0xFF;
    hdr[36] = (dataSize >> 16) & 0xFF; hdr[37] = (dataSize >> 24) & 0xFF;
    f.write(hdr, 54);

    // Write rows bottom-up
    for (int row = CANVAS_H - 1; row >= 0; row--) {
        for (int col = 0; col < CANVAS_W; col++) {
            uint16_t c = canvasGet(col, row);
            uint8_t r, g, b;
            rgb565to888(c, r, g, b);
            rowBuf[col * 3 + 0] = b;
            rowBuf[col * 3 + 1] = g;
            rowBuf[col * 3 + 2] = r;
        }
        f.write(rowBuf, rowStride);
    }
    f.close();
    countFiles();
    updateStatusCounts();
    setStatus("Saved OK");
}

void loadFile(int idx) {
    if (!sdOK || idx < 0 || idx >= galleryCount) return;
    undoClearAll(); redoClearAll();
    char path[20];
    snprintf(path, 20, "/%s", galleryFiles[idx]);
    File f = SD.open(path);
    if (!f) return;

    // Read and validate BMP header
    uint8_t hdr[54];
    if (f.read(hdr, 54) != 54 || hdr[0] != 'B' || hdr[1] != 'M') {
        f.close(); setStatus("Not a valid BMP"); return;
    }
    uint32_t dataOffset = hdr[10] | (hdr[11]<<8) | (hdr[12]<<16) | (hdr[13]<<24);
    int32_t bmpW = (int32_t)(hdr[18] | (hdr[19]<<8) | (hdr[20]<<16) | (hdr[21]<<24));
    int32_t bmpH = (int32_t)(hdr[22] | (hdr[23]<<8) | (hdr[24]<<16) | (hdr[25]<<24));
    uint16_t bpp = hdr[28] | (hdr[29]<<8);

    if (bpp != 24) {
        f.close(); setStatus("Need 24-bit BMP"); return;
    }
    if (bmpW != CANVAS_W || abs(bmpH) != CANVAS_H) {
        f.close();
        char msg[32]; snprintf(msg, 32, "Need %dx%d BMP", CANVAS_W, CANVAS_H);
        setStatus(msg); return;
    }

    // BMP row stride is padded to 4-byte boundary
    uint32_t rowStride = ((bmpW * 3) + 3) & ~3;
    bool bottomUp = (bmpH > 0);
    f.seek(dataOffset);

    for (int i = 0; i < CANVAS_H; i++) {
        int row = bottomUp ? (CANVAS_H - 1 - i) : i;
        if (f.read(rowBuf, rowStride) != (int)rowStride) break;
        for (int col = 0; col < CANVAS_W; col++) {
            uint8_t b = rowBuf[col * 3 + 0];
            uint8_t g = rowBuf[col * 3 + 1];
            uint8_t r = rowBuf[col * 3 + 2];
            canvasSet(col, row, rgb888to565(r, g, b));
        }
    }
    f.close();
    setStatus("Image loaded");
}

// ─────────────────────────────────────────────────────────────────────────────
// CIVPS Integration — Export/Import pet sprites and backgrounds
// Compatible with CustomPet CYD3e file formats:
//   Pet sprites: /cp_b{box}_s{slot}.spr  — raw 16x16 uint16_t RGB565 (512 bytes)
//   Backgrounds: /cp_bg_{idx}.dat        — raw 32x32 uint16_t RGB565 (2048 bytes)
//   Transparent pixel in CIVPS = 0x1082 (C_BG)
// ─────────────────────────────────────────────────────────────────────────────

#define CIVPS_BG_W    32
#define CIVPS_BG_H    32
#define CIVPS_SPR_W   16
#define CIVPS_SPR_H   16

#define CIVPS_MAX_BGS   64
#define CIVPS_MAX_BOXES 20
#define CIVPS_SLOTS     9
#define CIVPS_NM        12
#define CIVPS_BG_NONE   0xFF

#define CIVPS_MMAG      0x4D535435u  // "MST5"
#define CIVPS_MMAG_OLD4  0x4D535434u  // "MST4"
#define CIVPS_MMAG_OLD3  0x4D535433u  // "MST3"
#define CIVPS_SMAG      0x43505434u  // "CPT4"

// Must match CIVPS struct layout so /cp_mas.dat stays compatible.
struct CivpsMaster {
    uint32_t mag;
    uint8_t  aSlot;
    uint8_t  aBox;
    uint8_t  nBoxes;
    uint16_t created;
    uint16_t spent;
    uint16_t occ[CIVPS_MAX_BOXES]; // bitmask per box
    uint8_t  actBG;
    uint8_t  bgOcc;                // bitmask of BG slots with saved data
};

// Minimal /cp_b{box}_s{slot}.sav record for CIVPS to recognize a new slot.
struct CivpsPetSave {
    uint32_t mag;
    uint32_t pts;
    uint16_t iLv, tLv;
    uint8_t  ulE, ulA, eqA;
    uint8_t  walkMode;
    char     nm[CIVPS_NM + 1];
    uint32_t sCnt, pSec;
};


// NOTE (Arduino .ino): avoid using CivpsMaster in function signatures,
// because the Arduino prototype generator may emit prototypes before the struct
// definition and break compilation. We pass raw buffers instead.

static void civpsMasDefaultBuf(uint8_t *out, size_t outLen) {
    if (!out || outLen == 0) return;
    CivpsMaster m;
    memset(&m, 0, sizeof(m));
    m.mag    = CIVPS_MMAG;
    m.aSlot  = 0;
    m.aBox   = 0;
    m.nBoxes = 1;
    m.created = 0;
    m.spent   = 0;
    for (int i = 0; i < CIVPS_MAX_BOXES; i++) m.occ[i] = 0;
    m.actBG = CIVPS_BG_NONE;
    m.bgOcc = 0;

    size_t n = outLen < sizeof(m) ? outLen : sizeof(m);
    memcpy(out, &m, n);
    if (outLen > sizeof(m)) memset(out + sizeof(m), 0, outLen - sizeof(m));
}

// Returns true only if a valid /cp_mas.dat was loaded. Either way, fills defaults first.
static bool civpsLoadMasBuf(uint8_t *out, size_t outLen) {
    civpsMasDefaultBuf(out, outLen);
    if (!sdOK) return false;
    if (!SD.exists("/cp_mas.dat")) return false;

    File f = SD.open("/cp_mas.dat", FILE_READ);
    if (!f) return false;

    CivpsMaster t;
    memset(&t, 0, sizeof(t));
    t.actBG = CIVPS_BG_NONE;

    size_t want = sizeof(t);
    size_t have = (size_t)f.size();
    if (have > want) have = want;
    size_t got = f.read((uint8_t*)&t, have);
    (void)got;
    f.close();

    if (t.mag != CIVPS_MMAG && t.mag != CIVPS_MMAG_OLD4 && t.mag != CIVPS_MMAG_OLD3) {
        return false;
    }

    // Normalize fields for current version.
    t.mag = CIVPS_MMAG;
    if (t.nBoxes < 1) t.nBoxes = 1;
    if (t.nBoxes > CIVPS_MAX_BOXES) t.nBoxes = CIVPS_MAX_BOXES;
    if (t.aBox >= t.nBoxes) t.aBox = 0;
    if (t.aSlot >= CIVPS_SLOTS) t.aSlot = 0;
    if (t.actBG != CIVPS_BG_NONE && t.actBG >= CIVPS_MAX_BGS) t.actBG = CIVPS_BG_NONE;

    size_t n = outLen < sizeof(t) ? outLen : sizeof(t);
    memcpy(out, &t, n);
    if (outLen > sizeof(t)) memset(out + sizeof(t), 0, outLen - sizeof(t));
    return true;
}

static bool civpsSaveMasBuf(const uint8_t *buf, size_t len) {
    if (!sdOK) return false;
    if (!buf) return false;

    if (SD.exists("/cp_mas.dat")) SD.remove("/cp_mas.dat");
    File f = SD.open("/cp_mas.dat", FILE_WRITE);
    if (!f) return false;

    size_t n = len < sizeof(CivpsMaster) ? len : sizeof(CivpsMaster);
    f.write((const uint8_t*)buf, n);
    f.flush();
    f.close();
    return true;
}
static bool civpsMarkBgOcc(uint8_t idx) {
    // Legacy compatibility only: /cp_mas.dat contains an 8-bit bgOcc bitmask.
    // We now enumerate backgrounds by SD.exists("/cp_bg_N.dat"), so bgOcc is not required.
    // Still, if idx is 0..7 we set the bit to keep older builds happy.
    CivpsMaster m;
    civpsLoadMasBuf((uint8_t*)&m, sizeof(m)); // defaults if missing/invalid
    if (idx < 8) m.bgOcc |= (1u << idx);
    return civpsSaveMasBuf((const uint8_t*)&m, sizeof(m));
}

static bool civpsEnsurePetSlot(uint8_t box, uint8_t slot) {
    if (box >= CIVPS_MAX_BOXES || slot >= CIVPS_SLOTS) return false;

    // Ensure .sav exists (CIVPS expects it to show the slot in the UI).
    char savPath[24];
    snprintf(savPath, 24, "/cp_b%u_s%u.sav", box, slot);
    if (!SD.exists(savPath)) {
        CivpsPetSave ps;
        memset(&ps, 0, sizeof(ps));
        ps.mag = CIVPS_SMAG;
        ps.pts = 0;
        ps.iLv = 1;
        ps.tLv = 1;
        ps.ulE = 0x01;
        ps.ulA = 0x01;
        ps.eqA = 0;
        ps.walkMode = 0;
        memset(ps.nm, 0, sizeof(ps.nm));
        // Keep it short and safe (<=12 chars).
        snprintf(ps.nm, sizeof(ps.nm), "PAINT_S%u", slot);
        ps.sCnt = 0;
        ps.pSec = 0;

        File f = SD.open(savPath, FILE_WRITE);
        if (!f) return false;
        f.write((uint8_t*)&ps, sizeof(ps));
        f.flush();
        f.close();
    }

    // Mark slot as occupied in /cp_mas.dat so CIVPS lists it.
    CivpsMaster m;
    civpsLoadMasBuf((uint8_t*)&m, sizeof(m));
    if (m.nBoxes < (uint8_t)(box + 1)) m.nBoxes = (uint8_t)(box + 1);
    m.occ[box] |= (1 << slot);
    // Do NOT change active box/slot — just make it visible.
    return civpsSaveMasBuf((const uint8_t*)&m, sizeof(m));
}

static void civpsToast(const char *msg) {
    if ((int)currentScreen != CIVPS_SCR) return;
    // Small message area above the bottom buttons
    tft.fillRect(0, 268, 240, 22, TFT_BLACK);
    tft.setTextSize(1);
    tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    tft.setCursor(10, 274);
    tft.print(msg);
}

static bool civpsGetCapture16(int &x0, int &y0) {
    // For exports, we treat the 12.5× zoom mode as a 16×16 "pixel editor".
    // Export is simply a capture of the current zoom viewport.
    if (!(zoomLevel > 0 && zoomVW == CIVPS_SPR_W && zoomVH == CIVPS_SPR_H)) {
        setStatus("Use 12.5 zoom");
        civpsToast("Go to 12.5X zoom, pan to 16x16, then export.");
        return false;
    }
    x0 = zoomVX;
    y0 = zoomVY;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 > CANVAS_W - CIVPS_SPR_W) x0 = CANVAS_W - CIVPS_SPR_W;
    if (y0 > CANVAS_H - CIVPS_SPR_H) y0 = CANVAS_H - CIVPS_SPR_H;
    return true;
}



// ── Export canvas as CIVPS background (downsample 200x200 → 32x32) ─────────
bool civpsExportBG(uint8_t bgIdx) {
    if (!sdOK || bgIdx >= CIVPS_MAX_BGS) return false;

    int x0, y0;
    if (!civpsGetCapture16(x0, y0)) return false;

    char path[24];
    snprintf(path, 24, "/cp_bg_%u.dat", bgIdx);
    if (SD.exists(path)) SD.remove(path);
    File f = SD.open(path, FILE_WRITE);
    if (!f) { setStatus("SD write fail"); civpsToast("SD write failed"); return false; }

    // CIVPS BGs are stored as 32×32, but the "chunky" aesthetic is 16×16.
    // We capture a 16×16 region (the 12.5× viewport) and expand it to 32×32
    // by replicating each pixel into a 2×2 block.
    uint16_t row[CIVPS_BG_W];
    for (int by = 0; by < CIVPS_BG_H; by++) {
        int sy = by >> 1;  // 0..15
        for (int bx = 0; bx < CIVPS_BG_W; bx++) {
            int sx = bx >> 1;  // 0..15
            row[bx] = canvasGet(x0 + sx, y0 + sy);
        }
        f.write((uint8_t *)row, CIVPS_BG_W * 2);
    }
    f.close();
    char msg[32]; snprintf(msg, 32, "BG(view)→%u", bgIdx + 1);
    // No master bitmask update needed: Pet BG picker enumerates by SD file presence.
setStatus(msg);
    return true;
}

// ── Export canvas view as CIVPS pet sprite (captures 16x16 @ 12.5× zoom) ──────────
// White pixels (0xFFFF) are converted to CIVPS transparent (0x1082)
bool civpsExportSprite(uint8_t box, uint8_t slot) {
    if (!sdOK || box >= 20 || slot >= 9) return false;

    int x0, y0;
    if (!civpsGetCapture16(x0, y0)) return false;

    char path[24];
    snprintf(path, 24, "/cp_b%u_s%u.spr", box, slot);
    if (SD.exists(path)) SD.remove(path);
    File f = SD.open(path, FILE_WRITE);
    if (!f) { setStatus("SD write fail"); civpsToast("SD write failed"); return false; }

    // Write raw RGB565 (16×16). CIVPS transparent pixel = 0x1082.
    uint16_t row[CIVPS_SPR_W];
    for (int y = 0; y < CIVPS_SPR_H; y++) {
        for (int x = 0; x < CIVPS_SPR_W; x++) {
            row[x] = canvasGet(x0 + x, y0 + y);
        }
        f.write((uint8_t *)row, CIVPS_SPR_W * 2);
    }
    f.close();
    char msg[32]; snprintf(msg, 32, "Spr(view)→S%u", slot);
    civpsEnsurePetSlot(box, slot);
    setStatus(msg);
    return true;
}

// ── Import CIVPS background onto canvas (upsample 32x32 → 200x200) ────────
void civpsImportBG(uint8_t bgIdx) {
    if (!sdOK || bgIdx >= CIVPS_MAX_BGS) return;
    char path[24];
    snprintf(path, 24, "/cp_bg_%u.dat", bgIdx);
    if (!SD.exists(path)) { setStatus("BG not found"); return; }
    File f = SD.open(path, FILE_READ);
    if (!f) return;

    uint16_t bgBuf[CIVPS_BG_W];  // one row at a time
    undoPush();

    for (int by = 0; by < CIVPS_BG_H; by++) {
        if (f.read((uint8_t *)bgBuf, CIVPS_BG_W * 2) != CIVPS_BG_W * 2) break;
        // Upsample this row across multiple canvas rows
        int cy0 = by * CANVAS_H / CIVPS_BG_H;
        int cy1 = (by + 1) * CANVAS_H / CIVPS_BG_H;
        for (int cy = cy0; cy < cy1 && cy < CANVAS_H; cy++) {
            for (int bx = 0; bx < CIVPS_BG_W; bx++) {
                int cx0 = bx * CANVAS_W / CIVPS_BG_W;
                int cx1 = (bx + 1) * CANVAS_W / CIVPS_BG_W;
            for (int cx = cx0; cx < cx1 && cx < CANVAS_W; cx++)
                    canvasSet(cx, cy, bgBuf[bx]);
            }
        }
    }
    f.close();
    pushCanvas();
    char msg[32]; snprintf(msg, 32, "Loaded cp_bg_%u", bgIdx);
    setStatus(msg);
}

// ── Import CIVPS pet sprite onto canvas at position (places 16x16) ─────────
void civpsImportSprite(uint8_t box, uint8_t slot, int destX, int destY) {
    if (!sdOK || box >= 20 || slot >= 9) return;
    char path[24];
    snprintf(path, 24, "/cp_b%u_s%u.spr", box, slot);
    if (!SD.exists(path)) { setStatus("Sprite not found"); return; }
    File f = SD.open(path, FILE_READ);
    if (!f) return;

    undoPush();
    uint16_t row[CIVPS_SPR_W];
    for (int y = 0; y < CIVPS_SPR_H; y++) {
        if (f.read((uint8_t *)row, CIVPS_SPR_W * 2) != CIVPS_SPR_W * 2) break;
        for (int x = 0; x < CIVPS_SPR_W; x++) {
            int cx = destX + x, cy = destY + y;
            if (cx < 0 || cx >= CANVAS_W || cy < 0 || cy >= CANVAS_H) continue;
            canvasSet(cx, cy, row[x]);
        }
    }
    f.close();
    pushCanvas();
    char msg[32]; snprintf(msg, 32, "Loaded b%u_s%u", box, slot);
    setStatus(msg);
}

// ── CIVPS file browser — list .spr and .dat files ──────────────────────────
#define CIVPS_MAX_FILES_X 32  // (already defined earlier)
char civpsFiles[CIVPS_MAX_FILES][24];
int civpsFileCount = 0;
int civpsPage = 0;
uint8_t civpsMode = 0;  // 0=export BG, 1=export sprite, 2=import BG, 3=import sprite
uint8_t civpsBgPage = 0; // export-BG page (8 slots/page)
// (civpsMode legend above)

void civpsScanFiles(bool sprites) {
    civpsFileCount = 0;
    File root = SD.open("/");
    if (!root) return;
    while (true) {
        File f = root.openNextFile();
        if (!f) break;
        if (!f.isDirectory()) {
            const char *nm = f.name();
            int len = strlen(nm);
            if (sprites) {
                // Match cp_b*_s*.spr
                if (len > 4 && strcasecmp(nm + len - 4, ".spr") == 0 &&
                    strncasecmp(nm, "cp_b", 4) == 0) {
                    if (civpsFileCount < CIVPS_MAX_FILES)
                        strncpy(civpsFiles[civpsFileCount++], nm, 23);
                }
            } else {
                // Match cp_bg_*.dat
                if (len > 4 && strcasecmp(nm + len - 4, ".dat") == 0 &&
                    strncasecmp(nm, "cp_bg_", 6) == 0) {
                    if (civpsFileCount < CIVPS_MAX_FILES)
                        strncpy(civpsFiles[civpsFileCount++], nm, 23);
                }
            }
        }
        f.close();
    }
    root.close();
}

// ── CIVPS Screen — simple file browser with export/import ──────────────────
void drawCivpsScreen() {
    currentScreen = (Screen)CIVPS_SCR;
    tft.fillScreen(TFT_BLACK);
    tft.setTextSize(2);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);

    const char *title = "";
    switch (civpsMode) {
        case 0: title = "Export BG"; break;
        case 1: title = "Export Sprite"; break;
        case 2: title = "Import BG"; break;
        case 3: title = "Import Sprite"; break;
    }
    tft.setCursor(10, 5); tft.print(title);

    tft.setTextSize(1);
    int y = 30;
    int perPage = 10;
    int startIdx = civpsPage * perPage;

    if (civpsMode <= 1) {
        // Export modes — show slot picker (0-7 for BG, box+slot for sprite)
        if (civpsMode == 0) {
            tft.setTextColor(TFT_WHITE, TFT_BLACK);
            tft.setCursor(10, y); tft.print("Save 16x16 view (12.5X) as BG:");
            y += 16;
            for (int s = 0; s < 8; s++) {
                int idx = civpsBgPage * 8 + s;
                if (idx >= CIVPS_MAX_BGS) break;

                int bx = 10 + (s % 4) * 56, by = y + (s / 4) * 36;
                char path[24]; snprintf(path, 24, "/cp_bg_%u.dat", idx);
                bool exists = SD.exists(path);
                uint16_t col = exists ? 0x4208 : 0x2104;

                tft.fillRoundRect(bx, by, 50, 30, 4, col);
                tft.drawRoundRect(bx, by, 50, 30, 4, TFT_CYAN);
                tft.setTextColor(TFT_WHITE, col);
                tft.setCursor(bx + 6, by + 8);
                tft.printf("BG %d", idx + 1);

                if (exists) {
                    tft.setTextColor(TFT_YELLOW, col);
                    tft.setCursor(bx + 6, by + 20);
                    tft.print("(ovr)");
                }
            }
        } else {
            // Export sprite — capture current 16x16 view (12.5× zoom)
            tft.setTextColor(TFT_WHITE, TFT_BLACK);
            tft.setCursor(10, y);
            tft.print("Use 12.5X zoom, then export view:");
            tft.setCursor(10, y + 14);
            tft.print("Saves current 16x16 viewport.");
            y += 28;

            // Simple: export to box 0, slots 0-8
            for (int s = 0; s < 9; s++) {
                int bx = 10 + (s % 5) * 46, by = y + (s / 5) * 32;
                char path[24]; snprintf(path, 24, "/cp_b0_s%u.spr", s);
                bool exists = SD.exists(path);
                uint16_t col = exists ? 0x4208 : 0x2104;
                tft.fillRoundRect(bx, by, 40, 26, 3, col);
                tft.drawRoundRect(bx, by, 40, 26, 3, TFT_MAGENTA);
                tft.setTextColor(TFT_WHITE, col);
                tft.setCursor(bx + 6, by + 8);
                tft.printf("S%d", s);
            }
        }
    } else {
        // Import modes — show found files
        tft.setTextColor(C_GRAY, TFT_BLACK);
        tft.setCursor(10, y);
        tft.printf("Found %d files:", civpsFileCount);
        y += 14;

        for (int i = startIdx; i < civpsFileCount && i < startIdx + perPage; i++) {
            int by = y + (i - startIdx) * 22;
            tft.fillRoundRect(8, by, 224, 20, 3, 0x2104);
            tft.drawRoundRect(8, by, 224, 20, 3, TFT_CYAN);
            tft.setTextColor(TFT_WHITE, 0x2104);
            tft.setCursor(14, by + 5);
            tft.print(civpsFiles[i]);
        }

        // Pagination
        if (civpsFileCount > perPage) {
            int pages = (civpsFileCount + perPage - 1) / perPage;
            tft.setTextColor(C_GRAY, TFT_BLACK);
            tft.setCursor(10, 280);
            tft.printf("Page %d/%d", civpsPage + 1, pages);
        }
    }

    // Bottom: BACK button
    tft.fillRoundRect(170, 294, 60, 22, 4, 0x4A69);
    tft.drawRoundRect(170, 294, 60, 22, 4, TFT_WHITE);
    tft.setTextColor(TFT_WHITE, 0x4A69);
    tft.setCursor(182, 299);
    tft.print("BACK");

    // Page nav for export BG
    if (civpsMode == 0) {
        int pages = (CIVPS_MAX_BGS + 7) / 8;
        if (pages > 1) {
            tft.fillRoundRect(10, 294, 30, 22, 3, 0x4A69);
            tft.setTextColor(TFT_WHITE, 0x4A69);
            tft.setCursor(17, 299); tft.print("<");
            tft.fillRoundRect(45, 294, 30, 22, 3, 0x4A69);
            tft.setTextColor(TFT_WHITE, 0x4A69);
            tft.setCursor(52, 299); tft.print(">");
            tft.setTextColor(C_GRAY, TFT_BLACK);
            tft.setCursor(82, 299);
            tft.printf("Pg %d/%d", civpsBgPage + 1, pages);
        }
    }

    // Page nav for import modes
    if (civpsMode >= 2 && civpsFileCount > 10) {
        tft.fillRoundRect(10, 294, 30, 22, 3, 0x4A69);
        tft.setTextColor(TFT_WHITE, 0x4A69);
        tft.setCursor(17, 299); tft.print("<");
        tft.fillRoundRect(45, 294, 30, 22, 3, 0x4A69);
        tft.setTextColor(TFT_WHITE, 0x4A69);
        tft.setCursor(52, 299); tft.print(">");
    }
}

void handleCivpsTouch(int tx, int ty) {
    // BACK button
    if (tx >= 170 && tx < 230 && ty >= 294) {
        drawMainScreen();
        return;
    }

    // Export BG page nav (< / >)
    if (civpsMode == 0 && ty >= 294) {
        int pages = (CIVPS_MAX_BGS + 7) / 8;
        if (tx >= 10 && tx < 40) {
            if (civpsBgPage > 0) { civpsBgPage--; drawCivpsScreen(); }
            return;
        }
        if (tx >= 45 && tx < 75) {
            if (civpsBgPage + 1 < pages) { civpsBgPage++; drawCivpsScreen(); }
            return;
        }
    }

    // Export BG — tap a slot button
    if (civpsMode == 0 && ty >= 46 && ty < 120) {
        for (int s = 0; s < 8; s++) {
            int idx = civpsBgPage * 8 + s;
            if (idx >= CIVPS_MAX_BGS) break;

            int bx = 10 + (s % 4) * 56, by = 46 + (s / 4) * 36;
            if (tx >= bx && tx < bx + 50 && ty >= by && ty < by + 30) {
                if (civpsExportBG((uint8_t)idx)) {
                    delay(500);
                    drawCivpsScreen();
                }
                return;
            }
        }
    }

    // Export sprite — tap a slot
    if (civpsMode == 1 && ty >= 58 && ty < 160) {
        for (int s = 0; s < 9; s++) {
            int bx = 10 + (s % 5) * 46, by = 58 + (s / 5) * 32;
            if (tx >= bx && tx < bx + 40 && ty >= by && ty < by + 26) {
                if (civpsExportSprite(0, s)) {
                    delay(500);
                    drawCivpsScreen();
                }
                return;
            }
        }
    }

    // Import — tap a file entry
    if (civpsMode >= 2) {
        int perPage = 10;
        int startIdx = civpsPage * perPage;
        int yBase = 44;
        for (int i = startIdx; i < civpsFileCount && i < startIdx + perPage; i++) {
            int by = yBase + (i - startIdx) * 22;
            if (tx >= 8 && tx < 232 && ty >= by && ty < by + 20) {
                if (civpsMode == 2) {
                    // Import BG — parse index from filename
                    int idx = 0;
                    sscanf(civpsFiles[i], "cp_bg_%d", &idx);
                    civpsImportBG(idx);
                    delay(300);
                    drawMainScreen();
                } else {
                    // Import sprite — parse box/slot, place at canvas center
                    int box = 0, slot = 0;
                    sscanf(civpsFiles[i], "cp_b%d_s%d", &box, &slot);
                    civpsImportSprite(box, slot,
                        CANVAS_W / 2 - CIVPS_SPR_W / 2,
                        CANVAS_H / 2 - CIVPS_SPR_H / 2);
                    delay(300);
                    drawMainScreen();
                }
                return;
            }
        }

        // Pagination
        if (civpsFileCount > perPage) {
            if (tx >= 10 && tx < 40 && ty >= 294) {
                if (civpsPage > 0) { civpsPage--; drawCivpsScreen(); }
                return;
            }
            if (tx >= 45 && tx < 75 && ty >= 294) {
                int pages = (civpsFileCount + perPage - 1) / perPage;
                if (civpsPage < pages - 1) { civpsPage++; drawCivpsScreen(); }
                return;
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────

// rleCompress — if dst is nullptr, dry-run: just count and return byte size.
// Otherwise encode into dst (must be at least the dry-run size).
// Returns 0 only if dstCap is too small (never happens in dry-run mode).
uint32_t rleCompress(const uint16_t *src, uint8_t *dst, uint32_t dstCap) {
    uint32_t n = CANVAS_W * CANVAS_H, out = 0, i = 0;
    while (i < n) {
        uint16_t pix = src[i];
        uint8_t cnt = 1;
        while (cnt < 255 && i + cnt < n && src[i + cnt] == pix) cnt++;
        if (dst) {
            if (out + 3 > dstCap) return 0;  // overflow (only possible if cap too small)
            dst[out]   = cnt;
            dst[out+1] = (uint8_t)(pix & 0xFF);
            dst[out+2] = (uint8_t)(pix >> 8);
        }
        out += 3;
        i += cnt;
    }
    return out;
}

void rleDecompress(const uint8_t *src, uint32_t srcLen, uint16_t *dst) {
    uint32_t out = 0, total = CANVAS_W * CANVAS_H;
    for (uint32_t i = 0; i + 2 < srcLen && out < total; i += 3) {
        uint8_t  cnt = src[i];
        uint16_t pix = (uint16_t)src[i+1] | ((uint16_t)src[i+2] << 8);
        uint32_t end = min((uint32_t)(out + cnt), total);
        while (out < end) dst[out++] = pix;
    }
    while (out < (uint32_t)(CANVAS_W * CANVAS_H)) dst[out++] = C_WHITE;
}

// ─────────────────────────────────────────────────────────────────────────────
// Animation System
// ─────────────────────────────────────────────────────────────────────────────

bool animCompressAndStore(int slot) {
    if (slot < 0 || slot >= MAX_FRAMES) return false;

    // Dry-run: count exact compressed size without allocating anything
    uint32_t sz = rleCompress(canvas, nullptr, 0);
    if (sz == 0 || sz > ANIM_MAX_RLE_BYTES) {
        Serial.printf("compress[%d]: size %lu exceeds cap\n", slot, (unsigned long)sz);
        return false;
    }

    // Allocate exactly the right size (no oversized temp buffer)
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        Serial.printf("compress[%d]: malloc(%lu) failed, heap=%d\n",
                      slot, (unsigned long)sz, (int)ESP.getFreeHeap());
        return false;
    }

    // Free old data ONLY after we know the new alloc succeeded
    if (animStore[slot].data) { free(animStore[slot].data); animStore[slot].data = nullptr; }

    rleCompress(canvas, buf, sz);
    animStore[slot].data = buf;
    animStore[slot].size = sz;
    Serial.printf("compress[%d]: %lu bytes, heap=%d\n", slot, (unsigned long)sz, (int)ESP.getFreeHeap());
    return true;
}

void animLoadFromStore(int slot) {
    if (slot < 0 || slot >= MAX_FRAMES) return;
    if (!animStore[slot].data) {
        for (int p = 0; p < CANVAS_W * CANVAS_H; p++) canvas[p] = C_WHITE;
    } else {
        rleDecompress(animStore[slot].data, animStore[slot].size, canvas);
    }
}

void animCommitFrame() {
    // Compress canvas into current frame's slot so it's safely stored
    // (called before entering SCR_ANIM so all frames are in animStore)
    if (animFrameCount > 1 || animCurFrame > 0) animCompressAndStore(animCurFrame);
}

void animSyncToFrame(int idx) {
    if (idx < 0 || idx >= animFrameCount || idx == animCurFrame) return;
    // Compress current frame — if this fails, abort (current frame stays live, nothing lost)
    if (!animCompressAndStore(animCurFrame)) {
        // Show brief error and stay on current frame
        tft.fillRect(40, 274, 160, 22, C_RED);
        tft.setTextColor(C_WHITE, C_RED); tft.setTextSize(1);
        tft.setCursor(44, 281); tft.print("SAVE FAIL - STAY");
        delay(800);
        return;
    }
    // Load target frame into canvas
    animLoadFromStore(idx);
    // Target slot data is now live in canvas — free the store copy to reclaim memory
    if (animStore[idx].data) { free(animStore[idx].data); animStore[idx].data = nullptr; animStore[idx].size = 0; }
    animCurFrame = idx;
}

void animAddFrame() {
    if (animFrameCount >= MAX_FRAMES) {
        tft.fillRect(80, 274, 80, 22, C_RED);
        tft.setTextColor(C_WHITE, C_RED); tft.setTextSize(1);
        tft.setCursor(84, 281); tft.print("MAX FRAMES"); delay(800); return;
    }
    if (!animCompressAndStore(animCurFrame)) {
        tft.fillRect(60, 274, 120, 22, C_RED);
        tft.setTextColor(C_WHITE, C_RED); tft.setTextSize(1);
        tft.setCursor(64, 281); tft.print("COMPRESS FAIL"); delay(800); return;
    }
    int insertAt = animCurFrame + 1;
    // Shift slots upward
    for (int i = animFrameCount; i > insertAt; i--) animStore[i] = animStore[i-1];
    // Copy compressed current frame into insertAt
    uint32_t srcSz = animStore[animCurFrame].size;
    animStore[insertAt].data = nullptr; animStore[insertAt].size = 0;
    if (animStore[animCurFrame].data && srcSz > 0) {
        uint8_t *copy = (uint8_t *)malloc(srcSz);
        if (copy) { memcpy(copy, animStore[animCurFrame].data, srcSz); animStore[insertAt].data = copy; animStore[insertAt].size = srcSz; }
    }
    animFrameCount++;
    // Load the new frame (which is a copy of the original) into canvas
    animLoadFromStore(insertAt);
    if (animStore[insertAt].data) { free(animStore[insertAt].data); animStore[insertAt].data = nullptr; animStore[insertAt].size = 0; }
    animCurFrame = insertAt;
    Serial.printf("addFrame: inserted at %d, count=%d, heap=%d\n", insertAt, animFrameCount, (int)ESP.getFreeHeap());
}

void animDeleteFrame() {
    if (animFrameCount <= 1) { clearCanvas(C_WHITE); return; }
    // Discard current frame (live in canvas — just abandon it)
    if (animStore[animCurFrame].data) { free(animStore[animCurFrame].data); animStore[animCurFrame].data = nullptr; animStore[animCurFrame].size = 0; }
    for (int i = animCurFrame; i < animFrameCount - 1; i++) animStore[i] = animStore[i+1];
    animStore[animFrameCount - 1].data = nullptr; animStore[animFrameCount - 1].size = 0;
    animFrameCount--;
    if (animCurFrame >= animFrameCount) animCurFrame = animFrameCount - 1;
    animLoadFromStore(animCurFrame);
    if (animStore[animCurFrame].data) { free(animStore[animCurFrame].data); animStore[animCurFrame].data = nullptr; animStore[animCurFrame].size = 0; }
}

void animMoveFrame(int from, int to) {
    if (from == to || from < 0 || from >= animFrameCount || to < 0 || to >= animFrameCount) return;
    // The current live frame (animCurFrame) is in canvas[], not in animStore.
    // We need to compress it first so all slots have data.
    animCompressAndStore(animCurFrame);

    // Extract the slot we're moving
    RleFrame moving = animStore[from];

    if (from < to) {
        // Shift everything between from+1..to down by one
        for (int i = from; i < to; i++) animStore[i] = animStore[i + 1];
    } else {
        // Shift everything between to..from-1 up by one
        for (int i = from; i > to; i--) animStore[i] = animStore[i - 1];
    }
    animStore[to] = moving;

    // Reload the frame that's now at 'to' position as the live frame
    animCurFrame = to;
    animLoadFromStore(animCurFrame);
    if (animStore[animCurFrame].data) { free(animStore[animCurFrame].data); animStore[animCurFrame].data = nullptr; animStore[animCurFrame].size = 0; }
}

void animSwapFrames(int a, int b) {
    if (a == b || a < 0 || a >= animFrameCount || b < 0 || b >= animFrameCount) return;
    // Compress live frame so all slots have data
    animCompressAndStore(animCurFrame);

    // Swap the RLE store entries
    RleFrame tmp = animStore[a];
    animStore[a] = animStore[b];
    animStore[b] = tmp;

    // Stay on whichever slot the current frame moved to
    if (animCurFrame == a) animCurFrame = b;
    else if (animCurFrame == b) animCurFrame = a;

    // Reload the live frame
    animLoadFromStore(animCurFrame);
    if (animStore[animCurFrame].data) { free(animStore[animCurFrame].data); animStore[animCurFrame].data = nullptr; animStore[animCurFrame].size = 0; }
}

void animDrawThumb(int fi, int sx, int sy, int tw, int th, bool hi) {
    if (fi < 0 || fi >= animFrameCount) { tft.fillRect(sx, sy, tw, th, 0x2104); return; }
    // Simple numbered box — no canvas preview
    uint16_t bg = hi ? 0x3186 : 0x2104;
    uint16_t border = hi ? C_YELLOW : C_DKGRAY;
    tft.fillRect(sx, sy, tw, th, bg);
    tft.drawRect(sx, sy, tw, th, border);
    if (hi) tft.drawRect(sx+1, sy+1, tw-2, th-2, border);
    // Frame number centred
    tft.setTextColor(hi ? C_YELLOW : C_GRAY, bg);
    tft.setTextSize(1);
    char num[4]; snprintf(num, 4, "%d", fi + 1);
    int tw2 = strlen(num) * 6;
    tft.setCursor(sx + (tw - tw2) / 2, sy + (th - 8) / 2);
    tft.print(num);
}

void animDrawFilmstrip() {
    tft.fillRect(0, ANIM_STRIP_Y, SCREEN_W, ANIM_THUMB_H + 4, 0x1082);
    int maxV = SCREEN_W / (ANIM_THUMB_W + 2);
    if (animCurFrame < animStripScroll) animStripScroll = animCurFrame;
    if (animCurFrame >= animStripScroll + maxV) animStripScroll = animCurFrame - maxV + 1;
    if (animStripScroll < 0) animStripScroll = 0;
    for (int v = 0; v < maxV; v++) {
        int fi = animStripScroll + v;
        if (fi >= animFrameCount) break;
        int sx = v * (ANIM_THUMB_W + 2) + 1;
        bool cur = (fi == animCurFrame);
        bool isSrc = (animOp != AOP_NONE && fi == animOpSrcFrame);
        animDrawThumb(fi, sx, ANIM_STRIP_Y + 2, ANIM_THUMB_W, ANIM_THUMB_H, cur || isSrc);
        // Draw colored border for source frame in MOVE/SWAP mode
        if (isSrc && !cur) {
            uint16_t bdrCol = (animOp == AOP_MOVE) ? C_YELLOW : C_MAGENTA;
            tft.drawRect(sx, ANIM_STRIP_Y + 2, ANIM_THUMB_W, ANIM_THUMB_H, bdrCol);
        }
    }
}

void drawAnimScreen() {
    // Note: do NOT call animStop() here — this is called mid-playback to refresh UI
    currentScreen = SCR_ANIM;
    tft.fillScreen(0x1082);
    tft.setTextColor(C_WHITE, 0x1082); tft.setTextSize(1);
    tft.setCursor(2, 4);
    tft.printf("ANIM F:%d/%d  %dfps", animCurFrame + 1, animFrameCount, animFPS);
    // Show MOVE/SWAP status if active
    if (animOp == AOP_MOVE) {
        tft.setTextColor(C_YELLOW, 0x1082);
        tft.setCursor(150, 4); tft.printf("MOV:%d", animOpSrcFrame + 1);
    } else if (animOp == AOP_SWAP) {
        tft.setTextColor(C_MAGENTA, 0x1082);
        tft.setCursor(150, 4); tft.printf("SWP:%d", animOpSrcFrame + 1);
    }

    // Canvas preview
    tft.startWrite();
    tft.setAddrWindow(CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H);
    tft.pushPixels(canvas, CANVAS_W * CANVAS_H);
    tft.endWrite();
    tft.drawRect(CANVAS_X-1, CANVAS_Y-1, CANVAS_W+2, CANVAS_H+2, C_WHITE);
    tft.fillRect(0, CANVAS_Y, CANVAS_X, CANVAS_H, 0x1082);
    tft.fillRect(220, CANVAS_Y, 20, CANVAS_H, 0x1082);
    animDrawFilmstrip();

    // Row 1 (y=248): nav + frame add/remove
    int r1 = 248;
    drawButtonRect(0,   r1, 34, 18, 0x4208, C_WHITE,  "|<");
    drawButtonRect(34,  r1, 34, 18, 0x4208, C_WHITE,  "<F");
    drawButtonRect(68,  r1, 34, 18, 0x4208, C_WHITE,  "F>");
    drawButtonRect(102, r1, 34, 18, 0x4208, C_WHITE,  ">|");
    drawButtonRect(136, r1, 36, 18, 0x4208, C_GREEN,  "+FRM");
    drawButtonRect(172, r1, 34, 18, 0x4208, C_RED,    "-FRM");
    // MOVE button
    { uint16_t bg = (animOp == AOP_MOVE) ? C_YELLOW : 0x4208;
      uint16_t fg = (animOp == AOP_MOVE) ? C_BLACK  : C_YELLOW;
      drawButtonRect(206, r1, 34, 18, bg, fg, "MOV"); }

    // Row 2 (y=268): SWAP + playback + fps
    int r2 = 268;
    { uint16_t bg = (animOp == AOP_SWAP) ? C_MAGENTA : 0x4208;
      uint16_t fg = (animOp == AOP_SWAP) ? C_BLACK   : C_MAGENTA;
      drawButtonRect(0, r2, 34, 18, bg, fg, "SWP"); }
    drawButtonRect(34,  r2, 40, 18, animPlaying ? C_GREEN : 0x4208, C_BLACK, animPlaying ? "STOP" : "PLAY");
    drawButtonRect(74,  r2, 20, 18, 0x4208, C_WHITE, "-");
    tft.fillRect(94, r2, 22, 18, 0x2104);
    tft.setTextColor(C_WHITE, 0x2104); tft.setTextSize(1);
    tft.setCursor(96, r2 + 5); tft.print(animFPS);
    drawButtonRect(116, r2, 20, 18, 0x4208, C_WHITE,  "+");
    // v24: ping-pong toggle
    drawButtonRect(136, r2, 34, 18, animPingPong ? C_CYAN : 0x4208,
                   animPingPong ? C_BLACK : C_CYAN, "PP");
    drawButtonRect(170, r2, 34, 18, 0x4208, C_YELLOW, "DRAW");
    drawButtonRect(204, r2, 36, 18, 0x4208, C_ORANGE, "SAVE");

    // Row 3 (y=288): help text for active ops
    int r3 = 288;
    if (animOp != AOP_NONE) {
        drawButtonRect(0, r3, 240, 14, 0x2104, C_WHITE,
            animOp == AOP_MOVE ? "Tap filmstrip dest to MOVE, or tap MOV to cancel"
                               : "Tap filmstrip frame to SWAP, or tap SWP to cancel");
    }
}

void handleAnimTouch(int tx, int ty) {
    int r1 = 248, r2 = 268;

    // During playback, only STOP responds
    if (animPlaying && !rectHit(tx, ty, 34, r2, 40, 18)) {
        animStop(); drawAnimScreen(); return;
    }

    // Filmstrip tap — normal nav, OR destination for MOVE/SWAP
    if (rectHit(tx, ty, 0, ANIM_STRIP_Y, SCREEN_W, ANIM_THUMB_H + 4)) {
        int fi = animStripScroll + tx / (ANIM_THUMB_W + 2);
        if (fi < 0 || fi >= animFrameCount) return;

        if (animOp == AOP_MOVE && animOpSrcFrame >= 0) {
            // Complete MOVE: move source frame to position fi
            animMoveFrame(animOpSrcFrame, fi);
            animOp = AOP_NONE; animOpSrcFrame = -1;
            drawAnimScreen();
            return;
        }
        if (animOp == AOP_SWAP && animOpSrcFrame >= 0) {
            // Complete SWAP
            if (fi != animOpSrcFrame) {
                animSwapFrames(animOpSrcFrame, fi);
            }
            animOp = AOP_NONE; animOpSrcFrame = -1;
            drawAnimScreen();
            return;
        }

        // Normal filmstrip nav
        if (fi != animCurFrame) { animSyncToFrame(fi); drawAnimScreen(); }
        return;
    }

    // Row 1: nav + frame ops + MOV
    if (rectHit(tx, ty, 0, r1, 240, 18)) {
        if      (rectHit(tx,ty,0,  r1,34,18)) { animOp=AOP_NONE; animSyncToFrame(0);                                          drawAnimScreen(); }
        else if (rectHit(tx,ty,34, r1,34,18)) { animOp=AOP_NONE; if(animCurFrame>0) animSyncToFrame(animCurFrame-1);          drawAnimScreen(); }
        else if (rectHit(tx,ty,68, r1,34,18)) { animOp=AOP_NONE; if(animCurFrame<animFrameCount-1) animSyncToFrame(animCurFrame+1); drawAnimScreen(); }
        else if (rectHit(tx,ty,102,r1,34,18)) { animOp=AOP_NONE; animSyncToFrame(animFrameCount-1);                           drawAnimScreen(); }
        else if (rectHit(tx,ty,136,r1,36,18)) { animOp=AOP_NONE; animAddFrame();    drawAnimScreen(); }
        // Note: DUP is handled via +FRM (it already copies current frame)
        else if (rectHit(tx,ty,172,r1,34,18)) { animOp=AOP_NONE; animDeleteFrame(); drawAnimScreen(); }
        else if (rectHit(tx,ty,206,r1,34,18)) {
            // MOV button — toggle move mode
            if (animOp == AOP_MOVE) {
                animOp = AOP_NONE; animOpSrcFrame = -1;
            } else {
                animOp = AOP_MOVE;
                animOpSrcFrame = animCurFrame;
            }
            drawAnimScreen();
        }
        return;
    }

    // Row 2: SWP + playback + controls
    if (rectHit(tx, ty, 0, r2, 240, 18)) {
        if (rectHit(tx,ty,0,r2,34,18)) {
            // SWP button — toggle swap mode
            if (animOp == AOP_SWAP) {
                animOp = AOP_NONE; animOpSrcFrame = -1;
            } else {
                animOp = AOP_SWAP;
                animOpSrcFrame = animCurFrame;
            }
            drawAnimScreen();
        }
        else if (rectHit(tx,ty,34,r2,40,18))  { animOp=AOP_NONE; if(animPlaying) animStop(); else animPlay(); drawAnimScreen(); }
        else if (rectHit(tx,ty,74,r2,20,18))  { if(animFPS>ANIM_FPS_MIN) animFPS--; drawAnimScreen(); }
        else if (rectHit(tx,ty,116,r2,20,18)) { if(animFPS<ANIM_FPS_MAX) animFPS++; drawAnimScreen(); }
        else if (rectHit(tx,ty,136,r2,34,18)) { animPingPong = !animPingPong; animPlayDir = 1; drawAnimScreen(); }
        else if (rectHit(tx,ty,170,r2,34,18)) { animOp=AOP_NONE; drawMainScreen(); }
        else if (rectHit(tx,ty,204,r2,36,18)) { animOp=AOP_NONE; saveCYD(); drawAnimScreen(); }
        return;
    }
}

void animPlay() {
    if (animFrameCount < 2) return;
    // Compress the live frame so ALL frames are in animStore for the playback loop
    animCompressAndStore(animCurFrame);
    // Playback loop reads directly from animStore without freeing slots,
    // so canvas just gets overwritten each tick. Start from frame 0.
    animCurFrame = 0;
    animLoadFromStore(0);
    animPlaying = true;
    // Set timestamp so first frame swap happens after 1 full interval
    animLastFrameTime = millis();
}

void animStop() { animPlaying = false; }

// ═══════════════════════════════════════════════════════════════════════════════
// CIVPS (Custom Idle Virtual Pet System) — FULL Integration into CYD Paint
// ═══════════════════════════════════════════════════════════════════════════════

// ── Screen Layout ───────────────────────────────────────────────────────────
#define PSW 240
#define PSH 320
#define PTH 24
#define PNH 40
#define PNY (PSH-PNH)
#define PCY2 PTH
#define PCH2 (PNY-PTH)

#define PBW 128
#define PBH 104
#define POVW PSW
#define POVH 36

// ── Colors ──────────────────────────────────────────────────────────────────
#define PC_BG  0x1082
#define PC_PNL 0x2104
#define PC_BTN 0x4A69
#define PC_BHI 0x6B4D
#define PC_BDI 0x3186
#define PC_TXT 0xFFFF
#define PC_DIM 0x9CF3
#define PC_ACC 0x07FF
#define PC_GLD 0xFEA0
#define PC_HP  0x07E0
#define PC_SD  0x001F
#define PC_ANG 0xF800
#define PC_HRT 0xF81F
#define PC_SLP 0x7BEF
#define PC_LCK 0x4208
#define PC_SHD 0x18C3
#define PC_STAR 0xFFE0

#define PPN 13
static const uint16_t petPal[PPN]={0x0000,0xFFFF,0xF800,0xFC00,0xFFE0,0x07E0,0x07FF,0x001F,0x780F,0xF81F,0x8200,0x7BEF,PC_BG};
static const char*petPNm[PPN]={"BLK","WHT","RED","ORG","YEL","GRN","CYN","BLU","PUR","PNK","BRN","GRY","CLR"};

#define SPW 16
#define SPH 16
#define PGP 12
#define PSLOTS 9
#define MAX_BOXES 20
#define PNM 12
#define SMAG 0x43505434
#define MMAG 0x4D535435
#define BOX_COST 5
#define MAX_BGS 64
#define BGW 32
#define BGH 32
#define BG_NONE 0xFF

struct PetSave{uint32_t mag;uint32_t pts;uint16_t iLv,tLv;uint8_t ulE,ulA,eqA;uint8_t walkMode;char nm[PNM+1];uint32_t sCnt,pSec;};
struct Master{uint32_t mag;uint8_t aSlot,aBox,nBoxes;uint16_t created,spent;uint16_t occ[MAX_BOXES];uint8_t actBG,bgOcc;};

static uint16_t pSpr[SPW*SPH];
static uint16_t pMiniS[PSLOTS][SPW*SPH];
static char pSNm[PSLOTS][PNM+1];
static uint16_t pBgPix[BGW*BGH];
static uint16_t pBgEdit[BGW*BGH];
static bool pBgLoaded=false;

#define PNEMO 6
#define PNAUR 6
#define PIDMS 1000
#define PEDUR 3000
#define PIDB 50
#define PTPB 30

struct PEmo{const char*n;uint16_t c;uint16_t cost;float m;bool b;};
struct PAur{const char*n;uint16_t cost;uint16_t c;float iB,tB;};
static const PEmo pEmos[PNEMO]={
  {"Happy",PC_HP,0,1.5f,1},{"Sad",PC_SD,100,0.8f,0},{"Angry",PC_ANG,200,2.0f,1},
  {"Love",PC_HRT,500,1.3f,1},{"Sleepy",PC_SLP,300,0.5f,0},{"Dance",PC_GLD,1000,3.0f,1}};
static const PAur pAurs[PNAUR]={
  {"None",0,0,0,0},{"Glow",100,PC_GLD,.05f,0},{"Sparkle",200,PC_TXT,0,.1f},
  {"Flame",500,PC_ANG,.1f,.05f},{"Frost",1500,0x867F,.15f,.15f},{"Rainbow",3000,PC_HRT,.25f,.25f}};

static PetSave pet;
static Master mas;
static uint8_t pCS=0, pCB=0;
static uint8_t pVB=0;
static unsigned long pLI=0,pLA=0,pSS=0;
static int8_t pAE=-1;static unsigned long pES=0;
static float pBP=0;static int16_t pBC=0,pBPv=0;
static float pAP=0;static uint8_t pAF=0,pBT=0;
static float pWP=0;static int16_t pWX=0,pWXP=0;
static bool pWF=false,pBF=false;
static int16_t ppbX=0,ppbY=0;
static int8_t pPE=-2;
static unsigned long pLT=0;
#define PTDEB 150
#define PMXPT 6
struct PPt{int16_t x,y;int8_t v;uint8_t l;};
static PPt pPts[PMXPT];static uint8_t pNP=0;

enum PScr:uint8_t{PS_INTRO=0,PS_EDITOR,PS_NAMER,PS_BGED,PS_MAIN,PS_EMOTES,PS_UPG,PS_AURAS,PS_MENU,PS_EDIT,PS_BOXES,PS_BGPICK};
static PScr pScr=PS_INTRO,pPS2=PS_INTRO;
static bool pDirty=true;static uint32_t pLP=0xFFFFFFFF;static bool pND=true;
static uint8_t pEdC=2;static bool pEdM=true;static uint8_t pEdT=0;
static char pNB[PNM+1];static uint8_t pNL=0;
static uint8_t pNWM=0;static bool pNIC=false;
static uint8_t pBES=0;static bool pBEN=false;static bool pBDM=false;
static uint16_t pECu=PC_ANG;static bool pEPM=false;
static uint8_t pCpR=31,pCpG=0,pCpB=0;
static uint8_t pBEL=0,pBDX=0,pBDY=0;
static uint8_t pBGPage=0; // BG picker page (8 slots per page)

static int8_t pClipPet=-1;static uint8_t pClipBox=0;static int8_t pClipBG=-1;

TFT_eSprite *petBuf=nullptr;
TFT_eSprite *ovlBuf=nullptr;

#define PPCY (PCY2+120)
#define PPSC 3
#define PNNB 5
struct PNB2{int16_t x,w;const char*l;PScr t;};
static const PNB2 pNvB[PNNB]={{0,48,"Emote",PS_EMOTES},{48,48,"Upgrd",PS_UPG},
  {96,48,"Aura",PS_AURAS},{144,48,"Edit",PS_EDIT},{192,48,"Menu",PS_MENU}};

// ── Helpers ─────────────────────────────────────────────────────────────────
float pIR(){float b=1+(pet.iLv-1)*.5f;if(pet.eqA>0&&pet.eqA<PNAUR)b*=(1+pAurs[pet.eqA].iB);return b;}
float pTV(){float b=1+(pet.tLv-1)*1.0f;if(pet.eqA>0&&pet.eqA<PNAUR)b*=(1+pAurs[pet.eqA].tB);return b;}
uint32_t pUC(uint16_t l,uint32_t b){return(uint32_t)(b*powf((float)l,1.5f));}
uint16_t pAS(){return mas.created>mas.spent?mas.created-mas.spent:0;}
void pCT(const char*t,int16_t y,uint8_t s,uint16_t c){
  tft.setTextSize(s);tft.setTextColor(c,PC_BG);tft.setCursor((PSW-(int16_t)strlen(t)*6*s)/2,y);tft.print(t);}
void pCTB(const char*t,int16_t y,uint8_t s,uint16_t c,uint16_t bg){
  tft.setTextSize(s);tft.setTextColor(c,bg);tft.setCursor((PSW-(int16_t)strlen(t)*6*s)/2,y);tft.print(t);}
void pBT2(const char*t,int16_t bx,int16_t by,int16_t bw,uint8_t s,uint16_t c,uint16_t bg){
  int16_t tw=(int16_t)strlen(t)*6*s;tft.setTextSize(s);tft.setTextColor(c,bg);tft.setCursor(bx+(bw-tw)/2,by);tft.print(t);}

// ── File I/O ────────────────────────────────────────────────────────────────
void pMkSav(uint8_t bx,uint8_t sl,char*b){snprintf(b,24,"/cp_b%u_s%u.sav",bx,sl);}
void pMkSpr(uint8_t bx,uint8_t sl,char*b){snprintf(b,24,"/cp_b%u_s%u.spr",bx,sl);}
void pMkBg(uint8_t i,char*b){snprintf(b,24,"/cp_bg_%u.dat",i);}
bool pSavBG(uint8_t i,const uint16_t*px){
  if(!sdOK||i>=MAX_BGS||!px) return false;
  char p[24]; pMkBg(i,p);
  if(SD.exists(p)) SD.remove(p);
  File f=SD.open(p,FILE_WRITE);
  if(!f) return false;
  f.write((uint8_t*)px,BGW*BGH*2);
  f.flush(); f.close();
  // Background existence is determined by SD file presence (not mas.bgOcc).
  return true;
}
bool pLdBG(uint8_t i,uint16_t*px){if(!sdOK||i>=MAX_BGS)return false;char p[24];pMkBg(i,p);if(!SD.exists(p))return false;File f=SD.open(p,FILE_READ);if(!f)return false;f.read((uint8_t*)px,BGW*BGH*2);f.close();return true;}
bool pDelBG(uint8_t i){
  if(!sdOK||i>=MAX_BGS) return false;
  char p[24]; pMkBg(i,p);
  if(SD.exists(p)) SD.remove(p);
  if(mas.actBG==i) mas.actBG=BG_NONE;
  pSavMas();
  return true;
}
static bool pBarBGSet = false; // forward decl for pLoadActBG
void pLoadActBG(){
  pBgLoaded=false;
  if(!sdOK) return;
  if(mas.actBG==BG_NONE || mas.actBG>=MAX_BGS) return;
  char p[24]; pMkBg(mas.actBG,p);
  if(!SD.exists(p)) return;
  if(pLdBG(mas.actBG,pBgPix)) pBgLoaded=true;
  pBarBGSet=false; // force bar color recalculation
}
uint16_t pBgCol(int16_t sx,int16_t sy){if(!pBgLoaded)return PC_BG;int16_t ry=sy-PCY2;uint8_t bx=(uint8_t)((uint32_t)sx*BGW/PSW);uint8_t by=(uint8_t)((uint32_t)ry*BGH/PCH2);if(bx>=BGW)bx=BGW-1;if(by>=BGH)by=BGH-1;return pBgPix[by*BGW+bx];}
bool pSavMas(){if(!sdOK)return false;mas.mag=MMAG;if(SD.exists("/cp_mas.dat"))SD.remove("/cp_mas.dat");File f=SD.open("/cp_mas.dat",FILE_WRITE);if(!f)return false;f.write((uint8_t*)&mas,sizeof(mas));f.flush();f.close();return true;}
bool pLdMas(){if(!sdOK||!SD.exists("/cp_mas.dat"))return false;File f=SD.open("/cp_mas.dat",FILE_READ);if(!f)return false;Master t;memset(&t,0,sizeof(t));t.actBG=BG_NONE;f.read((uint8_t*)&t,min((size_t)f.size(),sizeof(t)));f.close();if(t.mag!=MMAG&&t.mag!=0x4D535434&&t.mag!=0x4D535433)return false;mas=t;mas.mag=MMAG;if(mas.nBoxes<1)mas.nBoxes=1;if(mas.nBoxes>MAX_BOXES)mas.nBoxes=MAX_BOXES;if(mas.aBox>=mas.nBoxes)mas.aBox=0;if(mas.aSlot>=PSLOTS)mas.aSlot=0;if(mas.actBG!=BG_NONE&&mas.actBG>=MAX_BGS)mas.actBG=BG_NONE;return true;}
bool pSavSlot(uint8_t bx,uint8_t sl){if(!sdOK||bx>=MAX_BOXES||sl>=PSLOTS)return false;pet.pSec+=(millis()-pSS)/1000;pSS=millis();pet.sCnt++;pet.mag=SMAG;char p[24];pMkSav(bx,sl,p);if(SD.exists(p))SD.remove(p);File f=SD.open(p,FILE_WRITE);if(!f)return false;f.write((uint8_t*)&pet,sizeof(pet));f.flush();f.close();pMkSpr(bx,sl,p);if(SD.exists(p))SD.remove(p);f=SD.open(p,FILE_WRITE);if(!f)return false;f.write((uint8_t*)pSpr,sizeof(pSpr));f.flush();f.close();mas.occ[bx]|=(1<<sl);mas.aSlot=sl;mas.aBox=bx;pSavMas();return true;}
bool pLdSlot(uint8_t bx,uint8_t sl){if(!sdOK||bx>=MAX_BOXES||sl>=PSLOTS)return false;char p[24];pMkSav(bx,sl,p);if(!SD.exists(p))return false;File f=SD.open(p,FILE_READ);if(!f)return false;PetSave t;f.read((uint8_t*)&t,sizeof(t));f.close();if(t.mag!=SMAG&&t.mag!=0x43505433)return false;pet=t;if(pet.iLv<1)pet.iLv=1;if(pet.tLv<1)pet.tLv=1;if(pet.eqA>=PNAUR)pet.eqA=0;pMkSpr(bx,sl,p);if(!SD.exists(p))return false;f=SD.open(p,FILE_READ);if(!f)return false;f.read((uint8_t*)pSpr,sizeof(pSpr));f.close();pCS=sl;pCB=bx;return true;}
bool pSlotEx(uint8_t bx,uint8_t sl){if(bx>=MAX_BOXES)return false;return(mas.occ[bx]>>sl)&1;}
bool pLdPrev(uint8_t bx,uint8_t sl){if(!sdOK||!pSlotEx(bx,sl))return false;char p[24];pMkSav(bx,sl,p);File f=SD.open(p,FILE_READ);if(!f)return false;PetSave t;f.read((uint8_t*)&t,sizeof(t));f.close();if(t.mag!=SMAG&&t.mag!=0x43505433)return false;strncpy(pSNm[sl],t.nm,PNM);pSNm[sl][PNM]=0;pMkSpr(bx,sl,p);if(!SD.exists(p))return false;f=SD.open(p,FILE_READ);if(!f)return false;f.read((uint8_t*)pMiniS[sl],sizeof(pSpr));f.close();return true;}
bool pDelSlot(uint8_t bx,uint8_t sl){if(!sdOK||bx>=MAX_BOXES||sl>=PSLOTS)return false;char p[24];pMkSav(bx,sl,p);if(SD.exists(p))SD.remove(p);pMkSpr(bx,sl,p);if(SD.exists(p))SD.remove(p);mas.occ[bx]&=~(1<<sl);pSavMas();return true;}
void pInitPet(){pet.mag=SMAG;pet.pts=0;pet.iLv=1;pet.tLv=1;pet.ulE=0x01;pet.ulA=0x01;pet.eqA=0;pet.walkMode=0;memset(pet.nm,0,sizeof(pet.nm));strncpy(pet.nm,"PET",PNM);pet.sCnt=0;pet.pSec=0;}
void pInitSpr(){for(int i=0;i<SPW*SPH;i++)pSpr[i]=PC_BG;}
void pLoadBP(uint8_t bx){for(uint8_t i=0;i<PSLOTS;i++){memset(pSNm[i],0,PNM+1);if(pSlotEx(bx,i))pLdPrev(bx,i);}}

void pDrawSprAt(int16_t cx,int16_t cy,uint8_t sc,const uint16_t*d,bool flip=false){
  int16_t x0=cx-(SPW*sc)/2,y0=cy-(SPH*sc)/2;
  for(uint8_t py=0;py<SPH;py++)for(uint8_t px=0;px<SPW;px++){
    uint8_t sx=flip?(SPW-1-px):px;uint16_t c=d[py*SPW+sx];
    if(c!=PC_BG)tft.fillRect(x0+px*sc,y0+py*sc,sc,sc,c);}}

// ── petInit ─────────────────────────────────────────────────────────────────
void petInit(){mas.mag=MMAG;mas.aSlot=0;mas.aBox=0;mas.nBoxes=1;mas.created=0;mas.spent=0;mas.actBG=BG_NONE;mas.bgOcc=0;memset(mas.occ,0,sizeof(mas.occ));if(sdOK)pLdMas();pVB=mas.aBox;_petPtsPtr=&pet.pts;}

// ── Flicker-free rendering ──────────────────────────────────────────────────
void pDrawSprBuf(int16_t cx,int16_t cy,uint8_t sc,const uint16_t*d,bool flip=false){
  int16_t x0=cx-(SPW*sc)/2,y0=cy-(SPH*sc)/2;
  for(uint8_t py=0;py<SPH;py++)for(uint8_t px=0;px<SPW;px++){
    uint8_t sx=flip?(SPW-1-px):px;uint16_t c=d[py*SPW+sx];
    if(c!=PC_BG)petBuf->fillRect(x0+px*sc,y0+py*sc,sc,sc,c);}}

void pDrawAurBuf(int16_t cx,int16_t cy,bool f){
  if(pet.eqA==0)return;float t=pAP;
  switch(pet.eqA){
    case 1:if(!f){uint8_t r=30+(uint8_t)(sinf(t)*4);petBuf->drawCircle(cx,cy,r,PC_GLD);petBuf->drawCircle(cx,cy,r+1,PC_GLD);}break;
    case 2:if(f){for(int i=0;i<5;i++){float a=t+i*1.2566f;int16_t sx=cx+(int16_t)(cosf(a)*32),sy=cy+(int16_t)(sinf(a)*20);if(sy>0&&sy<PBH){petBuf->fillRect(sx-1,sy-1,3,3,PC_TXT);petBuf->drawPixel(sx,sy,PC_GLD);}}}break;
    case 3:if(!f){for(int i=0;i<6;i++){float ft2=fmodf(t*2+i*1.047f,6.2832f);int16_t fx=cx-18+i*7+(int16_t)(sinf(ft2)*3),fy=cy+20-(int16_t)(fmodf(ft2,3.14f)*8);if(fy>=0&&fy<PBH){petBuf->fillCircle(fx,fy,3,(i%2)?PC_ANG:PC_GLD);petBuf->fillCircle(fx,fy-3,2,PC_GLD);}}}break;
    case 4:if(f){for(int i=0;i<4;i++){float a=t*.5f+i*1.5708f;int16_t ix=cx+(int16_t)(cosf(a)*35),iy=cy+(int16_t)(sinf(a)*25);if(iy>0&&iy<PBH){petBuf->drawLine(ix-3,iy,ix+3,iy,0x867F);petBuf->drawLine(ix,iy-3,ix,iy+3,0x867F);petBuf->drawPixel(ix,iy,PC_TXT);}}}break;
    case 5:if(!f){uint16_t rc[]={PC_ANG,0xFC00,PC_GLD,PC_HP,PC_ACC,PC_SD,0x780F,PC_HRT};for(int i=0;i<8;i++){float a=t+i*0.7854f;int16_t rx=cx+(int16_t)(cosf(a)*34),ry=cy+(int16_t)(sinf(a)*22);if(ry>0&&ry<PBH)petBuf->fillCircle(rx,ry,3,rc[i]);}}break;}}

void pDrawVFXBuf(int16_t cx,int16_t cy){
  if(pAE<0)return;float t=pAP;int16_t ox,oy;
  switch(pAE){
    case 0:for(int i=0;i<3;i++){float a=t*1.5f+i*2.094f;ox=cx-20+(int16_t)(sinf(a)*18);oy=cy-20-(int16_t)(fmodf(a+i,3.14f)*6);if(oy>0&&oy<PBH){petBuf->fillCircle(ox,oy,2,PC_HP);petBuf->drawPixel(ox,oy,PC_TXT);}}break;
    case 1:for(int i=0;i<2;i++){float dr=fmodf(t*2+i*3.14f,6.2832f);ox=cx-8+i*16;oy=cy+12+(int16_t)(fmodf(dr,3.14f)*10);if(oy>0&&oy<PBH){petBuf->fillCircle(ox,oy,2,PC_SD);petBuf->fillCircle(ox,oy-2,1,PC_SD);}}break;
    case 2:for(int i=0;i<2;i++){float a=t+i*3.14f;int16_t sz=2+(int16_t)(sinf(a*3)*1);ox=cx-18+i*36;oy=cy-22;if(oy>0&&oy<PBH){petBuf->drawLine(ox-sz,oy-sz,ox+sz,oy+sz,PC_ANG);petBuf->drawLine(ox+sz,oy-sz,ox-sz,oy+sz,PC_ANG);}}break;
    case 3:for(int i=0;i<3;i++){float a=t+i*2.094f;ox=cx+(int16_t)(sinf(a)*22);oy=cy-10-(int16_t)(fmodf(t*1.5f+i*1.5f,6.2832f)/6.2832f*30);if(oy>0&&oy<PBH){petBuf->fillCircle(ox-2,oy,2,PC_HRT);petBuf->fillCircle(ox+2,oy,2,PC_HRT);petBuf->fillTriangle(ox-4,oy+1,ox+4,oy+1,ox,oy+5,PC_HRT);}}break;
    case 4:for(int i=0;i<3;i++){float zp=fmodf(t+i*1.5f,4.7f);ox=cx+10+i*8;oy=cy-18-(int16_t)(zp*5);if(oy>=0&&oy<PBH){uint8_t s=3+i*2;if(ox>=0&&oy>=0&&(ox+s)<PBW&&(oy+s)<PBH){petBuf->drawLine(ox,oy,ox+s,oy,PC_SLP);petBuf->drawLine(ox+s,oy,ox,oy+s,PC_SLP);petBuf->drawLine(ox,oy+s,ox+s,oy+s,PC_SLP);}}}break;
    case 5:for(int i=0;i<4;i++){float a=t*2+i*1.5708f;ox=cx+(int16_t)(cosf(a)*28);oy=cy-10+(int16_t)(sinf(a*2)*12);if(oy>0&&oy<PBH){uint16_t nc=(i%2)?PC_GLD:PC_HRT;petBuf->fillCircle(ox,oy,2,nc);petBuf->drawLine(ox+2,oy,ox+2,oy-6,nc);petBuf->drawPixel(ox+3,oy-6,nc);}}break;}}

void pFillPetBufBG(){
  if(!pBgLoaded){petBuf->fillSprite(PC_BG);return;}
  for(int16_t py=0;py<PBH;py++){int16_t sy=ppbY+py;int16_t ry=sy-PCY2;
    uint8_t by=(uint8_t)((uint32_t)ry*BGH/PCH2);if(by>=BGH)by=BGH-1;
    for(int16_t px=0;px<PBW;px++){int16_t sx=ppbX+px;
      uint8_t bx=(uint8_t)((uint32_t)sx*BGW/PSW);if(bx>=BGW)bx=BGW-1;
      petBuf->drawPixel(px,py,pBgPix[by*BGW+bx]);}}}

void pFillOvlBufBG(){
  if(!ovlBuf) return;
  if(!pBgLoaded){ovlBuf->fillSprite(PC_BG);return;}
  for(int16_t py=0;py<POVH;py++){uint8_t by=(uint8_t)((uint32_t)py*BGH/PCH2);if(by>=BGH)by=BGH-1;
    for(int16_t px=0;px<POVW;px++){uint8_t bx=(uint8_t)((uint32_t)px*BGW/PSW);if(bx>=BGW)bx=BGW-1;
      ovlBuf->drawPixel(px,py,pBgPix[by*BGW+bx]);}}}

void pFillRectBG(int16_t x,int16_t y,int16_t w,int16_t h){
  if(!pBgLoaded){tft.fillRect(x,y,w,h,PC_BG);return;}
  for(int16_t sy=y;sy<y+h;sy++){int16_t ry=sy-PCY2;uint8_t by=(uint8_t)((uint32_t)ry*BGH/PCH2);if(by>=BGH)by=BGH-1;
    for(int16_t sx=x;sx<x+w;sx++){uint8_t bx=(uint8_t)((uint32_t)sx*BGW/PSW);if(bx>=BGW)bx=BGW-1;
      tft.drawPixel(sx,sy,pBgPix[by*BGW+bx]);}}}

// Tile BG into the top bar region — use a semi-transparent dark tint over BG
void pFillRectTopBG(int16_t x,int16_t y,int16_t w,int16_t h){
  // Use a dark translucent look: just sample BG color and darken
  if(!pBgLoaded){tft.fillRect(x,y,w,h,PC_BG);return;}
  // Sample a few BG pixels and average for a tinted bar color
  uint16_t sample = pBgPix[0];
  // Darken: halve each RGB channel
  uint16_t r = ((sample >> 11) & 0x1F) >> 1;
  uint16_t g = ((sample >> 5) & 0x3F) >> 1;
  uint16_t b = (sample & 0x1F) >> 1;
  uint16_t dark = (r << 11) | (g << 5) | b;
  tft.fillRect(x,y,w,h,dark);
}

void pDrawFullBG(){
  if(!pBgLoaded){tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);return;}
  for(int by=0;by<BGH;by++){int16_t sy0=PCY2+(int16_t)((uint32_t)by*PCH2/BGH);int16_t sy1=PCY2+(int16_t)((uint32_t)(by+1)*PCH2/BGH);int16_t h=sy1-sy0;if(h<1)continue;
    for(int bx=0;bx<BGW;bx++){int16_t sx0=(int16_t)((uint32_t)bx*PSW/BGW);int16_t sx1=(int16_t)((uint32_t)(bx+1)*PSW/BGW);int16_t w=sx1-sx0;if(w<1)continue;
      tft.fillRect(sx0,sy0,w,h,pBgPix[by*BGW+bx]);}}}

void pDrawPetFull(){
  if(!petBuf)return;
  int16_t cx,cy;bool flip=false;
  if(pet.walkMode){cx=PSW/2+pWX;cy=PPCY;flip=pWF;}
  else{cx=PSW/2;cy=PPCY+pBC;flip=pBF;}
  ppbX=PSW/2-PBW/2;ppbY=PPCY-PBH/2;
  if(ppbX<0)ppbX=0;if(ppbY<PCY2)ppbY=PCY2;
  if(ppbX+PBW>PSW)ppbX=PSW-PBW;if(ppbY+PBH>PNY)ppbY=PNY-PBH;
  int16_t lx=cx-ppbX,ly=cy-ppbY;
  pFillPetBufBG();
  pDrawAurBuf(lx,ly,false);
  // Shop: Neon Outline — draw cyan rect behind pet sprite
  if(shopActive(SHOP_NEON_OUTLINE)){
    int16_t sr=PPSC*SPW/2+2,sb=PPSC*SPH/2+2;
    petBuf->drawRect(lx-sr,ly-sb,sr*2,sb*2,0x07FF);
    petBuf->drawRect(lx-sr-1,ly-sb-1,sr*2+2,sb*2+2,0x07FF);
  }
  pDrawSprBuf(lx,ly,PPSC,pSpr,flip);
  pDrawAurBuf(lx,ly,true);
  pDrawVFXBuf(lx,ly);
  // Shop: Golden Glow — orbiting gold sparkles
  if(shopActive(SHOP_GOLDEN_GLOW)){
    float gt=millis()*0.002f;
    for(int i=0;i<6;i++){
      float a=gt+i*1.047f;
      int16_t gx=lx+(int16_t)(cosf(a)*28),gy=ly+(int16_t)(sinf(a)*18);
      if(gx>1&&gx<PBW-1&&gy>1&&gy<PBH-1){
        petBuf->fillCircle(gx,gy,1,0xFEA0);
        petBuf->drawPixel(gx,gy,0xFFFF);
      }
    }
  }
  // Shop: Star Crown — yellow star above pet head
  if(shopActive(SHOP_STAR_CROWN)){
    int16_t sx=lx,sy=ly-PPSC*SPH/2-10;
    if(sy>2&&sy<PBH-6&&sx>4&&sx<PBW-4){
      petBuf->fillTriangle(sx,sy-6,sx-4,sy+2,sx+4,sy+2,0xFFE0);
      petBuf->fillTriangle(sx-5,sy-2,sx+5,sy-2,sx,sy+5,0xFFE0);
      petBuf->drawPixel(sx,sy-3,0xFFFF);
    }
  }
  pDrawPts();  // draw particles into petBuf before push
  petBuf->pushSprite(ppbX,ppbY);
}

void pDrawOvl(){
  // Lightweight, non-flickering emote banner (no extra sprite; no full redraw every frame).
  static int8_t lastAE = -127;
  static int16_t lastBW = -1;

  // If the main area was redrawn, force a banner redraw so it doesn't disappear.
  if(pDirty){ lastAE = -127; lastBW = -1; }

  if(pAE >= 0 && pAE < PNEMO){
    // Full redraw only when emote changes / starts
    if(lastAE != pAE){
      // Banner background — use BG tiles for transparency
      pFillRectBG(0, PCY2, PSW, POVH);

      const char *en = pEmos[pAE].n;

      tft.setTextSize(2);
      tft.setTextColor(pEmos[pAE].c);
      int16_t nx = (PSW - tft.textWidth(en)) / 2;
      if(nx < 0) nx = 0;
      tft.setCursor(nx, PCY2 + 4);
      tft.print(en);

      char bb[12];
      snprintf(bb, sizeof(bb), "x%.1f", pEmos[pAE].m);
      tft.setTextSize(1);
      tft.setTextColor(pEmos[pAE].b ? PC_HP : PC_SD);
      int16_t mx = (PSW - (int16_t)strlen(bb) * 6) / 2;
      if(mx < 0) mx = 0;
      tft.setCursor(mx, PCY2 + 22);
      tft.print(bb);

      lastBW = -1; // force bar redraw
    }

    // Update timer bar (small redraw only)
    unsigned long el = millis() - pES;
    float p = (float)el / (float)PEDUR;
    if(p > 1.0f) p = 1.0f;

    int16_t bw = (int16_t)((1.0f - p) * 100.0f + 0.5f);
    if(bw < 0) bw = 0;
    if(bw > 100) bw = 100;

    if(bw != lastBW){
      // Draw bar background once each change, then fill remaining
      tft.fillRect(70, PCY2 + 30, 100, 3, PC_BTN);
      if(bw > 0) tft.fillRect(70, PCY2 + 30, bw, 3, pEmos[pAE].c);
      lastBW = bw;
    }
  } else {
    // No emote active: ensure the pet name banner is drawn once
    if(lastAE != -1){
      pFillRectBG(0, PCY2, PSW, POVH);
      tft.setTextSize(2);
      tft.setTextColor(PC_GLD);
      int16_t nx=(PSW-(int16_t)strlen(pet.nm)*12)/2;
      if(nx < 0) nx = 0;
      tft.setCursor(nx, PCY2 + 6);
      tft.print(pet.nm);
      lastBW = -1;
    }
  }

  // Bottom helper text transitions (only on state changes)
  if(pAE < 0 && pPE != pAE){
    pFillRectBG(0, PNY-24, PSW, 14);
    pCT("Tap your pet!", PNY-22, 1, PC_DIM);
  } else if(pAE >= 0 && pPE < 0){
    pFillRectBG(0, PNY-24, PSW, 14);
  }

  pPE = pAE;
  lastAE = (pAE >= 0 && pAE < PNEMO) ? pAE : -1;
}



// ── Particles (rendered into petBuf for flicker-free display) ────────────────
void pSpP(int16_t x,int16_t y){PPt&p=pPts[pNP];p.x=x;p.y=y;p.v=-2-(int8_t)random(0,3);p.l=12;pNP=(pNP+1)%PMXPT;}
void pDrawPts(){
  if(!petBuf) return;
  for(uint8_t i=0;i<PMXPT;i++){
    PPt &p = pPts[i];
    if(p.l==0) continue;

    p.y += p.v;
    p.l--;

    // Only draw while inside the visible pet area (prevents negative cursor coords)
    if(p.l>0 && p.y>PCY2+2 && p.y<PNY-8){
      // Convert screen coords to petBuf-local coords
      int16_t lx = p.x - ppbX;
      int16_t ly = p.y - ppbY;

      if(lx>=0 && lx<PBW && ly>=0 && ly<PBH){
        // Shop: Heart Trail — alternate particles pink
        bool heartMode = (cpStats.reserved[0] & (1UL<<2)) && (cpStats.reserved[1] & (1UL<<2));
        uint16_t ptCol = (heartMode && (i & 1)) ? 0xF81F : PC_GLD;
        petBuf->fillCircle(lx, ly, 1 + p.l/5, ptCol);

        // Text rendering into sprites can crash if cursor_y is negative on some builds.
        // Clamp the cursor and skip if there's not enough room.
        int16_t cx = lx + 3;
        int16_t cy = ly - 3;
        if(cy < 0) cy = 0;
        if(cx < 0) cx = 0;

        if(cx <= (PBW - 24) && cy <= (PBH - 10)){
          petBuf->setTextSize(1);
          petBuf->setTextColor(PC_GLD);
          petBuf->setCursor(cx, cy);
          char pb[10];
          snprintf(pb, sizeof(pb), "+%.0f", pTV());
          petBuf->print(pb);
        }
      }
    }
  }
}
// ── Points bar and Nav ──────────────────────────────────────────────────────
// Cache the darkened BG color for the top bar
static uint16_t pBarBG = PC_BG;
void pUpdateBarBG() {
  if(!pBgLoaded){pBarBG=PC_BG;pBarBGSet=true;return;}
  uint16_t s=pBgPix[0];
  uint16_t r=((s>>11)&0x1F)>>1,g=((s>>5)&0x3F)>>1,b=(s&0x1F)>>1;
  pBarBG=(r<<11)|(g<<5)|b;
  pBarBGSet=true;
}

void pDrawPBar(){
  if(!pBarBGSet) pUpdateBarBG();
  tft.fillRect(0,0,PSW,PTH,pBarBG);
  tft.fillCircle(14,12,8,PC_GLD);tft.drawCircle(14,12,8,0xC560);
  tft.setTextColor(0x0000,PC_GLD);tft.setTextSize(1);tft.setCursor(11,9);tft.print("P");
  tft.setTextSize(2);tft.setCursor(28,4);
  tft.setTextColor(PC_TXT,pBarBG);
  char buf[16];
  if(pet.pts>=1000000)snprintf(buf,sizeof(buf),"%luM",(unsigned long)(pet.pts/1000000));
  else if(pet.pts>=10000)snprintf(buf,sizeof(buf),"%luK",(unsigned long)(pet.pts/1000));
  else snprintf(buf,sizeof(buf),"%lu",(unsigned long)pet.pts);
  tft.print(buf);
  tft.setTextSize(1);tft.setTextColor(PC_DIM,pBarBG);
  tft.setCursor(145,3);char r[12];snprintf(r,sizeof(r),"%.1f/s",pIR());tft.print(r);
  tft.setCursor(145,14);snprintf(r,sizeof(r),"%.0f/t",pTV());tft.print(r);
  char si[12];snprintf(si,sizeof(si),"*%u B%uS%u",pAS(),pCB+1,pCS+1);
  tft.setTextColor(PC_STAR,pBarBG);tft.setCursor(200,3);tft.print(si);}

void pDrawNav(){for(uint8_t i=0;i<PNNB;i++){
  uint16_t c=(pScr==pNvB[i].t)?PC_BHI:PC_BTN;
  tft.fillRect(pNvB[i].x,PNY,pNvB[i].w,PNH,c);tft.drawRect(pNvB[i].x,PNY,pNvB[i].w,PNH,PC_DIM);
  tft.setTextColor(PC_TXT,c);tft.setTextSize(1);
  int16_t tw=(int16_t)strlen(pNvB[i].l)*6;
  tft.setCursor(pNvB[i].x+(pNvB[i].w-tw)/2,PNY+16);tft.print(pNvB[i].l);}}

// ── Enter/Exit Pet Mode ─────────────────────────────────────────────────────
void enterPetMode(){
  // Only save/free paint resources if they exist
  if(canvas){saveFile();free(canvas);canvas=nullptr;}
  undoClearAll();redoClearAll();
  for(int i=0;i<MAX_FRAMES;i++){if(animStore[i].data){free(animStore[i].data);animStore[i].data=nullptr;animStore[i].size=0;}}
  if(selBuf){free(selBuf);selBuf=nullptr;}
  if(selMask){free(selMask);selMask=nullptr;}

  // Free any lingering pet buffers (prevent double-alloc on rapid mode switching)
  if(petBuf){petBuf->deleteSprite();delete petBuf;petBuf=nullptr;}
  if(ovlBuf){ovlBuf->deleteSprite();delete ovlBuf;ovlBuf=nullptr;}

  petBuf = new TFT_eSprite(&tft);
  ovlBuf = nullptr;

  if(!petBuf){
    tft.fillScreen(PC_BG);
    tft.setTextColor(PC_ANG, PC_BG);
    tft.setTextSize(2);
    tft.setCursor(10, 150);
    tft.print("OUT OF MEM");
    while(1) delay(1000);
  }

  petBuf->setColorDepth(16);
  petBuf->setTextWrap(false);
  void *petPtr = (void*)petBuf->createSprite(PBW, PBH);

  if(!petPtr){
    tft.fillScreen(PC_BG);
    tft.setTextColor(PC_ANG, PC_BG);
    tft.setTextSize(2);
    tft.setCursor(10, 150);
    tft.print("OUT OF MEM");
    tft.setTextSize(1);
    tft.setCursor(10, 175);
    tft.print("petBuf createSprite failed");
    while(1) delay(1000);
  }

  pInitPet();pInitSpr();pLoadActBG();pLoadBP(pVB);
  pScr=PS_INTRO;pDirty=true;petMode=true;pppMode=PPP_PET;tft.fillScreen(PC_BG);
}
void exitPetMode(){
  if(pSlotEx(pCB,pCS))pSavSlot(pCB,pCS);
  if(petBuf){petBuf->deleteSprite();delete petBuf;petBuf=nullptr;}
  if(ovlBuf){ovlBuf->deleteSprite();delete ovlBuf;ovlBuf=nullptr;}
  petMode=false;
  // In PPP system, return to hub (don't allocate canvas here)
  pppMode = PPP_HUB;
  pppHubDirty = true;
  pppDrawHub();
}

// ── Advanced Edit ───────────────────────────────────────────────────────────
uint8_t advEditBox=0,advEditSlot=0;
bool advEditActive=false;
void enterAdvancedEdit(){
  advEditBox=pCB;advEditSlot=pCS;advEditActive=true;
  if(petBuf){petBuf->deleteSprite();delete petBuf;petBuf=nullptr;}
  if(ovlBuf){ovlBuf->deleteSprite();delete ovlBuf;ovlBuf=nullptr;}
  size_t csz=CANVAS_W*CANVAS_H*sizeof(uint16_t);
  canvas=(uint16_t*)heap_caps_malloc(csz,MALLOC_CAP_8BIT);
  if(!canvas)canvas=(uint16_t*)malloc(csz);
  if(!canvas){tft.drawString("OUT OF MEMORY",10,150,2);while(1)delay(1000);}
  for(size_t p=0;p<CANVAS_W*CANVAS_H;p++)canvas[p]=CIVPS_TRANS;
  int ox=CANVAS_W/2-SPW/2,oy=CANVAS_H/2-SPH/2;
  for(int y=0;y<SPH;y++)for(int x=0;x<SPW;x++)canvas[(oy+y)*CANVAS_W+(ox+x)]=pSpr[y*SPW+x];
  for(int i=0;i<UNDO_MAX_SLOTS;i++){undoStack[i].data=nullptr;undoStack[i].size=0;redoStack[i].data=nullptr;redoStack[i].size=0;}
  for(int i=0;i<MAX_FRAMES;i++){animStore[i].data=nullptr;animStore[i].size=0;animFrameDelay[i]=0;}
  animFrameCount=1;animCurFrame=0;undoCount=0;redoCount=0;
  petMode=false;pppMode=PPP_PAINT;countFiles();updateStatusCounts();drawMainScreen();setStatus("Adv Edit: HUB to save");
}
void returnFromAdvancedEdit(){
  if(!advEditActive){enterPetMode();return;}
  int ox=CANVAS_W/2-SPW/2,oy=CANVAS_H/2-SPH/2;
  for(int y=0;y<SPH;y++)for(int x=0;x<SPW;x++)pSpr[y*SPW+x]=canvas[(oy+y)*CANVAS_W+(ox+x)];
  char p[24];pMkSpr(advEditBox,advEditSlot,p);
  if(SD.exists(p))SD.remove(p);File f=SD.open(p,FILE_WRITE);
  if(f){f.write((uint8_t*)pSpr,sizeof(pSpr));f.flush();f.close();}
  advEditActive=false;enterPetMode();
  if(pLdSlot(pCB,pCS)){pScr=PS_EDIT;pDirty=true;}
}

// ── Enter game helper ───────────────────────────────────────────────────────
void pEnterGame(){pSS=millis();pLI=millis();pLA=millis();
  for(uint8_t i=0;i<PMXPT;i++)pPts[i].l=0;pAE=-1;pPE=-2;
  pWP=0;pWX=0;pWXP=0;pWF=false;pBP=0;pBC=0;pBPv=0;pBF=false;
  pScr=PS_MAIN;tft.fillScreen(PC_BG);pDirty=true;pND=true;pLP=0xFFFFFFFF;}

// ── Intro ───────────────────────────────────────────────────────────────────
#define PGC 74
#define PGG 4
#define PGX0 ((PSW-3*(PGC+PGG))/2)
#define PGY0 72
void pDrawIntro(){
  tft.fillScreen(PC_BG);pCT("CUSTOM PET",4,2,PC_GLD);
  tft.fillRoundRect(180,2,56,18,3,PC_ACC);pBT2("HUB",180,5,56,1,PC_TXT,PC_ACC);
  tft.fillRect(0,24,PSW,20,PC_PNL);
  tft.fillRoundRect(10,25,28,18,3,pVB>0?PC_BTN:PC_BDI);tft.setTextColor(PC_TXT,pVB>0?PC_BTN:PC_BDI);tft.setTextSize(2);tft.setCursor(16,27);tft.print("<");
  char bL[16];snprintf(bL,sizeof(bL),"Box %u/%u",pVB+1,mas.nBoxes);pCTB(bL,28,1,PC_TXT,PC_PNL);
  tft.fillRoundRect(PSW-38,25,28,18,3,pVB<mas.nBoxes-1?PC_BTN:PC_BDI);tft.setTextColor(PC_TXT,pVB<mas.nBoxes-1?PC_BTN:PC_BDI);tft.setTextSize(2);tft.setCursor(PSW-32,27);tft.print(">");
  char sL[16];snprintf(sL,sizeof(sL),"Stars:%u",pAS());tft.setTextColor(PC_STAR,PC_PNL);tft.setTextSize(1);tft.setCursor(PSW/2+30,28);tft.print(sL);
  uint8_t cnt=0;for(uint8_t i=0;i<PSLOTS;i++)if(pSlotEx(pVB,i))cnt++;
  char sub[24];snprintf(sub,sizeof(sub),"%u/9 pets",cnt);pCT(sub,48,1,PC_DIM);
  for(uint8_t s=0;s<PSLOTS;s++){uint8_t r=s/3,c=s%3;
    int16_t bx=PGX0+c*(PGC+PGG),by=PGY0+r*(PGC+PGG);
    if(pSlotEx(pVB,s)){bool act=(mas.aBox==pVB&&mas.aSlot==s);
      tft.fillRoundRect(bx,by,PGC,PGC,5,PC_PNL);tft.drawRoundRect(bx,by,PGC,PGC,5,act?PC_GLD:PC_DIM);
      if(act)tft.drawRoundRect(bx+1,by+1,PGC-2,PGC-2,4,PC_GLD);
      pDrawSprAt(bx+PGC/2,by+28,2,pMiniS[s]);
      tft.setTextColor(PC_TXT,PC_PNL);tft.setTextSize(1);int16_t nw=(int16_t)strlen(pSNm[s])*6;
      tft.setCursor(bx+(PGC-nw)/2,by+PGC-14);tft.print(pSNm[s]);
    }else{tft.fillRoundRect(bx,by,PGC,PGC,5,PC_LCK);tft.drawRoundRect(bx,by,PGC,PGC,5,PC_DIM);
      tft.setTextColor(PC_ACC,PC_LCK);tft.setTextSize(3);tft.setCursor(bx+PGC/2-9,by+16);tft.print("+");
      tft.setTextColor(PC_DIM,PC_LCK);tft.setTextSize(1);tft.setCursor(bx+(PGC-18)/2,by+PGC-14);tft.print("NEW");}}}
void pHIntro(int16_t tx,int16_t ty){
  if(tx>=180&&tx<236&&ty>=2&&ty<20){pppReturnToHub();return;}
  if(ty>=25&&ty<43){if(tx>=10&&tx<38&&pVB>0){pVB--;pLoadBP(pVB);pDirty=true;return;}
    if(tx>=PSW-38&&tx<PSW-10&&pVB<mas.nBoxes-1){pVB++;pLoadBP(pVB);pDirty=true;return;}}
  for(uint8_t s=0;s<PSLOTS;s++){uint8_t r=s/3,c=s%3;int16_t bx=PGX0+c*(PGC+PGG),by=PGY0+r*(PGC+PGG);
    if(tx>=bx&&tx<bx+PGC&&ty>=by&&ty<by+PGC){
      if(pSlotEx(pVB,s)){if(pLdSlot(pVB,s))pEnterGame();}
      else{pCS=s;pCB=pVB;pInitPet();pInitSpr();pNWM=0;pNIC=false;pScr=PS_EDITOR;tft.fillScreen(PC_BG);pDirty=true;}
      return;}}}

// ── Sprite Editor ───────────────────────────────────────────────────────────
#define PGRX 24
#define PGRY 26
#define PGRT (PGP*SPW)
void pDrawEd(){
  tft.fillScreen(PC_BG);pCT("SPRITE EDITOR",4,1,PC_ACC);
  for(uint8_t py=0;py<SPH;py++)for(uint8_t px=0;px<SPW;px++){
    int16_t sx=PGRX+px*PGP,sy=PGRY+py*PGP;
    tft.fillRect(sx,sy,PGP,PGP,pSpr[py*SPW+px]);tft.drawRect(sx,sy,PGP,PGP,0x3186);}
  int16_t px0=PGRX+PGRT+6,py0=PGRY;tft.fillRect(px0-1,py0-1,SPW+2,SPH+2,0x3186);
  for(uint8_t y=0;y<SPH;y++)for(uint8_t x=0;x<SPW;x++)tft.drawPixel(px0+x,py0+y,pSpr[y*SPW+x]);
  int16_t px1=px0,py1=py0+SPH+6;tft.fillRect(px1-1,py1-1,SPW*2+2,SPH*2+2,0x3186);
  for(uint8_t y=0;y<SPH;y++)for(uint8_t x=0;x<SPW;x++)tft.fillRect(px1+x*2,py1+y*2,2,2,pSpr[y*SPW+x]);
  // Mirror
  int16_t mbx=PGRX+PGRT+4,mby=PGRY+SPH+SPH*2+16;
  tft.fillRoundRect(mbx,mby,22,18,2,pEdM?PC_ACC:PC_BTN);tft.setTextColor(PC_TXT,pEdM?PC_ACC:PC_BTN);tft.setTextSize(1);tft.setCursor(mbx+2,mby+5);tft.print("MR");
  // Palette
  int16_t ply=224,plw=18,plsx=(PSW-PPN*plw)/2;
  for(uint8_t i=0;i<PPN;i++){int16_t ppx=plsx+i*plw;tft.fillRect(ppx+1,ply+1,plw-2,plw-2,petPal[i]);
    tft.drawRect(ppx,ply,plw,plw,(i==pEdC)?PC_GLD:PC_DIM);}
  // Tools
  const char*tl[]={"Draw","Erase","Fill"};
  for(uint8_t i=0;i<3;i++){int16_t bx=15+i*72,by=258;uint16_t c=(pEdT==i)?PC_BHI:PC_BTN;
    tft.fillRoundRect(bx,by,64,22,3,c);tft.drawRoundRect(bx,by,64,22,3,(pEdT==i)?PC_GLD:PC_DIM);
    tft.setTextColor(PC_TXT,c);tft.setTextSize(1);tft.setCursor(bx+32-(int16_t)strlen(tl[i])*3,by+7);tft.print(tl[i]);}
  tft.fillRoundRect(15,290,55,26,4,PC_ANG);tft.drawRoundRect(15,290,55,26,4,PC_TXT);pCTB("CLR",296,2,PC_TXT,PC_ANG);
  tft.fillRoundRect(80,290,80,26,4,PC_HP);tft.drawRoundRect(80,290,80,26,4,PC_TXT);pCTB("DONE",296,2,PC_TXT,PC_HP);
}
void pSPx(uint8_t px,uint8_t py,uint16_t c){pSpr[py*SPW+px]=c;tft.fillRect(PGRX+px*PGP+1,PGRY+py*PGP+1,PGP-2,PGP-2,c);}
void pFF(uint8_t x,uint8_t y,uint16_t o,uint16_t n){if(o==n)return;uint8_t sk[256][2];int top=0;sk[top][0]=x;sk[top][1]=y;top++;
  while(top>0){top--;uint8_t cx=sk[top][0],cy=sk[top][1];if(cx>=SPW||cy>=SPH)continue;if(pSpr[cy*SPW+cx]!=o)continue;pSpr[cy*SPW+cx]=n;
    if(top<252){if(cx>0){sk[top][0]=cx-1;sk[top][1]=cy;top++;}if(cx<SPW-1){sk[top][0]=cx+1;sk[top][1]=cy;top++;}
      if(cy>0){sk[top][0]=cx;sk[top][1]=cy-1;top++;}if(cy<SPH-1){sk[top][0]=cx;sk[top][1]=cy+1;top++;}}}}
void pHEd(int16_t tx,int16_t ty){
  if(tx>=PGRX&&tx<PGRX+PGRT&&ty>=PGRY&&ty<PGRY+PGRT){
    uint8_t gx=(tx-PGRX)/PGP,gy=(ty-PGRY)/PGP;if(gx<SPW&&gy<SPH){
      uint16_t c=petPal[pEdC];
      if(pEdT==0){pSPx(gx,gy,c);if(pEdM)pSPx(SPW-1-gx,gy,c);}
      else if(pEdT==1){pSPx(gx,gy,PC_BG);if(pEdM)pSPx(SPW-1-gx,gy,PC_BG);}
      else{uint16_t oc=pSpr[gy*SPW+gx];pFF(gx,gy,oc,c);pDirty=true;}
      // Update previews
      int16_t px0=PGRX+PGRT+6,py0=PGRY;
      for(uint8_t y=0;y<SPH;y++)for(uint8_t x=0;x<SPW;x++)tft.drawPixel(px0+x,py0+y,pSpr[y*SPW+x]);
      int16_t px1=px0,py1=py0+SPH+6;
      for(uint8_t y=0;y<SPH;y++)for(uint8_t x=0;x<SPW;x++)tft.fillRect(px1+x*2,py1+y*2,2,2,pSpr[y*SPW+x]);
    }return;}
  {int16_t ply=224,plw=18,plsx=(PSW-PPN*plw)/2;
    if(ty>=ply&&ty<ply+plw&&tx>=plsx&&tx<plsx+PPN*plw){pEdC=(tx-plsx)/plw;if(pEdC>=PPN)pEdC=PPN-1;pDirty=true;return;}}
  if(ty>=258&&ty<280){for(uint8_t i=0;i<3;i++)if(tx>=15+i*72&&tx<15+i*72+64){pEdT=i;pDirty=true;return;}}
  {int16_t mbx=PGRX+PGRT+4,mby=PGRY+SPH+SPH*2+16;if(tx>=mbx&&tx<mbx+22&&ty>=mby&&ty<mby+18){pEdM=!pEdM;pDirty=true;return;}}
  if(tx>=15&&tx<70&&ty>=290&&ty<316){pInitSpr();pDirty=true;return;}
  if(tx>=80&&tx<160&&ty>=290&&ty<316){bool has=false;for(int i=0;i<SPW*SPH;i++)if(pSpr[i]!=PC_BG){has=true;break;}
    if(!has){pCT("Draw something!",4,1,PC_ANG);delay(800);pDirty=true;return;}
    pNL=0;memset(pNB,0,sizeof(pNB));pNWM=pet.walkMode;pNIC=false;
    pScr=PS_NAMER;tft.fillScreen(PC_BG);pDirty=true;}}

// ── Name Entry ──────────────────────────────────────────────────────────────
void pDrawNm(){
  tft.fillScreen(PC_BG);pCT("NAME YOUR PET",PCY2+6,2,PC_ACC);
  tft.fillRoundRect(30,PCY2+40,180,30,4,PC_PNL);tft.setTextColor(PC_TXT,PC_PNL);tft.setTextSize(2);
  tft.setCursor(40,PCY2+47);tft.print(pNB);tft.print("_");
  // Walk/float toggle
  tft.fillRoundRect(30,PCY2+75,180,24,3,pNWM?PC_ACC:PC_BTN);
  pBT2(pNWM?"WALK":"FLOAT",30,PCY2+80,180,1,PC_TXT,pNWM?PC_ACC:PC_BTN);
  const char*rows[]={"QWERTYUIOP","ASDFGHJKL","ZXCVBNM"};
  int ky=PCY2+105;
  for(int r=0;r<3;r++){int len=strlen(rows[r]);int kw=22,sx=(PSW-len*kw)/2;
    for(int i=0;i<len;i++){tft.fillRoundRect(sx+i*kw,ky,kw-2,24,2,PC_BTN);
      tft.setTextColor(PC_TXT,PC_BTN);tft.setTextSize(1);tft.setCursor(sx+i*kw+7,ky+8);tft.print(rows[r][i]);}ky+=28;}
  tft.fillRoundRect(30,ky+4,80,30,4,PC_ANG);pBT2("DEL",30,ky+11,80,2,PC_TXT,PC_ANG);
  tft.fillRoundRect(130,ky+4,80,30,4,PC_HP);pBT2("OK",130,ky+11,80,2,PC_TXT,PC_HP);
}
void pHNm(int16_t tx,int16_t ty){
  // Walk toggle
  if(tx>=30&&tx<=210&&ty>=PCY2+75&&ty<=PCY2+99){pNWM=!pNWM;pDirty=true;return;}
  const char*rows[]={"QWERTYUIOP","ASDFGHJKL","ZXCVBNM"};
  int ky=PCY2+105;
  for(int r=0;r<3;r++){int len=strlen(rows[r]);int kw=22,sx=(PSW-len*kw)/2;
    if(ty>=ky&&ty<ky+24){for(int i=0;i<len;i++){if(tx>=sx+i*kw&&tx<sx+(i+1)*kw&&pNL<PNM){pNB[pNL++]=rows[r][i];pNB[pNL]=0;pDirty=true;return;}}}ky+=28;}
  if(tx>=30&&tx<110&&ty>=ky+4&&ty<ky+34&&pNL>0){pNB[--pNL]=0;pDirty=true;return;}
  if(tx>=130&&tx<210&&ty>=ky+4&&ty<ky+34){if(pNL==0)return;
    strncpy(pet.nm,pNB,PNM);pet.nm[PNM]=0;pet.walkMode=pNWM;
    mas.created++;pSavSlot(pCB,pCS);pEnterGame();}}

// ── Edit Screen (with Advanced Edit) ────────────────────────────────────────
void pDrawEditM(){pCT("EDIT PET",PCY2+6,2,PC_ACC);pDrawSprAt(PSW/2,PCY2+60,PPSC,pSpr);pCT(pet.nm,PCY2+90,2,PC_GLD);
  tft.fillRoundRect(30,PCY2+110,180,34,6,PC_ACC);tft.drawRoundRect(30,PCY2+110,180,34,6,PC_TXT);pCTB("EDIT SPRITE",PCY2+120,2,PC_TXT,PC_ACC);
  tft.fillRoundRect(30,PCY2+150,180,34,6,PC_GLD);tft.drawRoundRect(30,PCY2+150,180,34,6,PC_TXT);pCTB("RENAME",PCY2+160,2,PC_PNL,PC_GLD);
  tft.fillRoundRect(30,PCY2+190,180,34,6,0x780F);tft.drawRoundRect(30,PCY2+190,180,34,6,PC_TXT);pCTB("ADV EDIT",PCY2+200,2,PC_TXT,0x780F);
  pCT("Full paint editor",PCY2+228,1,PC_DIM);}
void pHEditT(int16_t tx,int16_t ty){
  if(tx>=30&&tx<=210&&ty>=PCY2+110&&ty<=PCY2+144){pScr=PS_EDITOR;tft.fillScreen(PC_BG);pDirty=true;return;}
  if(tx>=30&&tx<=210&&ty>=PCY2+150&&ty<=PCY2+184){pNL=strlen(pet.nm);strncpy(pNB,pet.nm,PNM);pNB[pNL]=0;pNWM=pet.walkMode;pScr=PS_NAMER;tft.fillScreen(PC_BG);pDirty=true;return;}
  if(tx>=30&&tx<=210&&ty>=PCY2+190&&ty<=PCY2+224){enterAdvancedEdit();return;}}

// ── Emotes ──────────────────────────────────────────────────────────────────
void pDrawEmoM(){pCT("EMOTES",PCY2+6,2,PC_ACC);
  for(uint8_t i=0;i<PNEMO;i++){int16_t bx=10,by=PCY2+30+i*38,bw=PSW-20,bh=34;if(by+bh>PNY-4)break;
    bool ul=(pet.ulE>>i)&1;
    if(ul){tft.fillRoundRect(bx,by,bw,bh,4,PC_BTN);tft.drawRoundRect(bx,by,bw,bh,4,pEmos[i].c);
      tft.fillCircle(bx+16,by+bh/2,9,pEmos[i].c);tft.setTextColor(PC_TXT,PC_BTN);tft.setTextSize(1);tft.setCursor(bx+32,by+5);tft.print(pEmos[i].n);
      tft.setTextColor(pEmos[i].b?PC_HP:PC_SD,PC_BTN);tft.setCursor(bx+32,by+18);
      char eb[24];snprintf(eb,sizeof(eb),"x%.1f %s",pEmos[i].m,pEmos[i].b?"buff":"debuff");tft.print(eb);
      if(pAE==i)tft.drawRoundRect(bx+1,by+1,bw-2,bh-2,3,PC_GLD);}
    else{tft.fillRoundRect(bx,by,bw,bh,4,PC_LCK);tft.drawRoundRect(bx,by,bw,bh,4,PC_DIM);
      tft.setTextColor(PC_GLD,PC_LCK);tft.setTextSize(1);tft.setCursor(bx+32,by+10);
      char cb[24];snprintf(cb,sizeof(cb),"Unlock: %u pts",pEmos[i].cost);tft.print(cb);}}}
void pHEmoT(int16_t tx,int16_t ty){for(uint8_t i=0;i<PNEMO;i++){
  int16_t by=PCY2+30+i*38,bh=34;if(by+bh>PNY-4)break;
  if(tx>=10&&tx<=PSW-10&&ty>=by&&ty<=by+bh){
    if((pet.ulE>>i)&1){pAE=i;pES=millis();pPS2=pScr;pScr=PS_MAIN;tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);pDirty=true;pND=true;}
    else if(pet.pts>=pEmos[i].cost){pet.pts-=pEmos[i].cost;pet.ulE|=(1<<i);pDirty=true;}break;}}}

// ── Upgrades ────────────────────────────────────────────────────────────────
void pDrawUpgM(){pCT("UPGRADES",PCY2+6,2,PC_ACC);pCT(pet.nm,PCY2+22,1,PC_GLD);
  {int16_t bx=10,by=PCY2+34,bw=PSW-20,bh=68;uint32_t c=pUC(pet.iLv,PIDB);bool cn=(pet.pts>=c);
    tft.fillRoundRect(bx,by,bw,bh,4,PC_PNL);tft.drawRoundRect(bx,by,bw,bh,4,cn?PC_HP:PC_DIM);
    tft.setTextColor(PC_TXT,PC_PNL);tft.setTextSize(2);tft.setCursor(bx+8,by+4);tft.print("Idle Rate");
    tft.setTextSize(1);tft.setTextColor(PC_DIM,PC_PNL);tft.setCursor(bx+8,by+26);
    char b[36];snprintf(b,sizeof(b),"Lvl %u -> %.1f pts/s",pet.iLv,pIR());tft.print(b);
    int16_t ubx=bx+bw-88,uby=by+44;tft.fillRoundRect(ubx,uby,80,20,3,cn?PC_HP:PC_BDI);
    tft.setTextColor(PC_TXT,cn?PC_HP:PC_BDI);tft.setTextSize(1);snprintf(b,sizeof(b),"Buy:%lu",(unsigned long)c);tft.setCursor(ubx+4,uby+6);tft.print(b);}
  {int16_t bx=10,by=PCY2+112,bw=PSW-20,bh=68;uint32_t c=pUC(pet.tLv,PTPB);bool cn=(pet.pts>=c);
    tft.fillRoundRect(bx,by,bw,bh,4,PC_PNL);tft.drawRoundRect(bx,by,bw,bh,4,cn?PC_HP:PC_DIM);
    tft.setTextColor(PC_TXT,PC_PNL);tft.setTextSize(2);tft.setCursor(bx+8,by+4);tft.print("Tap Value");
    tft.setTextSize(1);tft.setTextColor(PC_DIM,PC_PNL);tft.setCursor(bx+8,by+26);
    char b[36];snprintf(b,sizeof(b),"Lvl %u -> %.0f pts/tap",pet.tLv,pTV());tft.print(b);
    int16_t ubx=bx+bw-88,uby=by+44;tft.fillRoundRect(ubx,uby,80,20,3,cn?PC_HP:PC_BDI);
    tft.setTextColor(PC_TXT,cn?PC_HP:PC_BDI);tft.setTextSize(1);snprintf(b,sizeof(b),"Buy:%lu",(unsigned long)c);tft.setCursor(ubx+4,uby+6);tft.print(b);}}
void pHUpgT(int16_t tx,int16_t ty){
  {int16_t ubx=PSW-10-88,uby=PCY2+34+44;if(tx>=ubx&&tx<=ubx+80&&ty>=uby&&ty<=uby+20){uint32_t c=pUC(pet.iLv,PIDB);if(pet.pts>=c){pet.pts-=c;pet.iLv++;pDirty=true;}return;}}
  {int16_t ubx=PSW-10-88,uby=PCY2+112+44;if(tx>=ubx&&tx<=ubx+80&&ty>=uby&&ty<=uby+20){uint32_t c=pUC(pet.tLv,PTPB);if(pet.pts>=c){pet.pts-=c;pet.tLv++;pDirty=true;}return;}}}

// ── Auras ───────────────────────────────────────────────────────────────────
void pDrawAurM(){pCT("AURAS",PCY2+6,2,PC_ACC);pCT("Effects for your pet",PCY2+22,1,PC_DIM);
  for(uint8_t i=0;i<PNAUR;i++){int16_t bx=10,by=PCY2+34+i*36,bw=PSW-20,bh=32;if(by+bh>PNY-4)break;
    bool ul=(pet.ulA>>i)&1;
    if(ul){bool eq=(pet.eqA==i);uint16_t bg=eq?PC_BHI:PC_BTN;
      tft.fillRoundRect(bx,by,bw,bh,4,bg);tft.drawRoundRect(bx,by,bw,bh,4,eq?PC_GLD:pAurs[i].c);
      tft.fillRoundRect(bx+4,by+4,22,24,3,pAurs[i].c);tft.setTextColor(PC_TXT,bg);tft.setTextSize(1);tft.setCursor(bx+32,by+4);tft.print(pAurs[i].n);
      if(pAurs[i].iB>0||pAurs[i].tB>0){tft.setTextColor(PC_HP,bg);tft.setCursor(bx+32,by+17);char ob[20];snprintf(ob,sizeof(ob),"+%.0f%%I +%.0f%%T",pAurs[i].iB*100,pAurs[i].tB*100);tft.print(ob);}
      if(eq){tft.setTextColor(PC_GLD,bg);tft.setCursor(bx+bw-42,by+10);tft.print("[ON]");}}
    else{tft.fillRoundRect(bx,by,bw,bh,4,PC_LCK);tft.drawRoundRect(bx,by,bw,bh,4,PC_DIM);
      tft.setTextColor(PC_GLD,PC_LCK);tft.setTextSize(1);tft.setCursor(bx+32,by+10);
      char cb[24];snprintf(cb,sizeof(cb),"Unlock: %u pts",pAurs[i].cost);tft.print(cb);}}}
void pHAurT(int16_t tx,int16_t ty){for(uint8_t i=0;i<PNAUR;i++){
  int16_t by=PCY2+34+i*36,bh=32;if(by+bh>PNY-4)break;
  if(tx>=10&&tx<=PSW-10&&ty>=by&&ty<=by+bh){
    if((pet.ulA>>i)&1){pet.eqA=i;pDirty=true;}
    else if(pet.pts>=pAurs[i].cost){pet.pts-=pAurs[i].cost;pet.ulA|=(1<<i);pDirty=true;}break;}}}

// ── Menu ────────────────────────────────────────────────────────────────────
// ── Menu ──────────────────────────────────────────────────────────────────── 
void pDrawMenuM(){pCT("MENU",PCY2+6,2,PC_ACC);
  int16_t by=PCY2+58;
  tft.fillRoundRect(30,by,180,28,5,sdOK?PC_HP:PC_BDI);tft.drawRoundRect(30,by,180,28,5,PC_TXT);pCTB("SAVE",by+6,2,PC_TXT,sdOK?PC_HP:PC_BDI);by+=33;
  tft.fillRoundRect(30,by,180,28,5,PC_ACC);tft.drawRoundRect(30,by,180,28,5,PC_TXT);pCTB("SWITCH PET",by+6,2,PC_TXT,PC_ACC);by+=33;
  tft.fillRoundRect(30,by,180,28,5,PC_STAR);tft.drawRoundRect(30,by,180,28,5,PC_TXT);pCTB("BOXES",by+6,2,PC_PNL,PC_STAR);by+=33;
  uint16_t dcC=0x2589;tft.fillRoundRect(30,by,180,28,5,dcC);tft.drawRoundRect(30,by,180,28,5,PC_TXT);pCTB("DECOR",by+6,2,PC_TXT,dcC);by+=33;
  tft.fillRoundRect(30,by,180,28,5,PC_ANG);tft.drawRoundRect(30,by,180,28,5,PC_TXT);pCTB("DELETE PET",by+6,2,PC_TXT,PC_ANG);by+=33;
  tft.fillRoundRect(30,by,180,28,5,0x780F);tft.drawRoundRect(30,by,180,28,5,PC_TXT);pCTB("HUB",by+6,2,PC_TXT,0x780F);}


void pHMenuT(int16_t tx,int16_t ty){int16_t by=PCY2+58;
  if(tx>=30&&tx<=210){
    if(ty>=by&&ty<=by+28&&sdOK){pSavSlot(pCB,pCS);memcpy(pMiniS[pCS],pSpr,sizeof(pSpr));strncpy(pSNm[pCS],pet.nm,PNM);pCT("Saved!",PCY2+220,1,PC_HP);delay(500);pDirty=true;return;}by+=33;
    if(ty>=by&&ty<=by+28){if(sdOK)pSavSlot(pCB,pCS);pVB=pCB;pLoadBP(pVB);pScr=PS_INTRO;tft.fillScreen(PC_BG);pDirty=true;return;}by+=33;
    if(ty>=by&&ty<=by+28){pVB=pCB;pScr=PS_BOXES;tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);pDirty=true;pND=true;return;}by+=33;
    if(ty>=by&&ty<=by+28){pBDM=false;pBGPage=(mas.actBG==BG_NONE)?0:(uint8_t)(mas.actBG/8);pScr=PS_BGPICK;tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);pDirty=true;pND=true;return;}by+=33;
    if(ty>=by&&ty<=by+28){
      tft.fillRoundRect(30,by,180,28,5,0xFFFF);pCTB("TAP AGAIN",by+6,2,PC_ANG,0xFFFF);
      delay(600);unsigned long t0=millis();bool ok=false;
      while(millis()-t0<3000){if(touch.touched()){ok=true;break;}delay(30);}
      if(ok){pDelSlot(pCB,pCS);pVB=pCB;pLoadBP(pVB);pScr=PS_INTRO;tft.fillScreen(PC_BG);pDirty=true;}
      else pDirty=true;return;}by+=33;
    if(ty>=by&&ty<=by+28){pppReturnToHub();return;}}}



// ── Main touch ──────────────────────────────────────────────────────────────
void pHMain(int16_t tx,int16_t ty){
  int16_t cx=pet.walkMode?PSW/2+pWX:PSW/2;
  int16_t cy=pet.walkMode?PPCY:PPCY+pBC;
  if(abs(tx-cx)+abs(ty-cy)<55){float t=pTV();if(pAE>=0)t*=pEmos[pAE].m;
    // Shop: Double Tap — 2x pet pts per tap
    if(shopActive(SHOP_DOUBLE_TAP)) t*=2.0f;
    pet.pts+=(uint32_t)t;
    pSpP(tx,ty);pSpP(tx+(int16_t)random(-8,8),ty+(int16_t)random(-8,8));
    // Shop: Heart Trail — extra heart-colored particles
    if(shopActive(SHOP_HEART_TRAIL)){
      pSpP(tx+(int16_t)random(-12,12),ty+(int16_t)random(-12,4));
      pSpP(tx+(int16_t)random(-12,12),ty+(int16_t)random(-12,4));
    }
  }}

// ── Boxes ────────────────────────────────────────────────────────────────────
void pDrawBoxM(){pCT("PET BOXES",PCY2+6,2,PC_ACC);
  char sL[20];snprintf(sL,sizeof(sL),"Stars: %u",pAS());pCT(sL,PCY2+26,1,PC_STAR);
  int16_t by=PCY2+42;
  tft.fillRoundRect(10,by,36,28,4,pVB>0?PC_BTN:PC_BDI);tft.setTextColor(PC_TXT,pVB>0?PC_BTN:PC_BDI);tft.setTextSize(2);tft.setCursor(20,by+6);tft.print("<");
  char bI[20];snprintf(bI,sizeof(bI),"Box %u of %u",pVB+1,mas.nBoxes);pCTB(bI,by+8,1,PC_TXT,PC_BG);
  tft.fillRoundRect(PSW-46,by,36,28,4,pVB<mas.nBoxes-1?PC_BTN:PC_BDI);tft.setTextColor(PC_TXT,pVB<mas.nBoxes-1?PC_BTN:PC_BDI);tft.setTextSize(2);tft.setCursor(PSW-38,by+6);tft.print(">");
  by+=36;uint8_t cnt=0;for(uint8_t i=0;i<PSLOTS;i++)if(pSlotEx(pVB,i))cnt++;
  char pc[20];snprintf(pc,sizeof(pc),"%u/9 pets in Box %u",cnt,pVB+1);pCT(pc,by,1,PC_DIM);
  by+=18;tft.fillRoundRect(30,by,180,34,5,PC_ACC);tft.drawRoundRect(30,by,180,34,5,PC_TXT);pCTB("OPEN THIS BOX",by+9,2,PC_TXT,PC_ACC);
  by+=44;uint16_t stars=pAS();bool canBuy=(stars>=BOX_COST&&mas.nBoxes<MAX_BOXES);
  tft.fillRoundRect(20,by,200,40,5,canBuy?PC_STAR:PC_BDI);tft.drawRoundRect(20,by,200,40,5,PC_TXT);
  char buyL[24];snprintf(buyL,sizeof(buyL),"BUY NEW BOX (%u Stars)",BOX_COST);pCTB(buyL,by+4,1,canBuy?PC_PNL:PC_DIM,canBuy?PC_STAR:PC_BDI);
  char buyI[24];snprintf(buyI,sizeof(buyI),"You have %u stars",stars);pCTB(buyI,by+20,1,canBuy?PC_PNL:PC_DIM,canBuy?PC_STAR:PC_BDI);
  by+=50;pCT("Create pets to earn stars!",by,1,PC_DIM);
  by+=18;tft.fillRoundRect(70,by,100,28,4,PC_BTN);tft.drawRoundRect(70,by,100,28,4,PC_DIM);pCTB("BACK",by+6,2,PC_TXT,PC_BTN);}
void pHBoxT(int16_t tx,int16_t ty){int16_t by=PCY2+42;
  if(ty>=by&&ty<by+28){if(tx>=10&&tx<46&&pVB>0){pVB--;pDirty=true;return;}
    if(tx>=PSW-46&&tx<PSW-10&&pVB<mas.nBoxes-1){pVB++;pDirty=true;return;}}
  by+=36+18;if(tx>=30&&tx<=210&&ty>=by&&ty<=by+34){
    if(sdOK)pSavSlot(pCB,pCS);pCB=pVB;mas.aBox=pVB;pSavMas();pLoadBP(pVB);
    pScr=PS_INTRO;tft.fillScreen(PC_BG);pDirty=true;return;}
  by+=44;if(tx>=20&&tx<=220&&ty>=by&&ty<=by+40){uint16_t stars=pAS();
    if(stars>=BOX_COST&&mas.nBoxes<MAX_BOXES){mas.spent+=BOX_COST;mas.nBoxes++;pSavMas();pDirty=true;}return;}
  by+=50+18;if(tx>=70&&tx<=170&&ty>=by&&ty<=by+28){pScr=PS_MENU;tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);pDirty=true;pND=true;return;}}

// ── BG Picker ───────────────────────────────────────────────────────────────
#define PBGP_COLS 4
#define PBGP_SZ 48
#define PBGP_GAP 6
#define PBGP_X0 ((PSW-PBGP_COLS*(PBGP_SZ+PBGP_GAP))/2)
#define PBGP_Y0 (PCY2+44)
void pDrawBGThumb(int16_t bx,int16_t by,const uint16_t*px){
  for(uint8_t ty2=0;ty2<PBGP_SZ;ty2++)for(uint8_t tx2=0;tx2<PBGP_SZ;tx2++){
    uint8_t sx2=(uint8_t)((uint32_t)tx2*BGW/PBGP_SZ),sy2=(uint8_t)((uint32_t)ty2*BGH/PBGP_SZ);
    tft.drawPixel(bx+tx2,by+ty2,px[sy2*BGW+sx2]);}}
void pDrawBGPick(){
  pCT("BACKGROUNDS",PCY2+6,2,PC_ACC);
  pCT("Decorate your pet's world",PCY2+24,1,PC_DIM);

  // Active + page label
  char aL[32];
  if(mas.actBG==BG_NONE) snprintf(aL,sizeof(aL),"Active: None");
  else snprintf(aL,sizeof(aL),"Active: BG %u", (uint16_t)mas.actBG + 1);
  pCT(aL,PCY2+34,1,PC_GLD);

  uint8_t pages=(MAX_BGS+7)/8;
  char pg[16]; snprintf(pg,sizeof(pg),"Pg %u/%u", (uint16_t)pBGPage+1, (uint16_t)pages);
  tft.setTextSize(1);
  tft.setTextColor(PC_DIM,PC_BG);
  tft.setCursor(PSW-6-(int16_t)strlen(pg)*6, PCY2+34);
  tft.print(pg);

  uint16_t tmpBG[BGW*BGH];
  uint8_t base=(uint8_t)(pBGPage*8);

  for(uint8_t s=0;s<8;s++){
    uint8_t idx=(uint8_t)(base+s);
    uint8_t r=s/PBGP_COLS,c=s%PBGP_COLS;
    int16_t bx=PBGP_X0+c*(PBGP_SZ+PBGP_GAP),by=PBGP_Y0+r*(PBGP_SZ+PBGP_GAP+16);

    bool exists=false;
    if(sdOK && idx<MAX_BGS){
      char path[24]; pMkBg(idx,path);
      exists = SD.exists(path);
    }
    bool active=(mas.actBG==idx);

    if(exists){
      uint16_t border=pBDM?PC_ANG:(active?PC_GLD:PC_PNL);
      tft.fillRoundRect(bx-2,by-2,PBGP_SZ+4,PBGP_SZ+4,3,border);
      if(pLdBG(idx,tmpBG)) pDrawBGThumb(bx,by,tmpBG);

      tft.setTextSize(1);
      if(pBDM){
        tft.setTextColor(PC_ANG,PC_BG);
        tft.setCursor(bx+(PBGP_SZ-18)/2,by+PBGP_SZ+3); tft.print("DEL");
      }else if(active){
        tft.setTextColor(PC_GLD,PC_BG);
        tft.setCursor(bx+(PBGP_SZ-24)/2,by+PBGP_SZ+3); tft.print("[ON]");
      }else{
        tft.setTextColor(PC_DIM,PC_BG);
        tft.setCursor(bx+(PBGP_SZ-24)/2,by+PBGP_SZ+3); tft.print("EDIT");
      }
    }else{
      tft.fillRoundRect(bx-2,by-2,PBGP_SZ+4,PBGP_SZ+4,3,PC_LCK);
      tft.drawRoundRect(bx-2,by-2,PBGP_SZ+4,PBGP_SZ+4,3,PC_DIM);
      tft.setTextColor(PC_ACC,PC_LCK);
      tft.setTextSize(2);
      tft.setCursor(bx+PBGP_SZ/2-6,by+PBGP_SZ/2-8); tft.print("+");
      tft.setTextSize(1);
      tft.setTextColor(PC_DIM,PC_BG);
      tft.setCursor(bx+(PBGP_SZ-18)/2,by+PBGP_SZ+3); tft.print("NEW");
    }
  }

  // Bottom row: NOBG | DEL | < | > | BACK
  int16_t rby=PBGP_Y0+2*(PBGP_SZ+PBGP_GAP+16)+4;
  tft.fillRoundRect(4,rby,50,26,4,PC_BTN); pBT2("NOBG",4,rby+9,50,1,PC_TXT,PC_BTN);

  uint16_t delCol=pBDM?PC_ANG:PC_BTN;
  tft.fillRoundRect(58,rby,56,26,4,delCol); pBT2("DEL",58,rby+9,56,1,pBDM?PC_TXT:PC_DIM,delCol);

  uint16_t prevCol = (pBGPage==0)?PC_LCK:PC_BTN;
  tft.fillRoundRect(118,rby,24,26,4,prevCol); pBT2("<",118,rby+9,24,1,(pBGPage==0)?PC_DIM:PC_TXT,prevCol);

  uint16_t nextCol = (pBGPage+1>=pages)?PC_LCK:PC_BTN;
  tft.fillRoundRect(146,rby,24,26,4,nextCol); pBT2(">",146,rby+9,24,1,(pBGPage+1>=pages)?PC_DIM:PC_TXT,nextCol);

  tft.fillRoundRect(172,rby,64,26,4,PC_BTN); pBT2("BACK",172,rby+9,64,1,PC_TXT,PC_BTN);
}
void pHBGPickT(int16_t tx,int16_t ty){
  uint8_t pages=(MAX_BGS+7)/8;
  uint8_t base=(uint8_t)(pBGPage*8);

  for(uint8_t s=0;s<8;s++){
    uint8_t idx=(uint8_t)(base+s);
    uint8_t r=s/PBGP_COLS,c=s%PBGP_COLS;
    int16_t bx=PBGP_X0+c*(PBGP_SZ+PBGP_GAP),by=PBGP_Y0+r*(PBGP_SZ+PBGP_GAP+16);

    bool exists=false;
    if(sdOK && idx<MAX_BGS){
      char path[24]; pMkBg(idx,path);
      exists = SD.exists(path);
    }

    if(tx>=bx-2&&tx<bx+PBGP_SZ+2&&ty>=by-2&&ty<by+PBGP_SZ+2){
      if(pBDM && exists){
        pDelBG(idx); pLoadActBG(); pBDM=false; pDirty=true; return;
      }else if(exists){
        if(mas.actBG==idx) mas.actBG=BG_NONE;
        else mas.actBG=idx;
        pSavMas(); pLoadActBG(); pDirty=true; return;
      }else{
        pBES=idx; pBEN=true;
        for(int i=0;i<BGW*BGH;i++) pBgEdit[i]=PC_BG;
        pEdC=2; pEdT=0; pEdM=true; pBEL=0;
        pScr=PS_BGED; tft.fillScreen(PC_BG); pDirty=true; return;
      }
    }

    // Tap label area to EDIT existing (when not in delete mode)
    if(exists && !pBDM && tx>=bx-2&&tx<bx+PBGP_SZ+2 && ty>=by+PBGP_SZ+1&&ty<by+PBGP_SZ+16){
      pBES=idx; pBEN=false;
      pLdBG(idx,pBgEdit);
      pEdC=2; pEdT=0; pEdM=true; pBEL=0;
      pScr=PS_BGED; tft.fillScreen(PC_BG); pDirty=true; return;
    }
  }

  int16_t rby=PBGP_Y0+2*(PBGP_SZ+PBGP_GAP+16)+4;
  if(ty>=rby&&ty<=rby+26){
    if(tx>=4&&tx<54){ mas.actBG=BG_NONE; pSavMas(); pLoadActBG(); pBDM=false; pDirty=true; return; }
    if(tx>=58&&tx<114){ pBDM=!pBDM; pDirty=true; return; }
    if(tx>=118&&tx<142){ if(pBGPage>0){ pBGPage--; pDirty=true; } return; }
    if(tx>=146&&tx<170){ if(pBGPage+1<pages){ pBGPage++; pDirty=true; } return; }
    if(tx>=172&&tx<236){ pBDM=false; pScr=PS_MENU; tft.fillRect(0,PCY2,PSW,PCH2,PC_BG); pDirty=true; pND=true; return; }
  }
}

// ── BG Editor ───────────────────────────────────────────────────────────────
#define PBGRX 24
#define PBGRY 26
#define PBGRT (PGP*16)
#define PBLK (BGW/16)
uint16_t pBgSmpBlk(uint8_t bx,uint8_t by){return pBgEdit[(by*PBLK+PBLK/2)*BGW+(bx*PBLK+PBLK/2)];}
void pDrawBGGrid(){
  if(pBEL==0){for(uint8_t cy=0;cy<16;cy++)for(uint8_t cx=0;cx<16;cx++){
    uint16_t c=pBgSmpBlk(cx,cy);tft.fillRect(PBGRX+cx*PGP,PBGRY+cy*PGP,PGP,PGP,c);tft.drawRect(PBGRX+cx*PGP,PBGRY+cy*PGP,PGP,PGP,0x3186);}}
  else{for(uint8_t cy=0;cy<16;cy++)for(uint8_t cx=0;cx<16;cx++){
    uint8_t px=pBDX+cx,py=pBDY+cy;uint16_t c=(px<BGW&&py<BGH)?pBgEdit[py*BGW+px]:PC_BG;
    tft.fillRect(PBGRX+cx*PGP,PBGRY+cy*PGP,PGP,PGP,c);tft.drawRect(PBGRX+cx*PGP,PBGRY+cy*PGP,PGP,PGP,0x3186);}}}
void pDrawBGEP2(){int16_t px0=PBGRX+PBGRT+4,py0=PBGRY;
  tft.fillRect(px0-1,py0-1,18,18,0x3186);
  for(uint8_t y=0;y<16;y++)for(uint8_t x=0;x<16;x++){uint8_t sx2=(uint8_t)((uint32_t)x*BGW/16),sy2=(uint8_t)((uint32_t)y*BGH/16);tft.drawPixel(px0+x,py0+y,pBgEdit[sy2*BGW+sx2]);}
  int16_t py1=py0+22;tft.fillRect(px0-1,py1-1,34,34,0x3186);
  for(uint8_t y=0;y<32;y++)for(uint8_t x=0;x<32;x++){uint8_t sx2=(uint8_t)((uint32_t)x*BGW/32),sy2=(uint8_t)((uint32_t)y*BGH/32);tft.drawPixel(px0+x,py1+y,pBgEdit[sy2*BGW+sx2]);}}
void pDrawBGEd(){tft.fillScreen(PC_BG);
  if(pBEL==0)pCT("BG OVERVIEW",4,1,PC_ACC);else pCT("BG DETAIL",4,1,PC_ACC);
  pDrawBGGrid();pDrawBGEP2();
  int16_t ply=224,plw=18,plsx=(PSW-PPN*plw)/2;
  for(uint8_t i=0;i<PPN;i++){int16_t ppx=plsx+i*plw;tft.fillRect(ppx+1,ply+1,plw-2,plw-2,petPal[i]);tft.drawRect(ppx,ply,plw,plw,(i==pEdC)?PC_GLD:PC_DIM);}
  const char*tl[]={"Draw","Erase","Fill"};
  for(uint8_t i=0;i<3;i++){int16_t bx=15+i*72,by=258;uint16_t c=(pEdT==i)?PC_BHI:PC_BTN;
    tft.fillRoundRect(bx,by,64,22,3,c);tft.drawRoundRect(bx,by,64,22,3,(pEdT==i)?PC_GLD:PC_DIM);
    tft.setTextColor(PC_TXT,c);tft.setTextSize(1);tft.setCursor(bx+32-(int16_t)strlen(tl[i])*3,by+7);tft.print(tl[i]);}
  if(pBEL==0){
    tft.fillRoundRect(15,290,55,26,4,PC_ANG);pBT2("CLR",15,295,55,2,PC_TXT,PC_ANG);
    tft.fillRoundRect(80,290,80,26,4,PC_HP);pBT2("SAVE",80,295,80,2,PC_TXT,PC_HP);
  }else{int16_t ay=290;
    tft.fillRoundRect(4,ay,28,26,3,pBDX>0?PC_BTN:PC_BDI);pBT2("<",4,ay+5,28,2,PC_TXT,pBDX>0?PC_BTN:PC_BDI);
    tft.fillRoundRect(36,ay,28,26,3,pBDX+16<BGW?PC_BTN:PC_BDI);pBT2(">",36,ay+5,28,2,PC_TXT,pBDX+16<BGW?PC_BTN:PC_BDI);
    tft.fillRoundRect(68,ay,28,26,3,pBDY>0?PC_BTN:PC_BDI);pBT2("^",68,ay+5,28,2,PC_TXT,pBDY>0?PC_BTN:PC_BDI);
    tft.fillRoundRect(100,ay,28,26,3,pBDY+16<BGH?PC_BTN:PC_BDI);pBT2("v",100,ay+5,28,2,PC_TXT,pBDY+16<BGH?PC_BTN:PC_BDI);
    tft.fillRoundRect(134,ay,44,26,4,PC_ACC);pBT2("OUT",134,ay+9,44,1,PC_TXT,PC_ACC);
    tft.fillRoundRect(184,ay,52,26,4,PC_HP);pBT2("SAVE",184,ay+5,52,2,PC_TXT,PC_HP);}}
void pBgFillBlk(uint8_t bx,uint8_t by,uint16_t c){for(uint8_t dy=0;dy<PBLK;dy++)for(uint8_t dx=0;dx<PBLK;dx++){uint8_t px=bx*PBLK+dx,py=by*PBLK+dy;if(px<BGW&&py<BGH)pBgEdit[py*BGW+px]=c;}tft.fillRect(PBGRX+bx*PGP+1,PBGRY+by*PGP+1,PGP-2,PGP-2,c);}
void pBgSetPx1(uint8_t px,uint8_t py,uint16_t c){if(px>=BGW||py>=BGH)return;pBgEdit[py*BGW+px]=c;
  if(pBEL==1){int8_t vx=px-pBDX,vy=py-pBDY;if(vx>=0&&vx<16&&vy>=0&&vy<16)tft.fillRect(PBGRX+vx*PGP+1,PBGRY+vy*PGP+1,PGP-2,PGP-2,c);}}
void pBgFloodPx(uint8_t x,uint8_t y,uint16_t o,uint16_t n){if(o==n)return;
  static uint8_t sk[512][2];int top=0;sk[top][0]=x;sk[top][1]=y;top++;
  while(top>0){top--;uint8_t cx=sk[top][0],cy=sk[top][1];if(cx>=BGW||cy>=BGH||pBgEdit[cy*BGW+cx]!=o)continue;pBgEdit[cy*BGW+cx]=n;
    if(top<508){if(cx>0){sk[top][0]=cx-1;sk[top][1]=cy;top++;}if(cx<BGW-1){sk[top][0]=cx+1;sk[top][1]=cy;top++;}
      if(cy>0){sk[top][0]=cx;sk[top][1]=cy-1;top++;}if(cy<BGH-1){sk[top][0]=cx;sk[top][1]=cy+1;top++;}}}}
void pBgFloodBlk(uint8_t bx,uint8_t by,uint16_t o,uint16_t n){if(o==n)return;
  uint8_t sk[64][2];int top=0;sk[top][0]=bx;sk[top][1]=by;top++;
  while(top>0){top--;uint8_t cx=sk[top][0],cy=sk[top][1];if(cx>=16||cy>=16||pBgSmpBlk(cx,cy)!=o)continue;pBgFillBlk(cx,cy,n);
    if(top<60){if(cx>0){sk[top][0]=cx-1;sk[top][1]=cy;top++;}if(cx<15){sk[top][0]=cx+1;sk[top][1]=cy;top++;}
      if(cy>0){sk[top][0]=cx;sk[top][1]=cy-1;top++;}if(cy<15){sk[top][0]=cx;sk[top][1]=cy+1;top++;}}}}
void pBgDoSave(){
  if(pSavBG(pBES,pBgEdit)){pCT("Saved!",4,1,PC_HP);delay(500);
    if(mas.actBG==pBES||pBEN){if(pBEN){mas.actBG=pBES;pSavMas();}pLoadActBG();}}
  else pCT("Error!",4,1,PC_ANG);delay(300);pBEL=0;
  pScr=PS_BGPICK;tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);pDirty=true;pND=true;}
void pHBGEd(int16_t tx,int16_t ty){
  if(tx>=PBGRX&&tx<PBGRX+PBGRT&&ty>=PBGRY&&ty<PBGRY+PBGRT){
    uint8_t gx=(tx-PBGRX)/PGP,gy=(ty-PBGRY)/PGP;if(gx<16&&gy<16){
      uint16_t c=petPal[pEdC];
      if(pBEL==0){if(pEdT==0){pBgFillBlk(gx,gy,c);if(pEdM&&gx<16)pBgFillBlk(15-gx,gy,c);}
        else if(pEdT==1){pBgFillBlk(gx,gy,PC_BG);if(pEdM)pBgFillBlk(15-gx,gy,PC_BG);}
        else{uint16_t oc=pBgSmpBlk(gx,gy);pBgFloodBlk(gx,gy,oc,c);pDirty=true;}}
      else{uint8_t px=pBDX+gx,py=pBDY+gy;if(px<BGW&&py<BGH){
        if(pEdT==0){pBgSetPx1(px,py,c);if(pEdM)pBgSetPx1(BGW-1-px,py,c);}
        else if(pEdT==1){pBgSetPx1(px,py,PC_BG);if(pEdM)pBgSetPx1(BGW-1-px,py,PC_BG);}
        else{uint16_t oc=pBgEdit[py*BGW+px];pBgFloodPx(px,py,oc,c);pDirty=true;}}}
      pDrawBGEP2();}return;}
  {int16_t ply=224,plw=18,plsx=(PSW-PPN*plw)/2;
    if(ty>=ply&&ty<ply+plw&&tx>=plsx&&tx<plsx+PPN*plw){pEdC=(tx-plsx)/plw;if(pEdC>=PPN)pEdC=PPN-1;pDirty=true;return;}}
  if(ty>=258&&ty<280){for(uint8_t i=0;i<3;i++)if(tx>=15+i*72&&tx<15+i*72+64){pEdT=i;pDirty=true;return;}}
  if(ty>=290&&ty<316){
    if(pBEL==0){if(tx>=15&&tx<70){for(int i=0;i<BGW*BGH;i++)pBgEdit[i]=PC_BG;pDirty=true;return;}
      if(tx>=80&&tx<160){pBgDoSave();return;}}
    else{if(tx>=4&&tx<32&&pBDX>=PBLK){pBDX-=PBLK;pDirty=true;return;}
      if(tx>=36&&tx<64&&pBDX+16<BGW){pBDX+=PBLK;pDirty=true;return;}
      if(tx>=68&&tx<96&&pBDY>=PBLK){pBDY-=PBLK;pDirty=true;return;}
      if(tx>=100&&tx<128&&pBDY+16<BGH){pBDY+=PBLK;pDirty=true;return;}
      if(tx>=134&&tx<178){pBEL=0;pEdT=0;pDirty=true;return;}
      if(tx>=184&&tx<236){pBgDoSave();return;}}}}

// ── petLoop ─────────────────────────────────────────────────────────────────
void petLoop(){
  unsigned long now=millis();bool inG=(pScr>=PS_MAIN);
  if(inG){if(now-pLI>=PIDMS){pLI+=PIDMS;float r=pIR();if(pAE>=0)r*=pEmos[pAE].m;pet.pts+=(uint32_t)r;}
    if(pAE>=0&&(now-pES)>=PEDUR){pAE=-1;pDirty=true;}}
  bool aT=false;
  if(now-pLA>=50){pLA=now;aT=true;pAF++;pBPv=pBC;pBP+=.1f;if(pBP>6.2832f)pBP-=6.2832f;
    pBC=(int16_t)(sinf(pBP)*3);pBF=(cosf(pBP)<0);
    pAP+=.12f;if(pAP>6.2832f)pAP-=6.2832f;pBT++;if(pBT>=74)pBT=0;
    pWXP=pWX;pWP+=.08f;if(pWP>6.2832f)pWP-=6.2832f;pWX=(int16_t)(sinf(pWP)*20);pWF=(cosf(pWP)<0);}
  int16_t tx=-1,ty=-1;bool tch=false;
  if(touch.touched()&&(now-pLT)>PTDEB){TS_Point p=touch.getPoint();pLT=now;tch=true;
    tx=map(p.x,200,3800,0,PSW);ty=map(p.y,200,3800,0,PSH);tx=constrain(tx,0,PSW-1);ty=constrain(ty,0,PSH-1);}
  switch(pScr){
    case PS_INTRO:if(pDirty){pDrawIntro();pDirty=false;}if(tch)pHIntro(tx,ty);break;
    case PS_EDITOR:if(pDirty){pDrawEd();pDirty=false;}if(tch)pHEd(tx,ty);break;
    case PS_NAMER:if(pDirty){pDrawNm();pDirty=false;}if(tch)pHNm(tx,ty);break;
    case PS_MAIN:if(pDirty){pDrawFullBG();pPE=-2;pDrawPetFull();pDrawOvl();pDirty=false;}
      else if(aT&&inG){pDrawPetFull();pDrawOvl();}break;
    case PS_EMOTES:if(pDirty){pDrawEmoM();pDirty=false;}break;
    case PS_UPG:if(pDirty){pDrawUpgM();pDirty=false;}break;
    case PS_AURAS:if(pDirty){pDrawAurM();pDirty=false;}break;
    case PS_MENU:if(pDirty){pDrawMenuM();pDirty=false;}break;
    case PS_EDIT:if(pDirty){pDrawEditM();pDirty=false;}break;
    case PS_BOXES:if(pDirty){pDrawBoxM();pDirty=false;}break;
    case PS_BGPICK:if(pDirty){pDrawBGPick();pDirty=false;}break;
    case PS_BGED:if(pDirty){pDrawBGEd();pDirty=false;}if(tch)pHBGEd(tx,ty);break;
    default:if(pDirty){tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);pCT("Coming soon",PCY2+60,2,PC_DIM);pDirty=false;}break;
  }
  if(tch&&inG){bool nh=false;
    if(ty>=PNY){for(uint8_t i=0;i<PNNB;i++){if(tx>=pNvB[i].x&&tx<pNvB[i].x+pNvB[i].w){
      pPS2=pScr;pScr=(pScr==pNvB[i].t)?PS_MAIN:pNvB[i].t;
      if(pScr!=pPS2)tft.fillRect(0,PCY2,PSW,PCH2,PC_BG);pDirty=true;pND=true;nh=true;break;}}}
    if(!nh&&ty>=PCY2&&ty<PNY){switch(pScr){
      case PS_MAIN:pHMain(tx,ty);break;case PS_EMOTES:pHEmoT(tx,ty);break;
      case PS_UPG:pHUpgT(tx,ty);break;case PS_AURAS:pHAurT(tx,ty);break;
      case PS_MENU:pHMenuT(tx,ty);break;case PS_EDIT:pHEditT(tx,ty);break;
      case PS_BOXES:pHBoxT(tx,ty);break;case PS_BGPICK:pHBGPickT(tx,ty);break;
      default:break;}}}
  if(inG){if(pet.pts!=pLP){pDrawPBar();pLP=pet.pts;}if(pND){pDrawNav();pND=false;}}
  delay(8);
}

// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  PPP HUB — Main Menu                                                   ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

// Hub menu button layout
struct HubBtn { int16_t x, y, w, h; uint16_t bg, fg; const char *label; PPPMode mode; };

static const HubBtn hubButtons[] = {
    // Row 1: Main two — Paint & Pet
    { 4,  60, 112, 46, 0x07FF, 0x0000, "PAINT",   PPP_PAINT },
    {124,  60, 112, 46, 0xF81F, 0xFFFF, "PET",     PPP_PET },
    // Row 2: Puzzles
    { 4,  112, 74, 38, 0x07E0, 0x0000, "Sudoku",  PPP_SUDOKU },
    { 82, 112, 74, 38, 0x4A69, 0xFFFF, "Mines",   PPP_MINESWEEPER },
    {160, 112, 74, 38, 0x3DEF, 0xFFFF, "Picross", PPP_PICROSS },
    // Row 3: More games + Shop
    { 4,  156, 74, 38, 0x780F, 0xFFFF, "Memory",  PPP_MEMORY },
    { 82, 156, 74, 38, 0xF800, 0xFFFF, "Simon",   PPP_SIMON },
    {160, 156, 74, 38, 0xFEA0, 0x0000, "SHOP",    PPP_SHOP },
};
#define HUB_BTN_COUNT (sizeof(hubButtons)/sizeof(hubButtons[0]))

static void pppDrawHub() {
    // Shop hub themes (bit6=Night 0x1004, bit7=Ocean 0x000A, default 0x1082)
    uint16_t hubBG = 0x1082;
    if ((cpStats.reserved[0] & (1UL<<6)) && (cpStats.reserved[1] & (1UL<<6))) hubBG = 0x2005; // dark purple
    if ((cpStats.reserved[0] & (1UL<<7)) && (cpStats.reserved[1] & (1UL<<7))) hubBG = 0x000A; // deep ocean
    tft.fillScreen(hubBG);

    // Title
    tft.setTextSize(3);
    tft.setTextColor(0xFFE0, hubBG);
    const char *title = "PAINT";
    int16_t tw = strlen(title) * 18;
    tft.setCursor((SCREEN_W - tw) / 2 - 60, 10);
    tft.print(title);
    tft.setTextColor(0xF81F, hubBG);
    tft.print(" PET");
    // Second line
    tft.setTextSize(3);
    tft.setTextColor(0x07E0, hubBG);  // green
    const char *t2 = "PUZZLES";
    tw = strlen(t2) * 18;
    tft.setCursor((SCREEN_W - tw) / 2, 38);
    tft.print(t2);

    // Buttons
    for (int i = 0; i < (int)HUB_BTN_COUNT; i++) {
        const HubBtn &b = hubButtons[i];
        tft.fillRoundRect(b.x, b.y, b.w, b.h, 6, b.bg);
        tft.drawRoundRect(b.x, b.y, b.w, b.h, 6, 0x7BEF);
        tft.setTextSize(2);
        tft.setTextColor(b.fg, b.bg);
        int16_t lw = strlen(b.label) * 12;
        tft.setCursor(b.x + (b.w - lw) / 2, b.y + (b.h - 16) / 2);
        tft.print(b.label);
    }

    // CP / Streak info bar at bottom
    tft.fillRect(0, 200, SCREEN_W, 120, 0x18C3);
    tft.drawFastHLine(0, 200, SCREEN_W, 0x39E7);

    // CP balance — big and prominent
    tft.setTextSize(2);
    tft.setTextColor(0xFEA0, 0x18C3);
    char cpBuf[48];
    snprintf(cpBuf, sizeof(cpBuf), "%lu MP", (unsigned long)cpStats.totalCP);
    tft.setCursor(8, 206);
    tft.print(cpBuf);

    // Streak flame
    tft.setTextSize(1);
    if (cpStats.streak > 0) {
        tft.setTextColor(0xFD20, 0x18C3);
        snprintf(cpBuf, sizeof(cpBuf), "%u day streak x%.1f", cpStats.streak, cpStreakMultiplier());
        tft.setCursor(150, 210);
        tft.print(cpBuf);
    }

    // Variety + solved today
    { uint8_t g = cpStats.gamesPlayedToday; uint8_t cnt = 0;
      while (g) { cnt += g & 1; g >>= 1; }
      tft.setTextColor(0x07E0, 0x18C3);
      snprintf(cpBuf, sizeof(cpBuf), "Today: %u solved, %u types (x%.1f bonus)", 
               cpStats.puzzlesSolvedToday, cnt, cpVarietyBonus());
      tft.setCursor(8, 228);
      tft.print(cpBuf);
    }

    // Pet status
    tft.setTextColor(0xF81F, 0x18C3);
    if (pet.nm[0] && pet.nm[0] != 'P') {
        snprintf(cpBuf, sizeof(cpBuf), "Pet: %s  %lu pts", pet.nm, (unsigned long)pet.pts);
    } else {
        snprintf(cpBuf, sizeof(cpBuf), "Pet: %lu pts", (unsigned long)pet.pts);
    }
    tft.setCursor(8, 244);
    tft.print(cpBuf);

    // Shop items owned count
    { uint8_t owned = 0;
      for (uint8_t i = 0; i < 10; i++) if (cpStats.reserved[0] & (1UL << i)) owned++;
      tft.setTextColor(0xFFE0, 0x18C3);
      snprintf(cpBuf, sizeof(cpBuf), "Shop: %u/10 items  Heap:%dK", owned, (int)(ESP.getFreeHeap()/1024));
      tft.setCursor(8, 260);
      tft.print(cpBuf);
    }

    // Tip text
    tft.setTextColor(0x7BEF, 0x18C3);
    tft.setCursor(8, 280);
    if (cpStats.puzzlesSolvedToday == 0)
        tft.print("Play puzzles to earn MP for your pet!");
    else if (cpStats.streak >= 7)
        tft.print("Great streak! Keep it up for max bonus!");
    else
        tft.print("Try different games for variety bonus!");

    // Credits
    tft.setTextColor(0x4208, 0x18C3);
    tft.setCursor(8, 298);
    tft.print("PPP v1.0  github.com/mikix/nonogram-db");

    pppHubDirty = false;
}

static void pppHubLoop() {
    if (pppHubDirty) { pppDrawHub(); }

    bool touching = touch.tirqTouched() && touch.touched();
    if (!touching) return;

    static unsigned long lastHubTouch = 0;
    unsigned long now = millis();
    if (now - lastHubTouch < 200) return;
    lastHubTouch = now;

    TS_Point p = touch.getPoint();
    int16_t tx = map(p.x, 200, 3800, 0, SCREEN_W);
    int16_t ty = map(p.y, 200, 3800, 0, SCREEN_H);
    tx = constrain(tx, 0, SCREEN_W - 1);
    ty = constrain(ty, 0, SCREEN_H - 1);

    for (int i = 0; i < (int)HUB_BTN_COUNT; i++) {
        const HubBtn &b = hubButtons[i];
        if (tx >= b.x && tx < b.x + b.w && ty >= b.y && ty < b.y + b.h) {
            pppEnterMode(b.mode);
            return;
        }
    }
}

// ── PPP Mode Transitions ────────────────────────────────────────────────────

static void pppEnterPaint() {
    // Allocate canvas (80KB)
    size_t canvasSz = CANVAS_W * CANVAS_H * sizeof(uint16_t);
    canvas = (uint16_t *)heap_caps_malloc(canvasSz, MALLOC_CAP_8BIT);
    if (!canvas) canvas = (uint16_t *)malloc(canvasSz);
    if (!canvas) { tft.drawString("OUT OF MEMORY", 10, 150, 2); while (1) delay(1000); }
    wtpInit();
    for (size_t p = 0; p < CANVAS_W * CANVAS_H; p++) canvas[p] = C_WHITE;
    for (int i = 0; i < MAX_FRAMES; i++) { animStore[i].data = nullptr; animStore[i].size = 0; animFrameDelay[i] = 0; }
    for (int i = 0; i < UNDO_MAX_SLOTS; i++) { undoStack[i].data = nullptr; undoStack[i].size = 0; redoStack[i].data = nullptr; redoStack[i].size = 0; }
    animFrameCount = 1; animCurFrame = 0;
    for (int i = 0; i < 12; i++) customColors[i] = C_WHITE;

    countFiles(); updateStatusCounts();
    pppMode = PPP_PAINT;
    petMode = false;
    drawMainScreen();
}

static void pppExitPaint() {
    // Free paint resources
    saveFile();
    if (canvas) { free(canvas); canvas = nullptr; }
    undoClearAll(); redoClearAll();
    for (int i = 0; i < MAX_FRAMES; i++) {
        if (animStore[i].data) { free(animStore[i].data); animStore[i].data = nullptr; animStore[i].size = 0; }
    }
    if (selBuf) { free(selBuf); selBuf = nullptr; }
    if (selMask) { free(selMask); selMask = nullptr; }
}

static void pppEnterMode(PPPMode mode) {
    // Clean up current mode
    switch (pppMode) {
    case PPP_PAINT:    pppExitPaint(); break;
    case PPP_PET: {
        // Save pet state and free sprite buffers
        if(pSlotEx(pCB,pCS)) pSavSlot(pCB,pCS);
        if(petBuf){petBuf->deleteSprite();delete petBuf;petBuf=nullptr;}
        if(ovlBuf){ovlBuf->deleteSprite();delete ovlBuf;ovlBuf=nullptr;}
        petMode=false;
        break;
    }
    case PPP_SUDOKU:   sudokuExit(); break;
    case PPP_MINESWEEPER: minesweeperExit(); break;
    case PPP_MEMORY:   memoryExit(); break;
    case PPP_SIMON:    simonExit(); break;
    case PPP_PICROSS:  picrossExit(); break;
    case PPP_SHOP:     shopExit(); break;
    default: break;
    }

    // Save CP on mode switch
    cpSave();

    // Enter new mode
    switch (mode) {
    case PPP_HUB:
        pppMode = PPP_HUB;
        pppHubDirty = true;
        pppDrawHub();
        break;
    case PPP_PAINT:
        pppEnterPaint();
        break;
    case PPP_PET:
        // enterPetMode already handles memory alloc
        pppMode = PPP_PET;
        enterPetMode();
        break;
    case PPP_SUDOKU:
        pppMode = PPP_SUDOKU;
        sudokuEnter();
        break;
    case PPP_MINESWEEPER:
        pppMode = PPP_MINESWEEPER;
        minesweeperEnter();
        break;
    case PPP_MEMORY:
        pppMode = PPP_MEMORY;
        memoryEnter();
        break;
    case PPP_SIMON:
        pppMode = PPP_SIMON;
        simonEnter();
        break;
    case PPP_PICROSS:
        pppMode = PPP_PICROSS;
        picrossEnter();
        break;
    case PPP_SHOP:
        pppMode = PPP_SHOP;
        shopEnter();
        break;
    }
}

static void pppReturnToHub() {
    pppEnterMode(PPP_HUB);
}


// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  SUDOKU MODULE                                                          ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

// Grid: 9×9 cells, 26px each = 234px, centered with 3px offset
#define SU_CELL   26
#define SU_GRID_X 3
#define SU_GRID_Y 3
#define SU_GRID_W (SU_CELL * 9)
#define SU_PICK_Y (SU_GRID_Y + SU_GRID_W + 4)
#define SU_PICK_H 28
#define SU_BTN_Y  (SU_PICK_Y + SU_PICK_H + 4)
#define SU_BTN_H  40

// Sudoku colors
#define SU_C_BG       0x1082
#define SU_C_GRID     0x4A69
#define SU_C_THICK    0x9CF3
#define SU_C_CELL     0x18E3
#define SU_C_SEL      0x2A4A
#define SU_C_GIVEN    0xFFFF
#define SU_C_PLAYED   0x07FF
#define SU_C_ERROR    0xF800
#define SU_C_PICKER   0x3186
#define SU_C_PICKSEL  0x07FF
#define SU_C_WIN      0x07E0
#define SU_C_SAME     0x1B4D

static uint8_t suPuzzle[9][9];
static uint8_t suSolution[9][9];
static bool    suGiven[9][9];
static int8_t  suSelR = -1, suSelC = -1;
static uint8_t suSelNum = 0;
static bool    suWon = false;
static uint8_t suDifficulty = 35;
static uint8_t suHintsUsed = 0;
static bool suCPAwarded = false;

enum SuScreen { SU_MENU, SU_GAME };
static SuScreen suScreen = SU_MENU;

bool suIsValid(uint8_t board[9][9], uint8_t r, uint8_t c, uint8_t val) {
    for (uint8_t i = 0; i < 9; i++) {
        if (board[r][i] == val) return false;
        if (board[i][c] == val) return false;
    }
    uint8_t br = (r / 3) * 3, bc = (c / 3) * 3;
    for (uint8_t i = 0; i < 3; i++)
        for (uint8_t j = 0; j < 3; j++)
            if (board[br + i][bc + j] == val) return false;
    return true;
}

bool suFillBoard(uint8_t board[9][9], uint8_t pos) {
    if (pos == 81) return true;
    uint8_t r = pos / 9, c = pos % 9;
    uint8_t digits[9] = {1,2,3,4,5,6,7,8,9};
    for (int i = 8; i > 0; i--) {
        int j = random(0, i + 1);
        uint8_t t = digits[i]; digits[i] = digits[j]; digits[j] = t;
    }
    for (uint8_t d = 0; d < 9; d++) {
        if (suIsValid(board, r, c, digits[d])) {
            board[r][c] = digits[d];
            if (suFillBoard(board, pos + 1)) return true;
            board[r][c] = 0;
        }
    }
    return false;
}

void suGenerate(uint8_t removals) {
    memset(suSolution, 0, sizeof(suSolution));
    suFillBoard(suSolution, 0);
    memcpy(suPuzzle, suSolution, sizeof(suSolution));
    memset(suGiven, true, sizeof(suGiven));
    uint8_t removed = 0;
    uint16_t attempts = 0;
    while (removed < removals && attempts < 300) {
        uint8_t r = random(0, 9), c = random(0, 9);
        if (suPuzzle[r][c] != 0) {
            suPuzzle[r][c] = 0; suGiven[r][c] = false; removed++;
        }
        attempts++;
    }
    suSelR = -1; suSelC = -1; suSelNum = 0; suWon = false; suHintsUsed = 0; suCPAwarded = false;
}

bool suCheckWin() {
    for (uint8_t r = 0; r < 9; r++)
        for (uint8_t c = 0; c < 9; c++)
            if (suPuzzle[r][c] != suSolution[r][c]) return false;
    return true;
}

void suDrawCentered(const char* txt, int16_t x, int16_t y, int16_t w, uint8_t sz, uint16_t fg, uint16_t bg) {
    int16_t tw = strlen(txt) * 6 * sz;
    tft.setTextSize(sz); tft.setTextColor(fg, bg);
    tft.setCursor(x + (w - tw) / 2, y); tft.print(txt);
}

void suDrawGrid() {
    for (uint8_t r = 0; r < 9; r++) {
        for (uint8_t c = 0; c < 9; c++) {
            int16_t x = SU_GRID_X + c * SU_CELL, y = SU_GRID_Y + r * SU_CELL;
            uint16_t bg = SU_C_CELL;
            bool isSel = (r == suSelR && c == suSelC);
            if (suSelR >= 0 && suSelC >= 0 && suPuzzle[suSelR][suSelC] != 0 &&
                suPuzzle[r][c] == suPuzzle[suSelR][suSelC] && !isSel) bg = SU_C_SAME;
            if (suSelR >= 0 && suSelC >= 0 && !isSel) {
                if (r == suSelR || c == suSelC || (r/3 == suSelR/3 && c/3 == suSelC/3))
                    if (bg == SU_C_CELL) bg = 0x1924;
            }
            if (isSel) bg = SU_C_SEL;
            bool isErr = (!suGiven[r][c] && suPuzzle[r][c] != 0 && suPuzzle[r][c] != suSolution[r][c]);
            tft.fillRect(x + 1, y + 1, SU_CELL - 1, SU_CELL - 1, bg);
            if (suPuzzle[r][c] != 0) {
                char num[2] = { (char)('0' + suPuzzle[r][c]), 0 };
                uint16_t fg = suGiven[r][c] ? SU_C_GIVEN : (isErr ? SU_C_ERROR : SU_C_PLAYED);
                suDrawCentered(num, x, y + 6, SU_CELL, 2, fg, bg);
            }
        }
    }
    for (uint8_t i = 0; i <= 9; i++) {
        int16_t x = SU_GRID_X + i * SU_CELL, y = SU_GRID_Y + i * SU_CELL;
        uint16_t color = (i % 3 == 0) ? SU_C_THICK : SU_C_GRID;
        uint8_t thick = (i % 3 == 0) ? 2 : 1;
        tft.fillRect(x, SU_GRID_Y, thick, SU_GRID_W + 1, color);
        tft.fillRect(SU_GRID_X, y, SU_GRID_W + 1, thick, color);
    }
}

void suDrawPicker() {
    for (uint8_t i = 0; i < 9; i++) {
        int16_t x = SU_GRID_X + i * SU_CELL;
        uint16_t bg = (suSelNum == i + 1) ? SU_C_PICKSEL : SU_C_PICKER;
        uint16_t fg = (suSelNum == i + 1) ? 0x0000 : 0xFFFF;
        tft.fillRoundRect(x, SU_PICK_Y, SU_CELL, SU_PICK_H, 3, bg);
        char num[2] = { (char)('1' + i), 0 };
        suDrawCentered(num, x, SU_PICK_Y + 6, SU_CELL, 2, fg, bg);
    }
}

void suDrawButtons() {
    tft.fillRoundRect(SU_GRID_X, SU_BTN_Y, 56, SU_BTN_H, 5, 0x4A69);
    suDrawCentered("ERASE", SU_GRID_X, SU_BTN_Y + 12, 56, 2, 0xFFFF, 0x4A69);
    tft.fillRoundRect(SU_GRID_X + 60, SU_BTN_Y, 56, SU_BTN_H, 5, 0x4A69);
    suDrawCentered("NEW", SU_GRID_X + 60, SU_BTN_Y + 12, 56, 2, 0xFFFF, 0x4A69);
    tft.fillRoundRect(SU_GRID_X + 120, SU_BTN_Y, 56, SU_BTN_H, 5, 0x4208);
    suDrawCentered("HINT", SU_GRID_X + 120, SU_BTN_Y + 12, 56, 2, 0xFEA0, 0x4208);
    tft.fillRoundRect(SU_GRID_X + 180, SU_BTN_Y, 54, SU_BTN_H, 5, 0x780F);
    suDrawCentered("HUB", SU_GRID_X + 180, SU_BTN_Y + 12, 54, 2, 0xFFFF, 0x780F);
}

void suDrawGameScreen() {
    tft.fillScreen(SU_C_BG);
    suDrawGrid(); suDrawPicker(); suDrawButtons();
    if (suWon) {
        tft.fillRoundRect(20, 130, 200, 50, 8, 0x0000);
        tft.drawRoundRect(20, 130, 200, 50, 8, SU_C_WIN);
        suDrawCentered("SOLVED!", 20, 142, 200, 3, SU_C_WIN, 0x0000);
    }
}

// Called once when sudoku is solved
static void suAwardOnce() {
    if (suCPAwarded) return;
    suCPAwarded = true;
    uint16_t base = CP_SUDOKU_EASY;
    if (suDifficulty >= 50) base = CP_SUDOKU_HARD;
    else if (suDifficulty >= 40) base = CP_SUDOKU_MED;
    if (suHintsUsed == 0) base = (uint16_t)(base * 1.25f);
    awardCP(base, 0);
}

void suDrawMenuScreen() {
    tft.fillScreen(SU_C_BG);
    suDrawCentered("SUDOKU", 0, 20, SCREEN_W, 4, SU_C_GIVEN, SU_C_BG);
    // Decorative grid
    int16_t gx = 75, gy = 70;
    for (int i = 0; i <= 3; i++) {
        tft.drawFastHLine(gx, gy + i * 30, 90, SU_C_THICK);
        tft.drawFastVLine(gx + i * 30, gy, 90, SU_C_THICK);
    }
    tft.setTextSize(2); tft.setTextColor(SU_C_PLAYED, SU_C_BG);
    tft.setCursor(gx+9,gy+7); tft.print("5");
    tft.setCursor(gx+39,gy+37); tft.print("3");
    tft.setCursor(gx+69,gy+67); tft.print("7");

    int16_t by = 180;
    tft.fillRoundRect(30, by, 180, 28, 6, 0x0320);
    suDrawCentered("EASY", 30, by + 6, 180, 2, 0xFFFF, 0x0320);
    tft.fillRoundRect(30, by + 34, 180, 28, 6, 0x7BE0);
    suDrawCentered("MEDIUM", 30, by + 40, 180, 2, 0x0000, 0x7BE0);
    tft.fillRoundRect(30, by + 68, 180, 28, 6, 0xF800);
    suDrawCentered("HARD", 30, by + 74, 180, 2, 0xFFFF, 0xF800);
    // Back button
    tft.fillRoundRect(80, by + 108, 80, 28, 6, 0x780F);
    suDrawCentered("HUB", 80, by + 114, 80, 2, 0xFFFF, 0x780F);
}

void suHandleGame(int16_t tx, int16_t ty) {
    // Grid tap
    if (tx >= SU_GRID_X && tx < SU_GRID_X + SU_GRID_W &&
        ty >= SU_GRID_Y && ty < SU_GRID_Y + SU_GRID_W) {
        uint8_t c = (tx - SU_GRID_X) / SU_CELL;
        uint8_t r = (ty - SU_GRID_Y) / SU_CELL;
        if (c < 9 && r < 9) {
            if (suSelR == r && suSelC == c) { suSelR = -1; suSelC = -1; }
            else { suSelR = r; suSelC = c; }
            if (suSelR >= 0 && suSelC >= 0 && !suGiven[suSelR][suSelC] && suSelNum > 0 && !suWon) {
                suPuzzle[suSelR][suSelC] = suSelNum;
                if (suCheckWin()) { suWon = true; suAwardOnce(); }
            }
            suDrawGrid(); suDrawPicker();
            if (suWon) suDrawGameScreen();
        }
        return;
    }
    // Number picker
    if (ty >= SU_PICK_Y && ty < SU_PICK_Y + SU_PICK_H &&
        tx >= SU_GRID_X && tx < SU_GRID_X + SU_GRID_W) {
        uint8_t n = (tx - SU_GRID_X) / SU_CELL;
        if (n < 9) {
            uint8_t newNum = n + 1;
            suSelNum = (suSelNum == newNum) ? 0 : newNum;
            if (suSelR >= 0 && suSelC >= 0 && !suGiven[suSelR][suSelC] && suSelNum > 0 && !suWon) {
                suPuzzle[suSelR][suSelC] = suSelNum;
                if (suCheckWin()) { suWon = true; suAwardOnce(); }
            }
            suDrawGrid(); suDrawPicker();
            if (suWon) suDrawGameScreen();
        }
        return;
    }
    // Buttons
    if (ty >= SU_BTN_Y && ty < SU_BTN_Y + SU_BTN_H) {
        if (tx >= SU_GRID_X && tx < SU_GRID_X + 56) {
            if (suSelR >= 0 && suSelC >= 0 && !suGiven[suSelR][suSelC] && !suWon) {
                suPuzzle[suSelR][suSelC] = 0; suSelNum = 0; suDrawGrid(); suDrawPicker();
            }
            return;
        }
        if (tx >= SU_GRID_X + 60 && tx < SU_GRID_X + 116) {
            suScreen = SU_MENU; suDrawMenuScreen(); return;
        }
        if (tx >= SU_GRID_X + 120 && tx < SU_GRID_X + 176) {
            if (!suWon) {
                uint8_t empties[81]; uint8_t ne = 0;
                for (uint8_t r = 0; r < 9; r++)
                    for (uint8_t c = 0; c < 9; c++)
                        if (suPuzzle[r][c] == 0) empties[ne++] = r * 9 + c;
                if (ne > 0) {
                    uint8_t pick = empties[random(0, ne)];
                    uint8_t r = pick / 9, c = pick % 9;
                    suPuzzle[r][c] = suSolution[r][c]; suGiven[r][c] = true;
                    suSelR = r; suSelC = c; suHintsUsed++;
                    if (suCheckWin()) { suWon = true; suAwardOnce(); }
                    suDrawGrid();
                    if (suWon) suDrawGameScreen();
                }
            }
            return;
        }
        if (tx >= SU_GRID_X + 180) { pppReturnToHub(); return; }
    }
}

void suHandleMenu(int16_t tx, int16_t ty) {
    int16_t by = 180;
    if (tx >= 30 && tx < 210) {
        if (ty >= by && ty < by + 28)         suDifficulty = 30;
        else if (ty >= by + 34 && ty < by + 62) suDifficulty = 42;
        else if (ty >= by + 68 && ty < by + 96) suDifficulty = 52;
        else if (ty >= by + 108 && ty < by + 136) { pppReturnToHub(); return; }
        else return;
        tft.fillScreen(SU_C_BG);
        suDrawCentered("Generating...", 0, 140, SCREEN_W, 2, SU_C_GIVEN, SU_C_BG);
        suGenerate(suDifficulty);
        suScreen = SU_GAME;
        suDrawGameScreen();
    }
}

void sudokuEnter() { suScreen = SU_MENU; suDrawMenuScreen(); }
void sudokuExit() { cpSave(); }
void sudokuInit() {} // nothing extra needed

void sudokuLoop() {
    bool touching = touch.tirqTouched() && touch.touched();
    if (!touching) return;
    static unsigned long lastSuTouch = 0;
    unsigned long now = millis();
    if (now - lastSuTouch < 150) return;
    lastSuTouch = now;

    TS_Point p = touch.getPoint();
    int16_t tx = map(p.x, 200, 3800, 0, SCREEN_W);
    int16_t ty = map(p.y, 200, 3800, 0, SCREEN_H);
    tx = constrain(tx, 0, SCREEN_W - 1);
    ty = constrain(ty, 0, SCREEN_H - 1);

    switch (suScreen) {
        case SU_MENU: suHandleMenu(tx, ty); break;
        case SU_GAME: suHandleGame(tx, ty); break;
    }
}


// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  MINESWEEPER MODULE                                                     ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

#define MS_ROWS   10
#define MS_COLS   8
#define MS_CELL   24
#define MS_OX     ((SCREEN_W - MS_COLS * MS_CELL) / 2)
#define MS_OY     30

static int8_t  msBoard[MS_ROWS][MS_COLS];   // -1=mine, 0-8=adj count
static uint8_t msState[MS_ROWS][MS_COLS];   // 0=hidden, 1=revealed, 2=flagged
static bool    msGameOver = false;
static bool    msWon = false;
static bool    msMsCPAwarded = false;
static uint8_t msMines = 10;
static uint8_t msFlagMode = 0;  // 0=reveal, 1=flag
static unsigned long msLastTap = 0;

enum MsScreen { MS_MENU, MS_GAME };
static MsScreen msScreen = MS_MENU;

void msGenerate() {
    memset(msBoard, 0, sizeof(msBoard));
    memset(msState, 0, sizeof(msState));
    msGameOver = false; msWon = false; msMsCPAwarded = false;
    // Place mines
    uint8_t placed = 0;
    while (placed < msMines) {
        uint8_t r = random(0, MS_ROWS), c = random(0, MS_COLS);
        if (msBoard[r][c] != -1) { msBoard[r][c] = -1; placed++; }
    }
    // Calculate adjacency counts
    for (int r = 0; r < MS_ROWS; r++) for (int c = 0; c < MS_COLS; c++) {
        if (msBoard[r][c] == -1) continue;
        int cnt = 0;
        for (int dr = -1; dr <= 1; dr++) for (int dc = -1; dc <= 1; dc++) {
            int nr = r + dr, nc = c + dc;
            if (nr >= 0 && nr < MS_ROWS && nc >= 0 && nc < MS_COLS && msBoard[nr][nc] == -1) cnt++;
        }
        msBoard[r][c] = cnt;
    }
}

void msReveal(int r, int c) {
    if (r < 0 || r >= MS_ROWS || c < 0 || c >= MS_COLS) return;
    if (msState[r][c] != 0) return;
    msState[r][c] = 1;
    if (msBoard[r][c] == 0) {
        for (int dr = -1; dr <= 1; dr++) for (int dc = -1; dc <= 1; dc++)
            if (dr || dc) msReveal(r + dr, c + dc);
    }
}

bool msCheckWin() {
    for (int r = 0; r < MS_ROWS; r++) for (int c = 0; c < MS_COLS; c++)
        if (msBoard[r][c] != -1 && msState[r][c] != 1) return false;
    return true;
}

void msDrawCell(int r, int c) {
    int16_t x = MS_OX + c * MS_CELL, y = MS_OY + r * MS_CELL;
    if (msState[r][c] == 0) {
        tft.fillRect(x+1, y+1, MS_CELL-2, MS_CELL-2, 0x4A69);
        tft.drawRect(x, y, MS_CELL, MS_CELL, 0x7BEF);
    } else if (msState[r][c] == 2) {
        tft.fillRect(x+1, y+1, MS_CELL-2, MS_CELL-2, 0x4A69);
        tft.drawRect(x, y, MS_CELL, MS_CELL, 0x7BEF);
        tft.setTextSize(2); tft.setTextColor(0xF800, 0x4A69);
        tft.setCursor(x+6, y+4); tft.print("F");
    } else {
        // revealed
        uint16_t bg = 0x18E3;
        tft.fillRect(x+1, y+1, MS_CELL-2, MS_CELL-2, bg);
        tft.drawRect(x, y, MS_CELL, MS_CELL, 0x3186);
        if (msBoard[r][c] == -1) {
            tft.fillCircle(x + MS_CELL/2, y + MS_CELL/2, 6, 0xF800);
        } else if (msBoard[r][c] > 0) {
            const uint16_t numColors[] = {0,0x001F,0x07E0,0xF800,0x000F,0x8000,0x07FF,0x0000,0x7BEF};
            tft.setTextSize(2); tft.setTextColor(numColors[msBoard[r][c]], bg);
            char n[2] = {(char)('0'+msBoard[r][c]), 0};
            tft.setCursor(x+6, y+4); tft.print(n);
        }
    }
}

void msDrawBoard() {
    for (int r = 0; r < MS_ROWS; r++) for (int c = 0; c < MS_COLS; c++) msDrawCell(r, c);
}

void msDrawUI() {
    tft.fillScreen(0x1082);
    tft.setTextSize(2); tft.setTextColor(0xFFFF, 0x1082);
    tft.setCursor(4, 6); tft.print("MINESWEEPER");
    msDrawBoard();
    // Mode toggle and HUB button
    int16_t by = MS_OY + MS_ROWS * MS_CELL + 6;
    uint16_t fBg = msFlagMode ? 0xF800 : 0x4A69;
    tft.fillRoundRect(4, by, 90, 32, 5, fBg);
    tft.setTextSize(2); tft.setTextColor(0xFFFF, fBg);
    tft.setCursor(10, by+8); tft.print(msFlagMode ? "FLAG" : "DIG");
    tft.fillRoundRect(100, by, 64, 32, 5, 0x07E0);
    tft.setTextSize(2); tft.setTextColor(0x0000, 0x07E0);
    tft.setCursor(110, by+8); tft.print("NEW");
    tft.fillRoundRect(170, by, 64, 32, 5, 0x780F);
    tft.setTextSize(2); tft.setTextColor(0xFFFF, 0x780F);
    tft.setCursor(182, by+8); tft.print("HUB");
}

void msDrawMenuScreen() {
    tft.fillScreen(0x1082);
    tft.setTextSize(3); tft.setTextColor(0xFFFF, 0x1082);
    tft.setCursor(20, 40); tft.print("MINES");
    tft.setTextSize(2); tft.setTextColor(0x07FF, 0x1082);
    tft.setCursor(20, 80); tft.print("Select difficulty:");
    int16_t by = 120;
    tft.fillRoundRect(30, by, 180, 32, 6, 0x07E0);
    tft.setTextSize(2); tft.setTextColor(0x0000, 0x07E0);
    tft.setCursor(60, by+8); tft.print("EASY (8)");
    tft.fillRoundRect(30, by+40, 180, 32, 6, 0xFD20);
    tft.setTextColor(0x0000, 0xFD20);
    tft.setCursor(40, by+48); tft.print("MEDIUM (12)");
    tft.fillRoundRect(30, by+80, 180, 32, 6, 0xF800);
    tft.setTextColor(0xFFFF, 0xF800);
    tft.setCursor(50, by+88); tft.print("HARD (16)");
    tft.fillRoundRect(80, by+120, 80, 28, 6, 0x780F);
    tft.setTextColor(0xFFFF, 0x780F);
    tft.setCursor(100, by+126); tft.print("HUB");
}

void minesweeperEnter() { msScreen = MS_MENU; msDrawMenuScreen(); }
void minesweeperExit() { cpSave(); }

void minesweeperLoop() {
    bool touching = touch.tirqTouched() && touch.touched();
    if (!touching) return;
    unsigned long now = millis();
    if (now - msLastTap < 150) return;
    msLastTap = now;

    TS_Point p = touch.getPoint();
    int16_t tx = map(p.x, 200, 3800, 0, SCREEN_W);
    int16_t ty = map(p.y, 200, 3800, 0, SCREEN_H);
    tx = constrain(tx, 0, SCREEN_W-1); ty = constrain(ty, 0, SCREEN_H-1);

    if (msScreen == MS_MENU) {
        int16_t by = 120;
        if (tx >= 30 && tx < 210) {
            if (ty >= by && ty < by+32) msMines = 8;
            else if (ty >= by+40 && ty < by+72) msMines = 12;
            else if (ty >= by+80 && ty < by+112) msMines = 16;
            else if (ty >= by+120 && ty < by+148) { pppReturnToHub(); return; }
            else return;
            msGenerate(); msScreen = MS_GAME; msFlagMode = 0; msDrawUI();
        }
        return;
    }

    // Game screen
    int16_t by = MS_OY + MS_ROWS * MS_CELL + 6;
    // Button bar
    if (ty >= by && ty < by + 32) {
        if (tx >= 4 && tx < 94) { msFlagMode = !msFlagMode; msDrawUI(); return; }
        if (tx >= 100 && tx < 164) { msGenerate(); msFlagMode = 0; msDrawUI(); return; }
        if (tx >= 170 && tx < 234) { pppReturnToHub(); return; }
        return;
    }
    // Grid tap
    if (tx >= MS_OX && tx < MS_OX + MS_COLS * MS_CELL &&
        ty >= MS_OY && ty < MS_OY + MS_ROWS * MS_CELL && !msGameOver && !msWon) {
        int c = (tx - MS_OX) / MS_CELL, r = (ty - MS_OY) / MS_CELL;
        if (r >= 0 && r < MS_ROWS && c >= 0 && c < MS_COLS) {
            if (msFlagMode) {
                if (msState[r][c] == 0) msState[r][c] = 2;
                else if (msState[r][c] == 2) msState[r][c] = 0;
                msDrawCell(r, c);
            } else {
                if (msState[r][c] == 2) return;  // can't dig flagged
                if (msBoard[r][c] == -1) {
                    msGameOver = true;
                    // Reveal all
                    for (int rr = 0; rr < MS_ROWS; rr++) for (int cc = 0; cc < MS_COLS; cc++) msState[rr][cc] = 1;
                    msDrawBoard();
                    tft.fillRoundRect(30, 130, 180, 40, 8, 0x0000);
                    tft.drawRoundRect(30, 130, 180, 40, 8, 0xF800);
                    tft.setTextSize(2); tft.setTextColor(0xF800, 0x0000);
                    tft.setCursor(60, 140); tft.print("BOOM!");
                } else {
                    msReveal(r, c);
                    msDrawBoard();
                    if (msCheckWin()) {
                        msWon = true;
                        tft.fillRoundRect(30, 130, 180, 40, 8, 0x0000);
                        tft.drawRoundRect(30, 130, 180, 40, 8, 0x07E0);
                        tft.setTextSize(2); tft.setTextColor(0x07E0, 0x0000);
                        tft.setCursor(55, 140); tft.print("CLEARED!");
                        if (!msMsCPAwarded) { msMsCPAwarded = true; awardCP(CP_MINESWEEPER, 1); }
                    }
                }
            }
        }
    }
}

// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  MEMORY MATCH MODULE                                                    ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

#define MEM_ROWS 4
#define MEM_COLS 4
#define MEM_TOTAL (MEM_ROWS * MEM_COLS)
#define MEM_CELL 48
#define MEM_GAP 4
#define MEM_OX ((SCREEN_W - MEM_COLS * (MEM_CELL + MEM_GAP) + MEM_GAP) / 2)
#define MEM_OY 40

static uint8_t memCards[MEM_TOTAL];     // symbol index per card
static bool    memRevealed[MEM_TOTAL];  // permanently matched
static int8_t  memFlip1 = -1, memFlip2 = -1;
static uint8_t memMatched = 0;
static unsigned long memFlipTime = 0;
static bool memBusy = false;  // waiting for mismatch hide

static const uint16_t memSymColors[] = {
    0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF, 0xFD20, 0x780F
};

void memShuffle() {
    // Fill pairs
    for (int i = 0; i < MEM_TOTAL; i++) memCards[i] = i / 2;
    // Fisher-Yates shuffle
    for (int i = MEM_TOTAL - 1; i > 0; i--) {
        int j = random(0, i + 1);
        uint8_t t = memCards[i]; memCards[i] = memCards[j]; memCards[j] = t;
    }
    memset(memRevealed, 0, sizeof(memRevealed));
    memFlip1 = -1; memFlip2 = -1; memMatched = 0; memBusy = false;
}

void memDrawCard(int idx) {
    int r = idx / MEM_COLS, c = idx % MEM_COLS;
    int16_t x = MEM_OX + c * (MEM_CELL + MEM_GAP);
    int16_t y = MEM_OY + r * (MEM_CELL + MEM_GAP);
    bool show = memRevealed[idx] || idx == memFlip1 || idx == memFlip2;
    if (show) {
        uint16_t col = memSymColors[memCards[idx] % 8];
        tft.fillRoundRect(x, y, MEM_CELL, MEM_CELL, 4, 0x18E3);
        // Draw a simple shape based on symbol
        int cx = x + MEM_CELL/2, cy = y + MEM_CELL/2;
        switch (memCards[idx]) {
            case 0: tft.fillCircle(cx, cy, 14, col); break;
            case 1: tft.fillRect(cx-10, cy-10, 20, 20, col); break;
            case 2: tft.fillTriangle(cx, cy-14, cx-14, cy+10, cx+14, cy+10, col); break;
            case 3: tft.drawCircle(cx, cy, 14, col); tft.drawCircle(cx, cy, 10, col); break;
            case 4: tft.fillRect(cx-14, cy-4, 28, 8, col); tft.fillRect(cx-4, cy-14, 8, 28, col); break;
            case 5: for(int i=-2;i<=2;i++) tft.drawLine(cx-14,cy+i*5,cx+14,cy+i*5,col); break;
            case 6: tft.fillCircle(cx-6,cy,8,col); tft.fillCircle(cx+6,cy,8,col); break;
            case 7: tft.fillTriangle(cx,cy+14,cx-14,cy-10,cx+14,cy-10,col); break;
        }
    } else {
        tft.fillRoundRect(x, y, MEM_CELL, MEM_CELL, 4, 0x4A69);
        tft.drawRoundRect(x, y, MEM_CELL, MEM_CELL, 4, 0x7BEF);
        tft.setTextSize(2); tft.setTextColor(0x9CF3, 0x4A69);
        tft.setCursor(x+18, y+16); tft.print("?");
    }
}

void memDrawAll() {
    tft.fillScreen(0x1082);
    tft.setTextSize(2); tft.setTextColor(0xF81F, 0x1082);
    tft.setCursor(50, 8); tft.print("MEMORY MATCH");
    for (int i = 0; i < MEM_TOTAL; i++) memDrawCard(i);
    int16_t by = MEM_OY + MEM_ROWS * (MEM_CELL + MEM_GAP) + 8;
    char mb[16]; snprintf(mb, sizeof(mb), "Pairs: %d/%d", memMatched, MEM_TOTAL/2);
    tft.setTextSize(1); tft.setTextColor(0xFFFF, 0x1082);
    tft.setCursor(8, by); tft.print(mb);
    tft.fillRoundRect(160, by-4, 70, 26, 5, 0x780F);
    tft.setTextSize(2); tft.setTextColor(0xFFFF, 0x780F);
    tft.setCursor(172, by); tft.print("HUB");
}

void memoryEnter() { memShuffle(); memDrawAll(); }
void memoryExit() { cpSave(); }

void memoryLoop() {
    // Handle mismatch timeout
    if (memBusy && millis() - memFlipTime > 800) {
        memFlip1 = -1; memFlip2 = -1; memBusy = false;
        memDrawAll();
    }

    bool touching = touch.tirqTouched() && touch.touched();
    if (!touching || memBusy) return;
    static unsigned long lastMemTouch = 0;
    unsigned long now = millis();
    if (now - lastMemTouch < 200) return;
    lastMemTouch = now;

    TS_Point p = touch.getPoint();
    int16_t tx = map(p.x, 200, 3800, 0, SCREEN_W);
    int16_t ty = map(p.y, 200, 3800, 0, SCREEN_H);
    tx = constrain(tx, 0, SCREEN_W-1); ty = constrain(ty, 0, SCREEN_H-1);

    // HUB button
    int16_t by = MEM_OY + MEM_ROWS * (MEM_CELL + MEM_GAP) + 4;
    if (ty >= by && ty < by + 30 && tx >= 160 && tx < 230) { pppReturnToHub(); return; }

    // Card tap
    for (int i = 0; i < MEM_TOTAL; i++) {
        int r = i / MEM_COLS, c = i % MEM_COLS;
        int16_t cx = MEM_OX + c * (MEM_CELL + MEM_GAP);
        int16_t cy = MEM_OY + r * (MEM_CELL + MEM_GAP);
        if (tx >= cx && tx < cx + MEM_CELL && ty >= cy && ty < cy + MEM_CELL) {
            if (memRevealed[i]) break;
            if (i == memFlip1) break;
            if (memFlip1 < 0) {
                memFlip1 = i; memDrawCard(i);
            } else {
                memFlip2 = i; memDrawCard(i);
                // Check match
                if (memCards[memFlip1] == memCards[memFlip2]) {
                    memRevealed[memFlip1] = true; memRevealed[memFlip2] = true;
                    memFlip1 = -1; memFlip2 = -1;
                    memMatched++;
                    if (memMatched >= MEM_TOTAL / 2) {
                        delay(300);
                        tft.fillRoundRect(30, 130, 180, 40, 8, 0x0000);
                        tft.drawRoundRect(30, 130, 180, 40, 8, 0x07E0);
                        tft.setTextSize(2); tft.setTextColor(0x07E0, 0x0000);
                        tft.setCursor(48, 140); tft.print("ALL MATCHED!");
                        awardCP(CP_MEMORY, 3);
                    } else {
                        delay(200);
                        memDrawAll();
                    }
                } else {
                    memFlipTime = millis(); memBusy = true;
                }
            }
            break;
        }
    }
}

// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  SIMON MODULE                                                           ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

#define SI_MAX_SEQ 50

static uint8_t siSequence[SI_MAX_SEQ];
static uint8_t siLen = 0;        // current sequence length
static uint8_t siInput = 0;      // player's position in sequence
static bool    siPlayerTurn = false;
static bool    siGameOver = false;
static uint8_t siHighScore = 0;
static unsigned long siAnimTime = 0;
static uint8_t siAnimIdx = 0;
static bool siAnimating = false;

static const uint16_t siColors[] = { 0xF800, 0x07E0, 0x001F, 0xFFE0 };  // R,G,B,Y
static const uint16_t siDimColors[] = { 0x8000, 0x0400, 0x0010, 0x8400 };

void siDrawButtons(int8_t highlight = -1) {
    int16_t cx = SCREEN_W / 2, cy = 140;
    int s = 50; // half-size of each quadrant
    int gap = 4;
    // Top-left (0=Red), Top-right (1=Green), Bot-left (2=Blue), Bot-right (3=Yellow)
    struct { int x, y; } pos[] = {
        {cx - s - gap, cy - s - gap},
        {cx + gap, cy - s - gap},
        {cx - s - gap, cy + gap},
        {cx + gap, cy + gap}
    };
    for (int i = 0; i < 4; i++) {
        uint16_t col = (i == highlight) ? siColors[i] : siDimColors[i];
        tft.fillRoundRect(pos[i].x, pos[i].y, s, s, 8, col);
        tft.drawRoundRect(pos[i].x, pos[i].y, s, s, 8, 0x7BEF);
    }
}

void siDrawUI() {
    tft.fillScreen(0x1082);
    tft.setTextSize(2); tft.setTextColor(0x07FF, 0x1082);
    tft.setCursor(70, 10); tft.print("SIMON");
    char sb[24]; snprintf(sb, sizeof(sb), "Seq: %u  Best: %u", siLen, siHighScore);
    tft.setTextSize(1); tft.setTextColor(0xFFFF, 0x1082);
    tft.setCursor(40, 36); tft.print(sb);

    if (siPlayerTurn) {
        tft.setTextColor(0x07E0, 0x1082);
        tft.setCursor(60, 50); tft.print("YOUR TURN");
    } else if (!siGameOver) {
        tft.setTextColor(0xFFE0, 0x1082);
        tft.setCursor(60, 50); tft.print("WATCH...");
    }

    siDrawButtons();

    int16_t by = 260;
    tft.fillRoundRect(20, by, 90, 32, 5, 0x07E0);
    tft.setTextSize(2); tft.setTextColor(0x0000, 0x07E0);
    tft.setCursor(40, by+8); tft.print("NEW");
    tft.fillRoundRect(130, by, 90, 32, 5, 0x780F);
    tft.setTextSize(2); tft.setTextColor(0xFFFF, 0x780F);
    tft.setCursor(152, by+8); tft.print("HUB");

    if (siGameOver) {
        tft.fillRoundRect(30, 200, 180, 40, 8, 0x0000);
        tft.drawRoundRect(30, 200, 180, 40, 8, 0xF800);
        tft.setTextSize(2); tft.setTextColor(0xF800, 0x0000);
        tft.setCursor(54, 210); tft.print("WRONG!");
    }
}

void siNewGame() {
    siLen = 0; siInput = 0; siPlayerTurn = false; siGameOver = false;
    // Add first
    siSequence[0] = random(0, 4); siLen = 1;
    siAnimIdx = 0; siAnimating = true; siAnimTime = millis() + 500;
}

void siAddToSequence() {
    if (siLen < SI_MAX_SEQ) {
        siSequence[siLen] = random(0, 4); siLen++;
    }
    siInput = 0; siPlayerTurn = false;
    siAnimIdx = 0; siAnimating = true; siAnimTime = millis() + 500;
    siDrawUI();
}

void simonEnter() { siHighScore = 0; siNewGame(); siDrawUI(); }
void simonExit() { cpSave(); }

void simonLoop() {
    // Animate sequence playback
    if (siAnimating) {
        unsigned long now = millis();
        if (now >= siAnimTime) {
            if (siAnimIdx < siLen) {
                siDrawButtons(siSequence[siAnimIdx]);
                siAnimTime = now + 400;
                siAnimIdx++;
            } else {
                siAnimating = false;
                siPlayerTurn = true;
                siDrawButtons();
                siDrawUI();
            }
        }
        return;
    }

    bool touching = touch.tirqTouched() && touch.touched();
    if (!touching) return;
    static unsigned long lastSiTouch = 0;
    unsigned long now = millis();
    if (now - lastSiTouch < 200) return;
    lastSiTouch = now;

    TS_Point p = touch.getPoint();
    int16_t tx = map(p.x, 200, 3800, 0, SCREEN_W);
    int16_t ty = map(p.y, 200, 3800, 0, SCREEN_H);
    tx = constrain(tx, 0, SCREEN_W-1); ty = constrain(ty, 0, SCREEN_H-1);

    // Buttons
    int16_t by = 260;
    if (ty >= by && ty < by + 32) {
        if (tx >= 20 && tx < 110) { siNewGame(); siDrawUI(); return; }
        if (tx >= 130 && tx < 220) { pppReturnToHub(); return; }
        return;
    }

    if (!siPlayerTurn || siGameOver) return;

    // Detect which quadrant was pressed
    int16_t cx = SCREEN_W / 2, cy = 140;
    int s = 50, gap = 4;
    struct { int x, y; } pos[] = {
        {cx - s - gap, cy - s - gap}, {cx + gap, cy - s - gap},
        {cx - s - gap, cy + gap}, {cx + gap, cy + gap}
    };
    for (int i = 0; i < 4; i++) {
        if (tx >= pos[i].x && tx < pos[i].x + s && ty >= pos[i].y && ty < pos[i].y + s) {
            siDrawButtons(i);
            delay(150);
            siDrawButtons();

            if (i == siSequence[siInput]) {
                siInput++;
                if (siInput >= siLen) {
                    // Completed! Next round
                    if (siLen > siHighScore) siHighScore = siLen;
                    awardCP((uint16_t)siLen, 5);
                    delay(300);
                    siAddToSequence();
                }
            } else {
                siGameOver = true;
                if (siLen > siHighScore) siHighScore = siLen;
                siDrawUI();
            }
            return;
        }
    }
}


// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  PICROSS MODULE (Nonogram)                                              ║
// ║  Pre-made puzzles only — no generative art. 5×5 and 5×10 grids.        ║
// ║  Puzzles sourced from webpbn.com (CC-BY-3.0, Jan Wolter)               ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

#define PC_MAX_W 10
#define PC_MAX_H 10
#define PC_MAX_CLUES 5  // max clue numbers per row/col

// Puzzle definition structure
struct PicrossPuzzle {
    uint8_t w, h;
    const char *name;
    uint8_t rowClues[PC_MAX_H][PC_MAX_CLUES];  // 0-terminated
    uint8_t colClues[PC_MAX_W][PC_MAX_CLUES];
    uint32_t solution[PC_MAX_H];  // bitmask per row (bit 0 = leftmost)
};

// ── Pre-made Puzzle Collection ──────────────────────────────────────────────
// 5×5 puzzles: classic patterns
static const PicrossPuzzle pcPuzzles[] = {
    // 0: Heart (5x5)
    { 5, 5, "Heart",
      {{1,1,0,0,0},{5,0,0,0,0},{5,0,0,0,0},{3,0,0,0,0},{1,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{2,0,0,0,0},{4,0,0,0,0},{4,0,0,0,0},{4,0,0,0,0},{2,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b01010,0b11111,0b11111,0b01110,0b00100}
    },
    // 1: Arrow (5x5)
    { 5, 5, "Arrow",
      {{1,0,0,0,0},{2,0,0,0,0},{5,0,0,0,0},{2,0,0,0,0},{1,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{1,0,0,0,0},{1,0,0,0,0},{5,0,0,0,0},{3,0,0,0,0},{1,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b00100,0b00110,0b11111,0b00110,0b00100}
    },
    // 2: Cup (5x5)
    { 5, 5, "Cup",
      {{5,0,0,0,0},{1,1,0,0,0},{1,1,0,0,0},{1,1,0,0,0},{1,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{3,0,0,0,0},{1,1,0,0,0},{1,1,0,0,0},{1,1,0,0,0},{3,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b11111,0b10001,0b10001,0b01010,0b00100}
    },
    // 3: House (5x5)
    { 5, 5, "House",
      {{1,0,0,0,0},{3,0,0,0,0},{5,0,0,0,0},{1,1,1,0,0},{1,1,1,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{3,0,0,0,0},{2,0,0,0,0},{5,0,0,0,0},{2,0,0,0,0},{3,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b00100,0b01110,0b11111,0b10101,0b10101}
    },
    // 4: Stairs (5x5)
    { 5, 5, "Stairs",
      {{1,0,0,0,0},{2,0,0,0,0},{3,0,0,0,0},{4,0,0,0,0},{5,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{5,0,0,0,0},{4,0,0,0,0},{3,0,0,0,0},{2,0,0,0,0},{1,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b10000,0b11000,0b11100,0b11110,0b11111}
    },
    // 5: Anchor (5x5)
    { 5, 5, "Anchor",
      {{1,0,0,0,0},{3,0,0,0,0},{1,0,0,0,0},{1,1,1,0,0},{3,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{1,0,0,0,0},{1,1,0,0,0},{5,0,0,0,0},{1,1,0,0,0},{1,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b00100,0b01110,0b00100,0b10101,0b01110}
    },
    // 6: Mushroom (5x5)
    { 5, 5, "Mushroom",
      {{3,0,0,0,0},{5,0,0,0,0},{1,1,1,0,0},{1,0,0,0,0},{3,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{2,0,0,0,0},{2,1,0,0,0},{5,0,0,0,0},{2,1,0,0,0},{2,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b01110,0b11111,0b10101,0b00100,0b01110}
    },
    // 7: Flag (5x5)
    { 5, 5, "Flag",
      {{4,0,0,0,0},{4,0,0,0,0},{1,0,0,0,0},{1,0,0,0,0},{1,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {{5,0,0,0,0},{2,0,0,0,0},{2,0,0,0,0},{2,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0}},
      {0b11110,0b11110,0b10000,0b10000,0b10000}
    },
};
#define PC_PUZZLE_COUNT (sizeof(pcPuzzles)/sizeof(pcPuzzles[0]))

// Runtime state
static uint8_t pcGrid[PC_MAX_H][PC_MAX_W];   // 0=blank, 1=filled, 2=X-mark
static uint8_t pcCurPuzzle = 0;
static bool pcWon = false;
static bool pcDirty = true;
static bool pcCPAwarded = false;

#define CP_PICROSS_5 7
#define CP_PICROSS_10 12

static int16_t pcCellSize() {
    const PicrossPuzzle &p = pcPuzzles[pcCurPuzzle];
    if (p.h <= 5) return 32;
    return 24;
}

static int16_t pcGridX() {
    const PicrossPuzzle &p = pcPuzzles[pcCurPuzzle];
    return 60; // leave room for row clues
}

static int16_t pcGridY() {
    const PicrossPuzzle &p = pcPuzzles[pcCurPuzzle];
    if (p.h <= 5) return 80;
    return 60;
}

static void pcCheckWin() {
    const PicrossPuzzle &p = pcPuzzles[pcCurPuzzle];
    for (uint8_t r = 0; r < p.h; r++) {
        uint32_t rowBits = 0;
        for (uint8_t c = 0; c < p.w; c++) {
            if (pcGrid[r][c] == 1) rowBits |= (1 << (p.w - 1 - c));
        }
        if (rowBits != p.solution[r]) return;
    }
    pcWon = true;
    if (!pcCPAwarded) {
        pcCPAwarded = true;
        uint16_t base = (p.h > 5) ? CP_PICROSS_10 : CP_PICROSS_5;
        awardCP(base, 6);
    }
}

static void pcDrawClue(int16_t x, int16_t y, const uint8_t *clues, bool isRow) {
    tft.setTextSize(1);
    tft.setTextColor(0xFFFF);
    if (isRow) {
        // Draw clues right-aligned before the grid
        char buf[20] = "";
        for (int i = 0; i < PC_MAX_CLUES && clues[i] > 0; i++) {
            char tmp[6];
            if (i > 0) strcat(buf, " ");
            snprintf(tmp, sizeof(tmp), "%u", clues[i]);
            strcat(buf, tmp);
        }
        if (buf[0] == '\0') strcpy(buf, "0");
        int16_t tw = (int16_t)strlen(buf) * 6;
        tft.setCursor(x - tw - 3, y);
        tft.print(buf);
    } else {
        // Draw clues bottom-aligned above the column
        int cnt = 0;
        for (int i = 0; i < PC_MAX_CLUES && clues[i] > 0; i++) cnt++;
        if (cnt == 0) cnt = 1;
        for (int i = 0; i < cnt; i++) {
            char tmp[4];
            snprintf(tmp, sizeof(tmp), "%u", (i < PC_MAX_CLUES && clues[i] > 0) ? clues[i] : 0);
            tft.setCursor(x + 2, y - (cnt - i) * 10);
            tft.print(tmp);
        }
    }
}

static void pcDrawBoard() {
    const PicrossPuzzle &p = pcPuzzles[pcCurPuzzle];
    int16_t cs = pcCellSize();
    int16_t gx = pcGridX();
    int16_t gy = pcGridY();

    tft.fillScreen(0x0000);

    // Title
    tft.setTextSize(2);
    tft.setTextColor(0x07E0, 0x0000);
    tft.setCursor(10, 4);
    tft.print("PICROSS");
    tft.setTextSize(1);
    tft.setTextColor(0xC618, 0x0000);
    tft.setCursor(110, 8);
    char info[24];
    snprintf(info, sizeof(info), "#%u/%u  %ux%u", pcCurPuzzle + 1, (uint8_t)PC_PUZZLE_COUNT, p.w, p.h);
    tft.print(info);

    // Column clues
    for (uint8_t c = 0; c < p.w; c++) {
        pcDrawClue(gx + c * cs, gy, p.colClues[c], false);
    }

    // Row clues and grid
    for (uint8_t r = 0; r < p.h; r++) {
        int16_t cy = gy + r * cs;
        pcDrawClue(gx, cy + cs / 2 - 4, p.rowClues[r], true);
        for (uint8_t c = 0; c < p.w; c++) {
            int16_t cx = gx + c * cs;
            tft.drawRect(cx, cy, cs, cs, 0x4208);
            if (pcGrid[r][c] == 1) {
                tft.fillRect(cx + 1, cy + 1, cs - 2, cs - 2, 0x07FF);
            } else if (pcGrid[r][c] == 2) {
                // X mark
                tft.drawLine(cx + 3, cy + 3, cx + cs - 4, cy + cs - 4, 0xF800);
                tft.drawLine(cx + cs - 4, cy + 3, cx + 3, cy + cs - 4, 0xF800);
            }
        }
    }

    // Buttons — fixed at bottom of screen
    int16_t btnY = 290;
    // If grid fits, place right below it
    int16_t gridBottom = gy + p.h * cs + 6;
    if (gridBottom < btnY) btnY = gridBottom;
    tft.fillRoundRect(4, btnY, 56, 28, 4, 0x4208);
    tft.setTextColor(0xFFFF); tft.setTextSize(1);
    tft.setCursor(10, btnY + 10); tft.print("< PREV");

    tft.fillRoundRect(64, btnY, 56, 28, 4, 0x4208);
    tft.setCursor(72, btnY + 10); tft.print("NEXT >");

    tft.fillRoundRect(124, btnY, 56, 28, 4, 0xF800);
    tft.setCursor(134, btnY + 10); tft.print("CLEAR");

    tft.fillRoundRect(184, btnY, 52, 28, 4, 0x39E7);
    tft.setCursor(196, btnY + 10); tft.print("HUB");

    if (pcWon) {
        tft.setTextSize(2);
        tft.setTextColor(0xFFE0);
        tft.setCursor(60, btnY + 34);
        tft.print(p.name);
        tft.setTextSize(1);
        tft.setCursor(60, btnY + 54);
        tft.print("SOLVED! +MP");
    }
}

void picrossEnter() {
    memset(pcGrid, 0, sizeof(pcGrid));
    pcWon = false;
    pcDirty = true;
    pcCPAwarded = false;
    pcDrawBoard();
}

void picrossExit() { cpSave(); }

void picrossLoop() {
    if (pcDirty) { pcDrawBoard(); pcDirty = false; }

    if (!touch.touched()) return;
    TS_Point pt = touch.getPoint();
    int16_t tx = map(pt.x, 200, 3800, 0, 240);
    int16_t ty = map(pt.y, 200, 3800, 0, 320);

    const PicrossPuzzle &p = pcPuzzles[pcCurPuzzle];
    int16_t cs = pcCellSize();
    int16_t gx = pcGridX();
    int16_t gy = pcGridY();
    int16_t btnY = 290;
    int16_t gridBottom = gy + p.h * cs + 6;
    if (gridBottom < btnY) btnY = gridBottom;

    // Grid touch
    if (tx >= gx && ty >= gy && !pcWon) {
        int8_t c = (tx - gx) / cs;
        int8_t r = (ty - gy) / cs;
        if (c >= 0 && c < p.w && r >= 0 && r < p.h) {
            // Cycle: blank → filled → X → blank
            pcGrid[r][c] = (pcGrid[r][c] + 1) % 3;
            pcCheckWin();
            pcDirty = true;
            delay(150);
            return;
        }
    }

    // Button touches
    if (ty >= btnY && ty <= btnY + 28) {
        if (tx >= 4 && tx <= 60) {
            // PREV
            pcCurPuzzle = (pcCurPuzzle == 0) ? PC_PUZZLE_COUNT - 1 : pcCurPuzzle - 1;
            memset(pcGrid, 0, sizeof(pcGrid));
            pcWon = false; pcCPAwarded = false; pcDirty = true;
        } else if (tx >= 64 && tx <= 120) {
            // NEXT
            pcCurPuzzle = (pcCurPuzzle + 1) % PC_PUZZLE_COUNT;
            memset(pcGrid, 0, sizeof(pcGrid));
            pcWon = false; pcCPAwarded = false; pcDirty = true;
        } else if (tx >= 124 && tx <= 180) {
            // CLEAR
            memset(pcGrid, 0, sizeof(pcGrid));
            pcWon = false; pcCPAwarded = false; pcDirty = true;
        } else if (tx >= 184 && tx <= 236) {
            // HUB
            pppReturnToHub();
            return;
        }
        delay(200);
    }
}



// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║  CP SHOP — Buy & toggle cosmetics + perks with Care Points             ║
// ║  reserved[0] = owned bitmask, reserved[1] = active bitmask             ║
// ║  reserved[2] = total CP spent                                           ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

// Shop items stored in cpStats.reserved[] bits
// reserved[0] = owned bitmask, reserved[1] = active bitmask, reserved[2] = total spent

struct ShopItem {
    const char *name;
    const char *desc;
    uint16_t cost;
    uint16_t color;
    bool toggleable;  // can be turned on/off after purchase
};

static const ShopItem shopItems[] = {
    {"Gold Glow",   "Sparkles around pet",  50,  0xFEA0, true },
    {"Neon Outline","Cyan border on pet",  100,  0x07FF, true },
    {"Heart Trail", "Hearts when tapped",  150,  0xF81F, true },
    {"Star Crown",  "Star above pet",      200,  0xFFE0, true },
    {"Double Tap",  "2x pts per tap",       80,  0x07E0, true },
    {"Double MP",   "2x MP from puzzles",  120,  0xFD20, true },
    {"Night Hub",   "Dark purple hub",      60,  0x39E7, true },
    {"Ocean Hub",   "Deep blue hub",        60,  0x051F, true },
};
#define SHOP_ITEM_COUNT 8

static uint8_t shopScroll = 0;
static bool shopDirty = true;

// ── Shop state helpers ──
static void shopToggle(uint8_t idx) {
    if (!shopOwned(idx)) return;
    cpStats.reserved[1] ^= (1UL << idx);
    // Themes are mutually exclusive: turning one on turns others off
    if (idx == SHOP_NIGHT_HUB || idx == SHOP_OCEAN_HUB) {
        uint8_t other = (idx == SHOP_NIGHT_HUB) ? SHOP_OCEAN_HUB : SHOP_NIGHT_HUB;
        if (shopActive(idx)) cpStats.reserved[1] &= ~(1UL << other);
    }
    cpStatsDirty = true;
}
static void shopBuy(uint8_t idx) {
    if (idx >= SHOP_ITEM_COUNT || shopOwned(idx)) return;
    if (cpStats.totalCP < shopItems[idx].cost) return;
    cpStats.totalCP -= shopItems[idx].cost;
    cpStats.reserved[2] += shopItems[idx].cost;
    cpStats.reserved[0] |= (1UL << idx);
    cpStats.reserved[1] |= (1UL << idx);  // auto-enable on purchase
    cpStatsDirty = true;
    if (_petPtsPtr && *_petPtsPtr >= shopItems[idx].cost)
        *_petPtsPtr -= shopItems[idx].cost;
}

// ── Drawing ─────────────────────────────────────────────────────────────────
static void shopDrawScreen() {
    tft.fillScreen(0x1082);
    tft.setTextSize(2);
    tft.setTextColor(0xFFE0, 0x1082);
    tft.setCursor(60, 4);
    tft.print("MP SHOP");

    tft.setTextSize(1);
    tft.setTextColor(0x07FF, 0x1082);
    char bal[24];
    snprintf(bal, sizeof(bal), "Balance: %lu MP", (unsigned long)cpStats.totalCP);
    tft.setCursor(70, 24);
    tft.print(bal);

    // Show 4 items at a time
    for (uint8_t i = 0; i < 4 && (shopScroll + i) < SHOP_ITEM_COUNT; i++) {
        uint8_t idx = shopScroll + i;
        const ShopItem &item = shopItems[idx];
        int16_t y = 40 + i * 58;
        bool owned = shopOwned(idx);
        bool active = shopActive(idx);
        bool canBuy = (!owned && cpStats.totalCP >= item.cost);

        // Card background
        uint16_t bg = owned ? (active ? 0x1883 : 0x1042) : (canBuy ? 0x18C3 : 0x0841);
        tft.fillRoundRect(4, y, 232, 52, 6, bg);
        tft.drawRoundRect(4, y, 232, 52, 6, active ? 0xFFFF : item.color);

        // Color indicator
        tft.fillCircle(20, y + 14, 8, item.color);
        if (active) tft.drawCircle(20, y + 14, 9, 0xFFFF);

        // Name
        tft.setTextSize(1);
        tft.setTextColor(owned ? (active ? 0xFFFF : 0x7BEF) : 0xFFFF);
        tft.setCursor(34, y + 4);
        tft.print(item.name);

        // Description
        tft.setTextColor(0xC618);
        tft.setCursor(34, y + 16);
        tft.print(item.desc);

        // Status line + action button
        if (owned) {
            // Toggle ON/OFF button
            uint16_t btnC = active ? 0x07E0 : 0xC618;
            tft.fillRoundRect(34, y + 30, 44, 16, 3, btnC);
            tft.setTextColor(active ? 0x0000 : 0xFFFF);
            tft.setCursor(40, y + 34);
            tft.print(active ? "ON" : "OFF");

            tft.setTextColor(0x4A69);
            tft.setCursor(86, y + 34);
            tft.print("owned");
        } else {
            // Price
            tft.setTextColor(canBuy ? 0xFFE0 : 0xF800);
            char pr[12];
            snprintf(pr, sizeof(pr), "%u MP", item.cost);
            tft.setCursor(34, y + 34);
            tft.print(pr);

            if (canBuy) {
                tft.fillRoundRect(160, y + 28, 70, 20, 3, 0x07E0);
                tft.setTextColor(0x0000);
                tft.setCursor(178, y + 33);
                tft.print("BUY");
            }
        }
    }

    // Scroll indicators
    tft.setTextSize(1);
    if (shopScroll > 0) {
        tft.setTextColor(0xFFFF, 0x1082);
        tft.setCursor(110, 34); tft.print("^ UP ^");
    }
    if (shopScroll + 4 < SHOP_ITEM_COUNT) {
        tft.setTextColor(0xFFFF, 0x1082);
        tft.setCursor(100, 280); tft.print("v DOWN v");
    }

    // HUB button
    tft.fillRoundRect(80, 294, 80, 24, 4, 0x39E7);
    tft.setTextSize(2);
    tft.setTextColor(0xFFFF);
    tft.setCursor(100, 298);
    tft.print("HUB");
}

void shopEnter() { shopScroll = 0; shopDirty = true; }
void shopExit() { cpSave(); }

void shopLoop() {
    if (shopDirty) { shopDrawScreen(); shopDirty = false; }

    if (!touch.touched()) return;
    TS_Point pt = touch.getPoint();
    int16_t tx = map(pt.x, 200, 3800, 0, 240);
    int16_t ty = map(pt.y, 200, 3800, 0, 320);

    // HUB button
    if (ty >= 294 && ty <= 318 && tx >= 80 && tx <= 160) {
        pppReturnToHub();
        delay(200);
        return;
    }

    // Scroll
    if (ty >= 30 && ty <= 42 && shopScroll > 0) {
        shopScroll--;
        shopDirty = true;
        delay(200);
        return;
    }
    if (ty >= 275 && ty <= 290 && shopScroll + 4 < SHOP_ITEM_COUNT) {
        shopScroll++;
        shopDirty = true;
        delay(200);
        return;
    }

    // Item interactions
    for (uint8_t i = 0; i < 4 && (shopScroll + i) < SHOP_ITEM_COUNT; i++) {
        uint8_t idx = shopScroll + i;
        int16_t y = 40 + i * 58;
        if (ty < y || ty > y + 52) continue;

        if (shopOwned(idx)) {
            // Tap anywhere on card to toggle
            if (tx >= 4 && tx <= 236) {
                shopToggle(idx);
                shopDirty = true;
                delay(200);
                return;
            }
        } else {
            // BUY button
            if (tx >= 160 && tx <= 230 && ty >= y + 28 && ty <= y + 48) {
                if (cpStats.totalCP >= shopItems[idx].cost) {
                    shopBuy(idx);
                    shopDirty = true;
                    delay(200);
                    return;
                }
            }
        }
    }
}
