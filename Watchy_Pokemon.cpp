#include "Watchy_Pokemon.h"
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <SPIFFS.h>
#include "wtp_protocol.h"

// For custom deep sleep control
#include <driver/gpio.h>
#include <esp_sleep.h>

// ── RTC-retained state (survives deep sleep) ──────────────────────────────────
RTC_DATA_ATTR int    currentFaceIndex  = 0;
RTC_DATA_ATTR bool   showTimeOverlay   = true;
RTC_DATA_ATTR bool   autoCycle         = true;

// ── SPIFFS ────────────────────────────────────────────────────────────────────
static uint8_t spiffsMeta[WTP_MAX_SLOTS] = {0};
static bool    spiffsBegun = false;

static void ensureSpiffs() {
    if (!spiffsBegun) { SPIFFS.begin(true); spiffsBegun = true; }
}
static void loadMeta() {
    ensureSpiffs();
    memset(spiffsMeta, 0, sizeof(spiffsMeta));
    File f = SPIFFS.open("/wf/meta.dat", "r");
    if (f) { f.read(spiffsMeta, WTP_MAX_SLOTS); f.close(); }
}
static void saveMeta() {
    ensureSpiffs();
    SPIFFS.mkdir("/wf");
    File f = SPIFFS.open("/wf/meta.dat", "w");
    if (f) { f.write(spiffsMeta, WTP_MAX_SLOTS); f.close(); }
}
static int countSpiffsSlots() {
    int n = 0;
    for (int i = 0; i < WTP_MAX_SLOTS; i++) if (spiffsMeta[i]) n++;
    return n;
}
static int totalFaces() {
    return countSpiffsSlots() + NUM_SLIDESHOW_IMAGES;
}
// Returns true (+ sets *outSlot) if faceIdx maps to a SPIFFS slot.
// Returns false (+ sets *outProgmem) if it maps to a PROGMEM image.
static bool resolveFace(int idx, int *outSlot, int *outProgmem) {
    int si = 0;
    for (int i = 0; i < WTP_MAX_SLOTS; i++) {
        if (spiffsMeta[i]) {
            if (si == idx) { if (outSlot) *outSlot = i; return true; }
            si++;
        }
    }
    if (outProgmem) *outProgmem = (idx - si) % NUM_SLIDESHOW_IMAGES;
    return false;
}

// ── Button polling helper (active HIGH on Watchy v2) ──────────────────────────
static int pollButton() {
    if (digitalRead(MENU_BTN_PIN)) return MENU_BTN_PIN;
    if (digitalRead(BACK_BTN_PIN)) return BACK_BTN_PIN;
    if (digitalRead(UP_BTN_PIN))   return UP_BTN_PIN;
    if (digitalRead(DOWN_BTN_PIN)) return DOWN_BTN_PIN;
    return 0;
}
static void waitRelease() {
    while (pollButton()) delay(10);
    delay(50); // debounce
}
static int waitButton() {
    // Wait for all buttons released first
    waitRelease();
    // Then wait for a press
    int btn = 0;
    while (!btn) { btn = pollButton(); delay(10); }
    waitRelease();
    return btn;
}

