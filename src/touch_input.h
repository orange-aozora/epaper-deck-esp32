#pragma once

// GT911 タッチを読み、キーの押下を USB と描画に伝える
namespace TouchInput {

// タッチの初期化とポーリングタスクの起動。失敗したら false
bool begin();

}  // namespace TouchInput
