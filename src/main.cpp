// ============================================================================
//  E-paper Deck - Stream Deck MK.2 互換（第 1 段階）
//  LilyGo T5 4.7" S3 (ESP32-S3-WROOM-1-N16R8) + GT911 タッチ
// ============================================================================
#include <Arduino.h>
#include "USB.h"

#include "config.h"
#include "display.h"
#include "log.h"
#include "touch_input.h"
#include "usb_streamdeck.h"

#if DEBUG_CDC
USBCDC DebugSerial;
#endif

void setup() {
    Display::begin();      // 待機画面を出す
    UsbDeck::begin();      // VID/PID と HID インターフェースの登録

#if DEBUG_CDC
    DebugSerial.setTxTimeoutMs(0);  // モニタを開いていなくてもログで止まらない
    DebugSerial.begin(115200);
#endif

    USB.begin();           // ここで初めてホストに見える

    if (!TouchInput::begin()) {
        LOGF("touch init failed");
    }
    LOGF("E-paper Deck started (last reset: %s)", Display::resetReason());
}

void loop() {
    // 仕事はすべて各タスクで行う
    vTaskDelete(nullptr);
}