// ── Deep sleep helper: buttons only (no 60s RTC wake) ───────────────────────
// Watchy's stock deepSleep() always enables RTC wake (EXT0 on V1/V2, TIMER on V3).
// When BOTH the clock overlay and auto-cycle are OFF, we want *only* button wake.
static void deepSleepButtonsOnly() {
    // Put the EPD into lowest power state
    Watchy::display.hibernate();

    // Make sure RTC INT isn't stuck asserted low from a previous alarm
    // (clears alarm flag; on PCF8563 this also schedules the next alarm minute,
    // but since we disable RTC wake sources below, it won't wake the ESP32).
    Watchy::RTC.clearAlarm();

    // Match Watchy library behavior: set most GPIOs to INPUT to avoid leakage.
    // (Same ignore mask Watchy uses.)
    const uint64_t ignore = 0b11110001000000110000100111000010ULL;
    for (int i = 0; i < GPIO_NUM_MAX; i++) {
        if ((ignore >> i) & 0b1) continue;
        pinMode(i, INPUT);
    }

    // Start from a clean slate, then enable ONLY button wake.
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

#ifdef ARDUINO_ESP32S3_DEV
    // Watchy v3 buttons wake on LOW
    esp_sleep_enable_ext1_wakeup(BTN_PIN_MASK, ESP_EXT1_WAKEUP_ANY_LOW);
    rtc_gpio_set_direction((gpio_num_t)UP_BTN_PIN, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en((gpio_num_t)UP_BTN_PIN);
#else
    // Watchy v1/v1.5/v2 buttons wake on HIGH
    esp_sleep_enable_ext1_wakeup(BTN_PIN_MASK, ESP_EXT1_WAKEUP_ANY_HIGH);
#endif

    esp_deep_sleep_start();
}

// ── WTP receive ───────────────────────────────────────────────────────────────
static volatile bool wtpRxPktPending = false;
static uint8_t       wtpRxBuf[250]  = {0};
static int           wtpRxLen       = 0;
static uint8_t       cydMAC[6]      = {0};
static bool          cydKnown       = false;
static esp_now_peer_info_t cydPeer;
static bool          cydPeerAdded   = false;
static uint8_t      *rxImageBuf     = nullptr;
static uint8_t       rxTargetSlot   = 0;
static uint8_t       rxExpected     = 0;
static uint32_t      rxExpCrc       = 0;

static void IRAM_ATTR wtpRxRecvCb(const esp_now_recv_info_t *info,
                                   const uint8_t *data, int len) {
    if (len < 2 || data[0] != WTP_MAGIC) return;
    if (!cydKnown && info && info->src_addr) {
        memcpy(cydMAC, info->src_addr, 6);
        cydKnown = true;
    }
    if (len <= (int)sizeof(wtpRxBuf)) {
        memcpy((void *)wtpRxBuf, data, len);
        wtpRxLen = len;
        wtpRxPktPending = true;
    }
}
static void rxSend(const void *pkt, size_t sz) {
    if (!cydKnown) return;
    if (!cydPeerAdded) {
        memset(&cydPeer, 0, sizeof(cydPeer));
        memcpy(cydPeer.peer_addr, cydMAC, 6);
        cydPeer.channel = WTP_CHANNEL;
        cydPeer.encrypt = false;
        if (esp_now_add_peer(&cydPeer) == ESP_OK) cydPeerAdded = true;
        else return;
    }
    esp_now_send(cydMAC, (const uint8_t *)pkt, sz);
}
static void rxSendAck(uint8_t i)   { WtpAck  a={WTP_MAGIC,WTP_ACK, i,{0,0,0}}; rxSend(&a,sizeof(a)); }
static void rxSendNak(uint8_t i)   { WtpNak  n={WTP_MAGIC,WTP_NAK, i,{0,0,0}}; rxSend(&n,sizeof(n)); }
static void rxSendDone(uint8_t s)  { WtpDone d={WTP_MAGIC,WTP_DONE,s,{0,0,0}}; rxSend(&d,sizeof(d)); }
static void rxSendError(uint8_t c) { WtpError e={WTP_MAGIC,WTP_ERROR,c,{0,0,0}};rxSend(&e,sizeof(e)); }
static void rxSendPong() {
    WtpPong p; p.magic=WTP_MAGIC; p.type=WTP_PONG;
    p.num_slots=WTP_MAX_SLOTS; p.slots_free=0;
    for(int i=0;i<WTP_MAX_SLOTS;i++) if(!spiffsMeta[i]) p.slots_free|=(1<<i);
    memset(p.pad,0,sizeof(p.pad)); rxSend(&p,sizeof(p));
}
static bool runReceiveMode(uint8_t targetSlot) {
    ensureSpiffs();
    rxExpected=0; cydKnown=false; cydPeerAdded=false; rxTargetSlot=targetSlot;
    rxImageBuf=(uint8_t*)malloc(WTP_IMAGE_BYTES);
    if(!rxImageBuf){rxSendError(WTP_ERR_OOM);return false;}
    memset(rxImageBuf,0,WTP_IMAGE_BYTES);
    unsigned long deadline=millis()+WTP_TIMEOUT_MS;
    while(millis()<deadline){
        if(!wtpRxPktPending){delay(5);continue;}
        uint8_t buf[250]; int len;
        noInterrupts();
        memcpy(buf,(const void*)wtpRxBuf,wtpRxLen);
        len=wtpRxLen; wtpRxPktPending=false;
        interrupts();
        if(len<2||buf[0]!=WTP_MAGIC)continue;
        uint8_t type=buf[1];
        if(type==WTP_PING){rxSendPong();}
        else if(type==WTP_START&&len>=(int)sizeof(WtpStart)){
            const WtpStart*s=(const WtpStart*)buf;
            if(s->slot>=WTP_MAX_SLOTS){rxSendError(WTP_ERR_SLOT);free(rxImageBuf);rxImageBuf=nullptr;return false;}
            rxTargetSlot=s->slot;rxExpCrc=s->crc32;rxExpected=0;
            WtpAck a={WTP_MAGIC,WTP_ACK,0xFF,{0,0,0}};rxSend(&a,sizeof(a));
            deadline=millis()+WTP_TIMEOUT_MS;
        }
        else if(type==WTP_CHUNK&&len>=4){
            const WtpChunk*c=(const WtpChunk*)buf;
            uint8_t expLen=(c->chunk_idx==WTP_NUM_CHUNKS-1)?WTP_LAST_CHUNK_LEN:WTP_CHUNK_DATA;
            if(c->chunk_idx==rxExpected&&c->data_len==expLen&&len>=4+expLen){
                memcpy(rxImageBuf+(uint32_t)c->chunk_idx*WTP_CHUNK_DATA,c->data,expLen);
                rxSendAck(c->chunk_idx);rxExpected++;
                deadline=millis()+WTP_TIMEOUT_MS;
            } else if(c->chunk_idx!=rxExpected){rxSendNak(rxExpected);}
        }
        else if(type==WTP_END&&rxExpected==WTP_NUM_CHUNKS){
            const WtpEnd*e=(const WtpEnd*)buf;
            if(wtpCrc32(rxImageBuf,WTP_IMAGE_BYTES)!=e->crc32){
                rxSendError(WTP_ERR_CRC);free(rxImageBuf);rxImageBuf=nullptr;return false;
            }
            SPIFFS.mkdir("/wf");
            char path[20];snprintf(path,sizeof(path),"/wf/%d.bin",rxTargetSlot);
            File f=SPIFFS.open(path,"w");
            if(!f){rxSendError(WTP_ERR_SPIFFS);free(rxImageBuf);rxImageBuf=nullptr;return false;}
            f.write(rxImageBuf,WTP_IMAGE_BYTES);f.close();
            spiffsMeta[rxTargetSlot]=1;saveMeta();
            rxSendDone(rxTargetSlot);
            free(rxImageBuf);rxImageBuf=nullptr;
            return true;
        }
    }
    free(rxImageBuf);rxImageBuf=nullptr;
    return false;
}

// ── Display helpers ───────────────────────────────────────────────────────────

void WatchyPokemon::showText(const char *l1, const char *l2, const char *l3) {
    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        display.setTextColor(GxEPD_BLACK);
        display.setFont(&FreeMonoBold9pt7b);
        display.setCursor(5, 30); display.print(l1);
        if (l2) { display.setCursor(5, 55); display.print(l2); }
        if (l3) { display.setCursor(5, 80); display.print(l3); }
    } while (display.nextPage());
}

