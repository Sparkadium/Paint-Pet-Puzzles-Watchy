// wtp_send.ino — Watchy Transfer Protocol sender (CYD / PPP side)
// New tab in PaintPetPuzzles project. Needs wtp_protocol.h and wtp_send.h.

#include "wtp_protocol.h"
#include <esp_wifi.h>

// ── Send state machine ────────────────────────────────────────────────────────
enum WtpSendState : uint8_t {
    WTP_S_IDLE = 0,
    WTP_S_PINGING,
    WTP_S_STARTING,
    WTP_S_SENDING,
    WTP_S_ENDING,
    WTP_S_SUCCESS,
    WTP_S_ERROR
};

static WtpSendState  wtpState         = WTP_S_IDLE;
static uint8_t       wtpTargetSlot    = 0;
static uint8_t       wtpCurChunk      = 0;
static uint8_t       wtpRetries       = 0;
static uint8_t       wtpPingCount     = 0;
static unsigned long wtpTimer         = 0;
static uint8_t      *wtpImageBuf      = nullptr;
static uint32_t      wtpImageCrc      = 0;

static uint8_t             wtpWatchyMAC[6]    = {0};
static bool                wtpWatchyKnown     = false;
static bool                wtpWatchyPeerAdded = false;
static esp_now_peer_info_t wtpWatchyPeer;

static volatile bool wtpPktPending = false;
static uint8_t       wtpPktBuf[12] = {0};
static int           wtpPktLen     = 0;

// Picker is shown as an overlay on the canvas area.
// While it's showing, we block canvas redraws, status sends, and bottom bar redraws.
static bool          wtpShowPicker      = false;
static uint8_t       wtpRemoteFree      = 0x1F;
// After picker dismissal, we block canvas touches for this many ms so the
// lifting finger doesn't draw on the canvas underneath.
static unsigned long wtpPickerCooldown  = 0;
#define WTP_PICKER_COOLDOWN_MS 600

// ── MAC persistence ───────────────────────────────────────────────────────────
void wtpSaveMac() {
    if (!sdOK) return;
    File f = SD.open("/wtp_mac.dat", FILE_WRITE);
    if (f) { f.write(wtpWatchyMAC, 6); f.close(); }
}
void wtpLoadMac() {
    if (!sdOK) return;
    File f = SD.open("/wtp_mac.dat", FILE_READ);
    if (!f || f.size() != 6) { if (f) f.close(); return; }
    f.read(wtpWatchyMAC, 6); f.close();
    bool z=true, ff=true;
    for(int i=0;i<6;i++){if(wtpWatchyMAC[i]!=0x00)z=false;if(wtpWatchyMAC[i]!=0xFF)ff=false;}
    wtpWatchyKnown = (!z && !ff);
}

// ── Peer management ───────────────────────────────────────────────────────────
static bool wtpAddPeer() {
    if (wtpWatchyPeerAdded) return true;
    if (!wtpWatchyKnown)    return false;
    memset(&wtpWatchyPeer, 0, sizeof(wtpWatchyPeer));
    memcpy(wtpWatchyPeer.peer_addr, wtpWatchyMAC, 6);
    wtpWatchyPeer.channel = WTP_CHANNEL;
    wtpWatchyPeer.encrypt = false;
    if (esp_now_add_peer(&wtpWatchyPeer) == ESP_OK) { wtpWatchyPeerAdded=true; return true; }
    return false;
}

