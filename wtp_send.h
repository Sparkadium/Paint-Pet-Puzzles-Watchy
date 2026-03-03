// wtp_send.h — Forward declarations for wtp_send.ino
// Include this in PPP_PaintPetPuzzles.ino (after wtp_protocol.h).

#ifndef WTP_SEND_H
#define WTP_SEND_H

#include "wtp_protocol.h"
#include <esp_now.h>

// Lifecycle
void wtpInit();
void wtpUpdate();

// ESP-NOW receive hook (call from espNowRecvCb when data[0] == WTP_MAGIC)
void wtpHandleIncoming(const esp_now_recv_info_t *info,
                       const uint8_t *data, int len);

// UI
void wtpOpenPicker();
bool wtpHandlePickerTouch(int tx, int ty);
void wtpDrawButton(int bx, int by, int bw);

// Transfer
void wtpStartSend(uint8_t slot);

// MAC persistence
void wtpSaveMac();
void wtpLoadMac();

#endif // WTP_SEND_H