void WatchyPokemon::drawFace(int faceIdx) {
    int spiffsSlot=-1, progmemIdx=-1;
    bool isSpiffs = resolveFace(faceIdx, &spiffsSlot, &progmemIdx);

    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_BLACK);

        if (isSpiffs && spiffsSlot >= 0) {
            char path[20]; snprintf(path, sizeof(path), "/wf/%d.bin", spiffsSlot);
            File f = SPIFFS.open(path, "r");
            if (f && f.size() == WTP_IMAGE_BYTES) {
                uint8_t *buf = (uint8_t*)malloc(WTP_IMAGE_BYTES);
                if (buf) {
                    f.read(buf, WTP_IMAGE_BYTES); f.close();
                    display.drawBitmap(0, 0, buf, DISPLAY_WIDTH, DISPLAY_HEIGHT, GxEPD_WHITE);
                    free(buf);
                } else { if(f)f.close(); }
            } else {
                if(f)f.close();
                spiffsMeta[spiffsSlot] = 0; saveMeta();
            }
        } else if (progmemIdx >= 0) {
            display.drawBitmap(0, 0, slideshow_images[progmemIdx],
                               DISPLAY_WIDTH, DISPLAY_HEIGHT, GxEPD_WHITE);
        }

        if (showTimeOverlay) {
            int16_t bx=4, by=155, bw=82, bh=22;
            display.fillRect(bx, by, bw, bh, GxEPD_WHITE);
            display.drawRect(bx, by, bw, bh, GxEPD_BLACK);
            display.setTextColor(GxEPD_BLACK);
            display.setFont(&FreeMonoBold9pt7b);
            display.setCursor(bx+8, by+16);
            if(currentTime.Hour   < 10) display.print('0');
            display.print(currentTime.Hour);   display.print(':');
            if(currentTime.Minute < 10) display.print('0');
            display.print(currentTime.Minute);
        }
    } while (display.nextPage());
}

