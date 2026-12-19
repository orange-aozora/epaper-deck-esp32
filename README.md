# E-paper Deck — E-paper Stream Deck MK.2 compatible device (ESP32-S3)

![E-paper Deck](docs/device.jpg)

LilyGo T5 4.7" S3（H716 / ESP32-S3-WROOM-1-N16R8）の電子ペーパーを、
**Stream Deck MK.2 互換の USB HID デバイス**として動かすファームウェアです。
15 キー分のアイコンを電子ペーパーに表示し、タッチで押せます。
ケース込みで 80g 台と軽いので、持ち運べる Stream Deck として作りました。

使用ボード: [LILYGO H716 T5 e-Paper（千石電商）](https://www.sengoku.co.jp/mod/sgk_cart/detail.php?code=EEHD-6KNZ)

作り方・経緯は Zenn の記事にまとめました: [80g台のMobile Stream Deckを作った — LilyGo T5電子ペーパー × TinyUSB HID](https://zenn.dev/orange_aozora/articles/372459358a82a7)

動作の様子は YouTube の動画で見られます: [80g台のMobile Stream Deckを作った — 電子ペーパー × ESP32-S3](https://youtu.be/2jj3MGvx48c)

**動作確認済み（2026-12-18）**: USB の名乗りを実機に合わせた状態で、
実際のデスクトップアプリから Stream Deck MK.2 として認識され、
動作することを実機で確認しました。

> **注意**: 本プロジェクトは Elgato / Corsair とは無関係の個人の実験作です。
> 既定では一般的なテスト用 USB ID で接続し、Stream Deck アプリには
> 認識されません（下記「USB の名乗りについて」参照）。
> 互換性は保証しません。自己責任で使ってください。

## USB の名乗りについて

公開用に、既定の USB ID はテスト用の一般的なもの（VID `0x1209` / PID `0x0001`）に
してあります。Stream Deck アプリで動作確認をしたい場合は、
`src/config.h` の次の 4 つの定義を、実機（Stream Deck MK.2）の
VID / PID / メーカー名 / 製品名に書き換えてください。
値は実機の USB 情報や公開ドキュメントで確認できます。

```c
#define SD_USB_VID            0x1209
#define SD_USB_PID            0x0001
#define SD_USB_MANUFACTURER   "E-paper Deck Project"
#define SD_USB_PRODUCT        "E-paper Deck"
```

書き換えた状態での配布・販売は想定していません。
個人の実験・互換性検証の範囲で使ってください。
なお、アプリ側の更新で互換デバイスが認識されなくなる可能性はあります。
動作確認したアプリのバージョンを記録しておくと、切り分けがしやすくなります。

## この段階でできること

- MK.2 互換の HID レポート形式で USB に接続する（USB ID の既定値はテスト用。上記参照）
- ホストから届く 72×72 の JPEG を、180° 回転、120×120 に拡大、16 階調に変換して表示する
- 画像は「最後の受信から少し待ってまとめて描く」。15 キー分まとめて届いたら全画面リフレッシュして残像を掃除する
- タッチ（GT911）をキー番号に変換して押下状態を送る。押している間はキー全体を反転表示する
- 全画面画像・背景・輝度・スリープのコマンドは無視する

エンコーダーとスワイプは、この段階では対象外です。

## 画面レイアウト（960×540）

- アイコン：120×120px、間隔 30px、グリッド 720×420 を (120, 30) に配置
- 当たり判定：隙間の中央まで広げた 150×150px（全体で (105, 15) から 750×450）
- 値はすべて `src/config.h` にまとめてあります

## ビルドと書き込み

1. VS Code に PlatformIO を入れて、このフォルダを開く
2. 環境を選ぶ
   - `release`：HID のみ（既定）。動作確認済みはこちらです
   - `debug`：HID ＋ CDC の複合デバイス。CDC のシリアルポートにログが出ますが、CDC 出力が固まる（デッドロックする）ことがあるため通常は使いません
3. ビルドして書き込む

LilyGo のライブラリは GitHub の `esp32s3` ブランチから自動で取得します。
取得できない環境では、手元の `LilyGo-EPD47-esp32s3.zip` を `lib/LilyGo-EPD47/` に展開し、
`platformio.ini` の `lib_deps` から GitHub の行を消してください。

### 書き込みモードへの入り方

このファームは USB を TinyUSB 側で使うため、ボードを USB で書き込みモードに戻せないことがあります。
書き込みに失敗したら、**BOOT ボタンを押したままリセット（または USB を挿し直し）**してから書き込んでください。

## 最初の検証手順

電子ペーパーより先に、USB の部分が通るかを順番に確かめるのがおすすめです。

1. **起動**：電子ペーパーに 15 個の空の枠と「waiting for host」が出る
2. **USB 認識**：Windows のデバイスマネージャーで「HID 準拠コンシューマー制御デバイス」と（debug なら）COM ポートが増える
3. **ログ**：COM ポートを 115200 で開き、`E-paper Deck started` が出ている
4. **ソフトの認識**：OpenDeck または純正アプリに Stream Deck MK.2 として表示される
5. **画像**：アイコンを割り当てると、ログに `render keys` / `render full` が出て表示される
6. **押下**：キーを触ると反転し、アクションが実行される。ログに `touch down x=… y=… key=…` が出る

## 調整ポイント（`src/config.h`）

| 項目 | 内容 |
|---|---|
| `TOUCH_SWAP_XY` / `TOUCH_MIRROR_X` / `TOUCH_MIRROR_Y` | 押した位置とキーがずれるとき。ログの `touch down x=… y=…` を見て合わせる |
| `IMAGE_SETTLE_MS` / `IMAGE_MAX_DELAY_MS` | 画像をまとめて描くまでの待ち時間 |
| `RELEASE_SETTLE_MS` | 離したあと、新しい画像を待つ時間 |
| `FULL_REFRESH_KEY_COUNT` | 何キー分まとめて来たら全画面リフレッシュするか |
| `USE_DITHER` | 16 階調に落とすときのディザの有無 |
| `SD_FIRMWARE_VERSION` | 返すファームウェアのバージョン文字列（8 文字） |
| `SD_USB_BCD_DEVICE` | Windows が古い構成を覚えていて認識がおかしいときに変える |

## 実装上のポイント

### 1024 バイトの出力レポート

Arduino コア 2.0.x の TinyUSB は `CFG_TUD_HID_EP_BUFSIZE = 64` でビルド済みです（変更できません）。
そのため 1024 バイトの画像レポートは 64 バイトずつ届きます。
Arduino の `USBHID` ライブラリは各断片の先頭を Report ID と解釈してデータを壊すので、使っていません。
代わりに TinyUSB の HID コールバックを直接実装し、断片を自前で 1024 バイトに組み立て直しています（`src/usb_streamdeck.cpp`）。
512 バイトの入力レポートも同じ理由で、エンドポイントへ直接転送しています。

### HID ディスクリプタ

- トップレベルは実機と同じ Usage Page `0x0C`（Consumer）/ Usage `0x01`
- Input `0x01`（512B）、Output `0x02`（1024B）、Feature `0x03`〜`0x08` と `0x0A`（各 32B）

## 未検証の点・既知のリスク

- **実機で動作確認済みです（2026-12-18）。** 実際のデスクトップアプリから Stream Deck MK.2 として認識され、動作することを確認しました
- `debug` 環境（HID ＋ CDC）では CDC 出力が固まる（デッドロックする）ことがあります。普段は `release` 環境（HID のみ、既定）を使ってください
- Unit Information（Feature `0x08`）で返す値はドキュメントの項目に沿った推測値です
- LilyGo のサンプルはタッチを 300ms 間隔で読んでいます（LilyGo-EPD47 の issue #143）。20ms 間隔で問題が出る場合は `TOUCH_POLL_MS` を延ばしてください
- Windows は VID/PID ごとに構成を記憶します。debug と release を切り替えて認識がおかしくなったら、デバイスマネージャーでデバイスをアンインストールするか `SD_USB_BCD_DEVICE` を変えてください
- USB の名乗りを実機に合わせる場合は、個人の実験・互換性検証の範囲にとどめてください

## ケース（3D プリント）

`case/` に 3D プリント用 STL が入っています（外形 126×72mm、ケース込みで 80g 台）。

| ファイル | 部品 |
|---|---|
| `EinkDisplayWaku.stl` | 枠（前面フレーム） |
| `EinkDisplayBottom.stl` | 底板 |
| `EinkDisplaySpacer.stl` | スペーサー |
| `EinkDisplaySwitch.stl` | スイッチ用ボタン |

## ファイル構成

```
platformio.ini              ビルド設定（debug / release）
boards/t5-epaper-s3-hid.json  LilyGo のボード定義を TinyUSB(USB_MODE=0) 用にしたもの
src/config.h                設定値
src/main.cpp                起動処理
src/usb_streamdeck.*        MK.2 互換 USB HID（ディスクリプタ、レポート処理）
src/display.*               電子ペーパー描画（JPEG 変換、まとめ描き、押下反転）
src/touch_input.*           GT911 タッチ → キー番号
src/log.h                   CDC へのログ出力
case/*.stl                  ケースの 3D プリント用データ
docs/device.jpg             実機写真
```
