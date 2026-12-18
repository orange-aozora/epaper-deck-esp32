#pragma once
#include <stddef.h>
#include <stdint.h>

// 電子ペーパーへの描画。描画は専用タスクで行い、ここの関数はどのタスクからでも呼べる
namespace Display {

// 電子ペーパーの初期化と描画タスクの起動。待機画面を表示する
void begin();

// 待機画面（ホストの Show Logo でも呼ばれる）
void showIdle();

// キー画像の JPEG を渡す（中身はコピーされる）
void submitKeyJpeg(uint8_t key, const uint8_t* jpeg, size_t len);

// キーを単色で塗る（gray8: 0=黒, 255=白）
void fillKey(uint8_t key, uint8_t gray8);
void fillAll(uint8_t gray8);

// 押下表示（押している間、キー全体を反転）
void setPressed(uint8_t key, bool pressed);

// 電子ペーパーを駆動中か（駆動中はタッチの I2C を読まない）
bool busy();

// 起動時のリセット理由（"PANIC", "INT_WDT", "BROWNOUT" など）
const char* resetReason();

}  // namespace Display