// ── drawWatchFace — ONLY draws, no button logic ──────────────────────────────
void WatchyPokemon::drawWatchFace() {
    ensureSpiffs();
    loadMeta();
    int total = totalFaces();
    if (total < 1) total = 1;
    if (currentFaceIndex >= total) currentFaceIndex = 0;

    // Auto-cycle on timer wakes (no button pressed)
    if (autoCycle && total > 1) {
        uint64_t wb = esp_sleep_get_ext1_wakeup_status();
        if (wb == 0) { // timer wake, not button
            currentFaceIndex = (currentFaceIndex + 1) % total;
        }
    }

    drawFace(currentFaceIndex);

    // If *nothing* needs periodic wakeups, go into button-only deep sleep.
    // This prevents the default Watchy deepSleep() from enabling the 60s RTC wake.
    if (!showTimeOverlay && !autoCycle) {
        deepSleepButtonsOnly(); // never returns
    }
}

// ── WTP Sub-Menu (blocking, stays awake) ─────────────────────────────────────

#define WTP_MENU_ITEMS 5
static const char *wtpMenuLabels[WTP_MENU_ITEMS] = {
    "Next Face",
    "Toggle Clock",
    "Auto Cycle",
    "WTP Listen",
    "Delete Face",
};

void WatchyPokemon::drawWtpMenu(int sel) {
    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        display.setFont(&FreeMonoBold9pt7b);

        for (int i = 0; i < WTP_MENU_ITEMS; i++) {
            int y = 25 + i * 28;
            if (i == sel) {
                display.fillRect(0, y - 16, 200, 24, GxEPD_BLACK);
                display.setTextColor(GxEPD_WHITE);
            } else {
                display.setTextColor(GxEPD_BLACK);
            }
            display.setCursor(10, y);
            display.print(wtpMenuLabels[i]);

            // Show ON/OFF for toggles
            if (i == 1) display.print(showTimeOverlay ? ": ON" : ": OFF");
            if (i == 2) display.print(autoCycle ? ": ON" : ": OFF");
        }

        // Show face info at bottom
        display.setTextColor(GxEPD_BLACK);
        display.setCursor(5, 175);
        int sl = -1, dummy = -1;
        bool isSp = resolveFace(currentFaceIndex, &sl, &dummy);
        if (isSp) {
            char info[24]; snprintf(info, sizeof(info), "Face: slot %d", sl);
            display.print(info);
        } else {
            display.print("Face: built-in");
        }
        display.setCursor(5, 195);
        char status[32]; snprintf(status, sizeof(status), "Clk:%s Cyc:%s",
            showTimeOverlay ? "ON" : "OFF", autoCycle ? "ON" : "OFF");
        display.print(status);
    } while (display.nextPage());
}

void WatchyPokemon::wtpMenuLoop() {
    int sel = 0;
    drawWtpMenu(sel);

    while (true) {
        int btn = waitButton();

        if (btn == UP_BTN_PIN) {
            sel--;
            if (sel < 0) sel = WTP_MENU_ITEMS - 1;
            drawWtpMenu(sel);
        }
        else if (btn == DOWN_BTN_PIN) {
            sel++;
            if (sel >= WTP_MENU_ITEMS) sel = 0;
            drawWtpMenu(sel);
        }
        else if (btn == MENU_BTN_PIN) {
            switch (sel) {
                case 0: // Next Face
                {
                    int total = totalFaces();
                    if (total < 1) total = 1;
                    currentFaceIndex = (currentFaceIndex + 1) % total;
                    RTC.read(currentTime);
                    drawFace(currentFaceIndex);
                    return; // exit menu, go to sleep
                }
                case 1: // Toggle Clock
                    showTimeOverlay = !showTimeOverlay;
                    drawWtpMenu(sel);
                    break;
                case 2: // Auto Cycle
                    autoCycle = !autoCycle;
                    drawWtpMenu(sel);
                    break;
                case 3: // WTP Listen
                    wtpListen();
                    return;
                case 4: // Delete Face
                    wtpDeleteCurrent();
                    loadMeta();
                    drawWtpMenu(sel);
                    break;
            }
        }
        else if (btn == BACK_BTN_PIN) {
            // Exit menu, redraw watchface
            RTC.read(currentTime);
            drawFace(currentFaceIndex);
            return;
        }
    }
}