// ── Send helpers ──────────────────────────────────────────────────────────────
static void wtpSendPing() {
    WtpPing p; memset(&p,0,sizeof(p)); p.magic=WTP_MAGIC; p.type=WTP_PING;
    uint8_t bcast[6]={0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    esp_now_send(bcast,(const uint8_t*)&p,sizeof(p));
}
static void wtpSendStart(uint8_t slot) {
    if(!wtpAddPeer()) return;
    WtpStart s; s.magic=WTP_MAGIC; s.type=WTP_START;
    s.slot=slot; s.num_chunks=WTP_NUM_CHUNKS; s.crc32=wtpImageCrc;
    esp_now_send(wtpWatchyMAC,(const uint8_t*)&s,sizeof(s));
}
static void wtpSendChunk(uint8_t idx) {
    if(!wtpAddPeer()||!wtpImageBuf) return;
    WtpChunk c; c.magic=WTP_MAGIC; c.type=WTP_CHUNK; c.chunk_idx=idx;
    c.data_len=(idx==WTP_NUM_CHUNKS-1)?WTP_LAST_CHUNK_LEN:WTP_CHUNK_DATA;
    memcpy(c.data, wtpImageBuf+(uint32_t)idx*WTP_CHUNK_DATA, c.data_len);
    esp_now_send(wtpWatchyMAC,(const uint8_t*)&c, 4+c.data_len);
}
static void wtpSendEnd() {
    if(!wtpAddPeer()) return;
    WtpEnd e; e.magic=WTP_MAGIC; e.type=WTP_END; e.crc32=wtpImageCrc; e.pad[0]=0;
    esp_now_send(wtpWatchyMAC,(const uint8_t*)&e,sizeof(e));
}
static void wtpAbort(const char *msg) {
    wtpState=WTP_S_ERROR; wtpTimer=millis();
    setStatus(msg); drawBottomBar();
}
static bool wtpPrepareImage() {
    if(wtpImageBuf){free(wtpImageBuf);wtpImageBuf=nullptr;}
    wtpImageBuf=(uint8_t*)malloc(WTP_IMAGE_BYTES);
    if(!wtpImageBuf){setStatus("WTP: no RAM");return false;}
    wtpCanvasTo1bit(canvas,wtpImageBuf);
    wtpImageCrc=wtpCrc32(wtpImageBuf,WTP_IMAGE_BYTES);
    return true;
}

// ── Called from espNowRecvCb when data[0]==WTP_MAGIC ─────────────────────────
void wtpHandleIncoming(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
    if (len < 2) return;
    if (!wtpWatchyKnown && info && info->src_addr) {
        memcpy(wtpWatchyMAC, info->src_addr, 6);
        wtpWatchyKnown = true;
        wtpWatchyPeerAdded = false;
        wtpSaveMac();
    }
    if (len <= (int)sizeof(wtpPktBuf)) {
        memcpy((void*)wtpPktBuf, data, len);
        wtpPktLen = len;
        wtpPktPending = true;
    }
}

// ── Inbound packet processor ──────────────────────────────────────────────────
static void wtpProcessInbound(const uint8_t *buf, int len) {
    if (len < 2 || buf[0] != WTP_MAGIC) return;
    uint8_t type = buf[1];
    switch(type) {
    case WTP_PONG:
        if (len >= (int)sizeof(WtpPong)) {
            wtpRemoteFree = ((const WtpPong*)buf)->slots_free;
            if (wtpState == WTP_S_PINGING) {
                wtpSendStart(wtpTargetSlot);
                wtpState=WTP_S_STARTING; wtpRetries=0; wtpTimer=millis();
                setStatus("WTP: Watchy found!");
            }
        }
        break;
    case WTP_ACK:
        if (len >= (int)sizeof(WtpAck)) {
            const WtpAck *ack=(const WtpAck*)buf;
            if (wtpState==WTP_S_STARTING) {
                wtpCurChunk=0; wtpRetries=0;
                wtpState=WTP_S_SENDING;
                wtpSendChunk(0); wtpTimer=millis();
                setStatus("WTP: Sending...");
            } else if (wtpState==WTP_S_SENDING && ack->chunk_idx==wtpCurChunk) {
                wtpCurChunk++; wtpRetries=0; wtpTimer=millis();
                if (wtpCurChunk >= WTP_NUM_CHUNKS) {
                    wtpSendEnd(); wtpState=WTP_S_ENDING; wtpRetries=0;
                    setStatus("WTP: Verifying...");
                } else {
                    wtpSendChunk(wtpCurChunk);
                    char msg[28]; snprintf(msg,sizeof(msg),"WTP: %d/21",wtpCurChunk);
                    setStatus(msg);
                }
            }
        }
        break;
    case WTP_NAK:
        if (len>=(int)sizeof(WtpNak)) {
            const WtpNak *nak=(const WtpNak*)buf;
            if (wtpState==WTP_S_SENDING && nak->chunk_idx==wtpCurChunk) {
                if (++wtpRetries > WTP_MAX_RETRIES) wtpAbort("WTP: NAK limit");
                else { wtpSendChunk(wtpCurChunk); wtpTimer=millis(); }
            }
        }
        break;
    case WTP_DONE:
        if (len>=(int)sizeof(WtpDone)) {
            char msg[28]; snprintf(msg,sizeof(msg),"Sent! Slot %d OK",((const WtpDone*)buf)->slot);
            wtpState=WTP_S_SUCCESS; wtpTimer=millis();
            setStatus(msg); drawBottomBar();
        }
        break;
    case WTP_ERROR:
        if (len>=(int)sizeof(WtpError)) {
            const char *r=(((const WtpError*)buf)->code==WTP_ERR_CRC)?"CRC fail":
                          (((const WtpError*)buf)->code==WTP_ERR_SPIFFS)?"SPIFFS fail":"Error";
            char msg[32]; snprintf(msg,sizeof(msg),"WTP ERR: %s",r);
            wtpAbort(msg);
        }
        break;
    default: break;
    }
}

// ── Slot picker UI ────────────────────────────────────────────────────────────
void wtpDrawSlotPicker() {
    // Draws a modal over the canvas area only.
    // Nothing else should redraw while this is up — wtpShowPicker==true blocks
    // espNowSendStatus() calls and bottom-bar auto-redraws in wtpUpdate().
    tft.fillRect(CANVAS_X, CANVAS_Y, CANVAS_W, CANVAS_H, 0x2104);
    tft.fillRoundRect(CANVAS_X+4, CANVAS_Y+4, 192, 158, 6, 0x2104);
    tft.drawRoundRect(CANVAS_X+4, CANVAS_Y+4, 192, 158, 6, C_CYAN);

    tft.setTextSize(1);
    tft.setTextColor(C_WHITE, 0x2104);
    tft.setCursor(CANVAS_X+18, CANVAS_Y+15);
    tft.print("Send to Watchy: tap slot");

    for (int i = 0; i < WTP_MAX_SLOTS; i++) {
        int bx = CANVAS_X + 8 + i * 37;
        int by = CANVAS_Y + 26;
        bool isFree = (wtpRemoteFree >> i) & 1;
        uint16_t bg = isFree ? 0x07E0 : 0xFD20;
        tft.fillRoundRect(bx, by, 32, 44, 4, bg);
        tft.drawRoundRect(bx, by, 32, 44, 4, C_WHITE);
        tft.setTextSize(2);
        tft.setTextColor(C_BLACK, bg);
        tft.setCursor(bx+9, by+8);
        tft.print(i);
        tft.setTextSize(1);
        tft.setCursor(bx+2, by+30);
        tft.print(isFree ? " FREE" : " USED");
    }

    tft.setTextSize(1);
    if (wtpWatchyKnown) {
        char mac[28];
        snprintf(mac, sizeof(mac), "Watch: %02X:%02X:%02X...",
                 wtpWatchyMAC[0], wtpWatchyMAC[1], wtpWatchyMAC[2]);
        tft.setTextColor(C_CYAN, 0x2104);
        tft.setCursor(CANVAS_X+8, CANVAS_Y+82);
        tft.print(mac);
    } else {
        tft.setTextColor(C_YELLOW, 0x2104);
        tft.setCursor(CANVAS_X+8, CANVAS_Y+82);
        tft.print("Watchy not yet seen.");
        tft.setCursor(CANVAS_X+8, CANVAS_Y+94);
        tft.print("Will PING to find it.");
    }

    tft.setTextColor(C_GRAY, 0x2104);
    tft.setCursor(CANVAS_X+8, CANVAS_Y+108);
    tft.print("On Watchy: press BACK");
    tft.setCursor(CANVAS_X+8, CANVAS_Y+118);
    tft.print("button to receive.");

    tft.fillRoundRect(CANVAS_X+60, CANVAS_Y+136, 80, 20, 4, C_RED);
    tft.setTextColor(C_WHITE, C_RED);
    tft.setCursor(CANVAS_X+80, CANVAS_Y+141);
    tft.print("CANCEL");
}

bool wtpHandlePickerTouch(int tx, int ty) {
    // During cooldown after dismissal: block ALL touches so the lifting
    // finger doesn't leak through to the canvas underneath.
    if (millis() - wtpPickerCooldown < WTP_PICKER_COOLDOWN_MS) return true;

    if (!wtpShowPicker) return false;

    // Cancel button
    if (ty>=CANVAS_Y+136 && ty<=CANVAS_Y+156 &&
        tx>=CANVAS_X+60  && tx<=CANVAS_X+140) {
        wtpShowPicker = false;
        wtpPickerCooldown = millis();   // arm cooldown BEFORE redraw
        pushCanvas();
        drawBottomBar();
        return true;
    }

    // Slot buttons
    if (ty>=CANVAS_Y+26 && ty<=CANVAS_Y+70) {
        for (int i = 0; i < WTP_MAX_SLOTS; i++) {
            int bx = CANVAS_X + 8 + i * 37;
            if (tx>=bx && tx<=bx+32) {
                wtpShowPicker = false;
                wtpPickerCooldown = millis();   // arm cooldown BEFORE starting send
                wtpStartSend((uint8_t)i);
                return true;
            }
        }
    }

    return true; // consume all touches while picker is visible
}

// ── Public entry points ───────────────────────────────────────────────────────
void wtpOpenPicker() {
    if (pppMode != PPP_PAINT || !canvas) { setStatus("Paint mode only"); return; }
    if (wtpState != WTP_S_IDLE && wtpState != WTP_S_SUCCESS && wtpState != WTP_S_ERROR) {
        setStatus("Transfer in progress"); return;
    }
    wtpLoadMac();
    wtpShowPicker = true;
    wtpState = WTP_S_IDLE;
    wtpDrawSlotPicker();
    // Do NOT call drawBottomBar() here — it would draw over the picker
}

void wtpStartSend(uint8_t slot) {
    if (!canvas) { setStatus("No canvas"); return; }
    setStatus("WTP: Converting...");
    if (!wtpPrepareImage()) return;
    wtpTargetSlot=slot; wtpRetries=0; wtpPingCount=0; wtpCurChunk=0; wtpTimer=millis();
    if (wtpWatchyKnown) {
        wtpSendStart(slot); wtpState=WTP_S_STARTING;
        setStatus("WTP: Starting...");
    } else {
        wtpSendPing(); wtpPingCount=1; wtpState=WTP_S_PINGING;
        setStatus("WTP: Searching...");
    }
    drawBottomBar();
}

void wtpDrawButton(int bx, int by, int bw) {
    uint16_t bg, fg; const char *lbl;
    switch(wtpState) {
        case WTP_S_IDLE:    bg=C_BTN_BG; fg=0x07FF; lbl="WTY";  break;
        case WTP_S_PINGING: bg=C_YELLOW; fg=C_BLACK; lbl="PING"; break;
        case WTP_S_STARTING:
        case WTP_S_SENDING: bg=C_CYAN;   fg=C_BLACK; lbl="SEND"; break;
        case WTP_S_ENDING:  bg=C_CYAN;   fg=C_BLACK; lbl="VFY";  break;
        case WTP_S_SUCCESS: bg=C_GREEN;  fg=C_BLACK; lbl="OK!";  break;
        case WTP_S_ERROR:   bg=C_RED;    fg=C_WHITE; lbl="ERR";  break;
        default:            bg=C_BTN_BG; fg=C_WHITE; lbl="WTY";  break;
    }
    drawButtonRect(bx, by, bw, ROW_H, bg, fg, lbl);
}

void wtpUpdate() {
    if (wtpState == WTP_S_IDLE && !wtpShowPicker) return;

    // While the picker is showing, suppress the periodic espNow status sends
    // that would overwrite the status bar, and skip all state-machine work.
    if (wtpShowPicker) {
        // Suppress cardputerKnown status sends by temporarily clearing the flag
        // is risky — instead just do nothing here, the picker handles its own touch.
        return;
    }

    // Drain pending inbound packet
    if (wtpPktPending) {
        noInterrupts();
        uint8_t buf[12]; int len=wtpPktLen;
        memcpy(buf,(const void*)wtpPktBuf,len);
        wtpPktPending=false;
        interrupts();
        wtpProcessInbound(buf, len);
    }

    unsigned long now = millis();
    switch(wtpState) {
    case WTP_S_PINGING:
        if (now-wtpTimer >= WTP_PING_INTERVAL) {
            wtpTimer=now;
            if (wtpPingCount >= WTP_PING_RETRIES) { wtpAbort("WTP: No Watchy found"); }
            else {
                wtpSendPing(); wtpPingCount++;
                char msg[28]; snprintf(msg,sizeof(msg),"WTP: Ping %d/%d",wtpPingCount,WTP_PING_RETRIES);
                setStatus(msg);
            }
        }
        break;
    case WTP_S_STARTING:
        if (now-wtpTimer >= WTP_ACK_TIMEOUT_MS) {
            if (++wtpRetries > WTP_MAX_RETRIES) wtpAbort("WTP: No response");
            else { wtpSendStart(wtpTargetSlot); wtpTimer=now; }
        }
        break;
    case WTP_S_SENDING:
        if (now-wtpTimer >= WTP_ACK_TIMEOUT_MS) {
            if (++wtpRetries > WTP_MAX_RETRIES) wtpAbort("WTP: Timeout");
            else { wtpSendChunk(wtpCurChunk); wtpTimer=now; }
        }
        break;
    case WTP_S_ENDING:
        if (now-wtpTimer >= WTP_ACK_TIMEOUT_MS) {
            if (++wtpRetries > WTP_MAX_RETRIES) wtpAbort("WTP: No confirm");
            else { wtpSendEnd(); wtpTimer=now; }
        }
        break;
    case WTP_S_SUCCESS:
    case WTP_S_ERROR:
        if (now-wtpTimer >= 4000) {
            wtpState=WTP_S_IDLE;
            if(wtpImageBuf){free(wtpImageBuf);wtpImageBuf=nullptr;}
            drawBottomBar();
        }
        break;
    default: break;
    }
}

void wtpInit() {
    wtpState=WTP_S_IDLE; wtpShowPicker=false;
    wtpWatchyPeerAdded=false; wtpPktPending=false;
    if(wtpImageBuf){free(wtpImageBuf);wtpImageBuf=nullptr;}
    wtpLoadMac();

    // Ensure WiFi is on channel WTP_CHANNEL so broadcasts reach the Watchy
    esp_wifi_set_channel(WTP_CHANNEL, WIFI_SECOND_CHAN_NONE);

    // Register broadcast peer — required for esp_now_send to FF:FF:FF:FF:FF:FF
    static bool bcastAdded = false;
    if (!bcastAdded) {
        esp_now_peer_info_t bcastPeer;
        memset(&bcastPeer, 0, sizeof(bcastPeer));
        memset(bcastPeer.peer_addr, 0xFF, 6);
        bcastPeer.channel = WTP_CHANNEL;
        bcastPeer.encrypt = false;
        if (esp_now_add_peer(&bcastPeer) == ESP_OK) bcastAdded = true;
    }
}
