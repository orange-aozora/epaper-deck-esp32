#include "touch_input.h"

#include <Arduino.h>
#include <Wire.h>
#include <TouchDrvGT911.hpp>
#include "epd_driver.h"
#include "utilities.h"  // LilyGo のピン定義（BOARD_SDA, BOARD_SCL, TOUCH_INT）

#include "config.h"
#include "display.h"
#include "log.h"
#include "usb_streamdeck.h"

namespace {

TouchDrvGT911 s_touch;

// 当たり判定: アイコンを隙間の中央まで広げた 150x150 のマス
int hitTest(int x, int y) {
    const int pitch = KEY_PX + KEY_GAP;
    const int ox = x - (GRID_X - HIT_MARGIN);
    const int oy = y - (GRID_Y - HIT_MARGIN);
    if (ox < 0 || oy < 0) return -1;
    const int col = ox / pitch;
    const int row = oy / pitch;
    if (col >= KEY_COLS || row >= KEY_ROWS) return -1;
    return row * KEY_COLS + col;
}

void touchTask(void*) {
    uint8_t states[KEY_COUNT] = {0};
    int current = -1;          // -1: 触れていない, -2: キー以外に触れている, 0..: 押しているキー
    uint32_t last_touch_ms = 0;

    for (;;) {
        // 電子ペーパーの駆動中は I2C を読まない（切り分け用）。
        // 押している状態はそのまま保ち、終わってから続きを判定する
        if (Display::busy()) {
            if (current != -1) last_touch_ms = millis();
            UsbDeck::service();
            vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
            continue;
        }

        int16_t x = 0, y = 0;
        const uint8_t n = s_touch.getPoint(&x, &y, 1);
        const uint32_t now = millis();

        if (n > 0) {
            last_touch_ms = now;
            if (current == -1) {
                const int k = hitTest(x, y);
                LOGF("touch down x=%d y=%d key=%d", x, y, k);
                if (k >= 0) {
                    current = k;
                    states[k] = 1;
                    Display::setPressed(k, true);
                    UsbDeck::setKeyStates(states);
                } else {
                    current = -2;  // 離すまで何もしない
                }
            }
        } else if (current != -1 && now - last_touch_ms >= TOUCH_RELEASE_DEBOUNCE_MS) {
            if (current >= 0) {
                LOGF("touch up key=%d", current);
                states[current] = 0;
                Display::setPressed(current, false);
                UsbDeck::setKeyStates(states);
            }
            current = -1;
        }

        UsbDeck::service();
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
}

}  // namespace

namespace TouchInput {

bool begin() {
    Wire.begin(BOARD_SDA, BOARD_SCL);

    // LilyGo のサンプルと同じ手順: INT を High にして起こし、アドレスを探す
    pinMode(TOUCH_INT, OUTPUT);
    digitalWrite(TOUCH_INT, HIGH);
    delay(10);

    uint8_t addr = 0;
    Wire.beginTransmission(0x14);
    if (Wire.endTransmission() == 0) addr = 0x14;
    Wire.beginTransmission(0x5D);
    if (Wire.endTransmission() == 0) addr = 0x5D;
    if (addr == 0) {
        LOGF("GT911 not found");
        return false;
    }

    s_touch.setPins(-1, TOUCH_INT);
    if (!s_touch.begin(Wire, addr, BOARD_SDA, BOARD_SCL)) {
        LOGF("GT911 begin failed");
        return false;
    }
    s_touch.setMaxCoordinates(EPD_WIDTH, EPD_HEIGHT);
    s_touch.setSwapXY(TOUCH_SWAP_XY);
    s_touch.setMirrorXY(TOUCH_MIRROR_X, TOUCH_MIRROR_Y);
    LOGF("GT911 ready at 0x%02X", addr);

    // コア 0 で回す（電子ペーパーの描画中も押下を拾えるように）
    xTaskCreatePinnedToCore(touchTask, "touch", 4096, nullptr, 4, nullptr, 0);
    return true;
}

}  // namespace TouchInput