void WatchyPokemon::wtpListen() {
    ensureSpiffs();
    loadMeta();

    uint8_t freeSlot = 0; bool found = false;
    for (uint8_t i = 0; i < WTP_MAX_SLOTS && !found; i++)
        if (!spiffsMeta[i]) { freeSlot = i; found = true; }

    if (!found) {
        showText("All 5 slots full!", "Delete a slot first.");
        waitButton();
        return;
    }

    char line2[24]; snprintf(line2, sizeof(line2), "Receiving->slot %d", freeSlot);
    showText("WTP: Listening...", line2, "Send from CYD now");

    WiFi.mode(WIFI_STA); delay(100);
    esp_wifi_set_channel(WTP_CHANNEL, WIFI_SECOND_CHAN_NONE);
    bool rxOk = false;
    if (esp_now_init() == ESP_OK) {
        esp_now_register_recv_cb(wtpRxRecvCb);
        rxOk = runReceiveMode(freeSlot);
        esp_now_deinit();
    }
    WiFi.mode(WIFI_OFF);

    loadMeta();
    int total = totalFaces(); if (total < 1) total = 1;

    if (rxOk && spiffsMeta[freeSlot]) {
        int pos = 0;
        for (int i = 0; i < WTP_MAX_SLOTS; i++) {
            if (i == freeSlot) break;
            if (spiffsMeta[i]) pos++;
        }
        currentFaceIndex = pos;
        char msg[24]; snprintf(msg, sizeof(msg), "Saved! Slot %d", freeSlot);
        showText("Transfer done!", msg);
        delay(2000);
        RTC.read(currentTime);
        drawFace(currentFaceIndex);
    } else {
        showText("No transfer.", "Timed out.", "Press any button.");
        waitButton();
        RTC.read(currentTime);
        drawFace(currentFaceIndex);
    }
}

void WatchyPokemon::wtpDeleteCurrent() {
    ensureSpiffs();
    loadMeta();

    int sl = -1, dummy = -1;
    if (!resolveFace(currentFaceIndex, &sl, &dummy) || sl < 0) {
        showText("Built-in face,", "cannot delete.");
        delay(1500);
        return;
    }

    // Blocking confirmation
    char l1[28]; snprintf(l1, sizeof(l1), "Delete slot %d?", sl);
    showText(l1, "MENU = Yes", "Any other = Cancel");

    int btn = waitButton();
    if (btn == MENU_BTN_PIN) {
        char path[20]; snprintf(path, sizeof(path), "/wf/%d.bin", sl);
        SPIFFS.remove(path);
        spiffsMeta[sl] = 0; saveMeta();

        int total = totalFaces(); if (total < 1) total = 1;
        if (currentFaceIndex >= total) currentFaceIndex = total - 1;
        if (currentFaceIndex < 0) currentFaceIndex = 0;

        showText("Deleted!");
        delay(1200);
    } else {
        showText("Cancelled.");
        delay(800);
    }
}

// ── handleButtonPress override ────────────────────────────────────────────────
// Intercepts UP and DOWN on the watchface for our features.
// Everything else delegates to the normal Watchy library (MENU opens
// standard menu, BACK navigates, etc.).
void WatchyPokemon::handleButtonPress() {
    uint64_t wakeupBit = esp_sleep_get_ext1_wakeup_status();

    if (guiState == WATCHFACE_STATE) {
        if (wakeupBit & UP_BTN_MASK) {
            // Toggle time overlay
            showTimeOverlay = !showTimeOverlay;
            RTC.read(currentTime);
            showWatchFace(true);
            return;
        }
        if (wakeupBit & DOWN_BTN_MASK) {
            // Enter our custom WTP menu (blocking — stays awake)
            ensureSpiffs();
            loadMeta();
            wtpMenuLoop();

            // If both toggles are OFF, go straight into button-only sleep so
            // Watchy's init() doesn't fall through to the stock deepSleep().
            if (!showTimeOverlay && !autoCycle) {
                deepSleepButtonsOnly(); // never returns
            }
            return;
        }
    }

    // For MENU, BACK, and everything in non-watchface states:
    // delegate to the stock Watchy library handler.
    Watchy::handleButtonPress();

    // If we get here, Watchy::init() will call Watchy::deepSleep() next.
    // When both features are OFF, override that and sleep with button wake only.
    if (!showTimeOverlay && !autoCycle) {
        deepSleepButtonsOnly(); // never returns
    }
}
