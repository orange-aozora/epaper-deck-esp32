#pragma once
#include <stdint.h>
#include "config.h"

// Stream Deck MK.2 互換の USB HID 部分
namespace UsbDeck {

// USB.begin() より前に呼ぶ。VID/PID などの設定と HID インターフェースの登録を行う
void begin();

// キー 15 個分の押下状態（0/1）を渡す。送信中なら保留して service() で再送する
void setKeyStates(const uint8_t states[KEY_COUNT]);

// 保留中の入力レポートがあれば送る。タッチのタスクから定期的に呼ぶ
void service();

// ホストに認識されて使える状態か
bool ready();

}  // namespace UsbDeck
