// ============================================================================
//  Stream Deck MK.2 互換 USB HID
//
//  Arduino コア 2.0.x の USBHID ライブラリは使わず、TinyUSB の HID クラスに
//  直接コールバックを渡しています。理由:
//    - コアの TinyUSB は CFG_TUD_HID_EP_BUFSIZE = 64 でビルド済み
//    - そのため 1024 バイトの出力レポートは 64 バイトずつ届く
//    - USBHID ライブラリは各 64 バイトの先頭を Report ID と解釈してしまい、
//      画像データが壊れる
//  ここでは 64 バイトの断片を自前で 1024 バイトに組み立て直します。
//  入力レポート（512 バイト）も同じ理由で tud_hid_report() を使わず、
//  エンドポイントに直接転送します。
// ============================================================================
#include "usb_streamdeck.h"

#include <Arduino.h>
#include <esp_mac.h>
#include "USB.h"
#include "esp32-hal-tinyusb.h"
#include "tusb.h"
#include "device/usbd_pvt.h"

#include "display.h"
#include "log.h"

namespace {

// ---------------------------------------------------------------------------
//  HID レポートディスクリプタ
//  トップレベルは実機と同じ Consumer(0x0C) / Consumer Control(0x01)
// ---------------------------------------------------------------------------
#define FEATURE_REPORT(id) \
    0x85, (id),            /*   Report ID (id)            */ \
    0x09, (id),            /*   Usage (id)                */ \
    0x95, (SD_FEATURE_REPORT_SIZE - 1), /* Report Count (31) */ \
    0xB1, 0x02             /*   Feature (Data,Var,Abs)    */

const uint8_t kReportDesc[] = {
    0x05, 0x0C,            // Usage Page (Consumer)
    0x09, 0x01,            // Usage (Consumer Control)
    0xA1, 0x01,            // Collection (Application)
    0x06, 0x00, 0xFF,      //   Usage Page (Vendor Defined 0xFF00)
    0x15, 0x00,            //   Logical Minimum (0)
    0x26, 0xFF, 0x00,      //   Logical Maximum (255)
    0x75, 0x08,            //   Report Size (8)

    // Input: キー押下（Report ID 1、全長 512）
    0x85, 0x01,            //   Report ID (1)
    0x09, 0x01,            //   Usage (1)
    0x96, (SD_INPUT_REPORT_SIZE - 1) & 0xFF, (SD_INPUT_REPORT_SIZE - 1) >> 8,
    0x81, 0x02,            //   Input (Data,Var,Abs)

    // Output: 画像（Report ID 2、全長 1024）
    0x85, 0x02,            //   Report ID (2)
    0x09, 0x02,            //   Usage (2)
    0x96, (SD_OUTPUT_REPORT_SIZE - 1) & 0xFF, (SD_OUTPUT_REPORT_SIZE - 1) >> 8,
    0x91, 0x02,            //   Output (Data,Var,Abs)

    // Feature（各 32 バイト）
    FEATURE_REPORT(0x03),  //   設定系（ロゴ表示・塗りつぶし・輝度・スリープ）
    FEATURE_REPORT(0x04),  //   Firmware Version (LD)
    FEATURE_REPORT(0x05),  //   Firmware Version (AP2)
    FEATURE_REPORT(0x06),  //   Unit Serial Number
    FEATURE_REPORT(0x07),  //   Firmware Version (AP1)
    FEATURE_REPORT(0x08),  //   Unit Information
    FEATURE_REPORT(0x0A),  //   Sleep Mode Duration

    0xC0                   // End Collection
};

uint8_t s_ep_in = 0;   // 0x80 | n
uint8_t s_ep_out = 0;
bool s_ep_allocated = false;
char s_serial[13] = {0};

// ---------------------------------------------------------------------------
//  インターフェースディスクリプタ（Arduino の USB 構成に差し込む）
// ---------------------------------------------------------------------------
uint16_t loadInterfaceDescriptor(uint8_t* dst, uint8_t* itf) {
    if (!s_ep_allocated) {
        uint8_t in = tinyusb_get_free_in_endpoint();
        uint8_t out = tinyusb_get_free_out_endpoint();
        if (in == 0 || out == 0) {
            return 0;
        }
        s_ep_in = 0x80 | in;
        s_ep_out = out;
        s_ep_allocated = true;
    }
    uint8_t str_index = tinyusb_add_string_descriptor(SD_USB_PRODUCT);
    uint8_t desc[TUD_HID_INOUT_DESC_LEN] = {
        TUD_HID_INOUT_DESCRIPTOR(*itf, str_index, HID_ITF_PROTOCOL_NONE, sizeof(kReportDesc),
                                 s_ep_out, s_ep_in, 64, 1)};
    *itf += 1;
    memcpy(dst, desc, sizeof(desc));
    return sizeof(desc);
}

// ---------------------------------------------------------------------------
//  画像（出力レポート）の組み立て
// ---------------------------------------------------------------------------
uint8_t s_out_report[SD_OUTPUT_REPORT_SIZE];
size_t s_out_len = 0;
uint32_t s_out_last_ms = 0;

struct KeyAssembly {
    uint8_t* buf = nullptr;
    size_t len = 0;
    uint16_t next_chunk = 0;
    bool broken = false;
};
KeyAssembly s_keys[KEY_COUNT];

void handleKeyImageChunk(const uint8_t* r) {
    const uint8_t key = r[2];
    const bool done = r[3] != 0;
    uint16_t size = (uint16_t)r[4] | ((uint16_t)r[5] << 8);
    const uint16_t chunk = (uint16_t)r[6] | ((uint16_t)r[7] << 8);
    const uint8_t* data = r + 8;

    if (key >= KEY_COUNT) {
        LOGF("image: bad key %u", key);
        return;
    }
    if (size > SD_OUTPUT_REPORT_SIZE - 8) {
        size = SD_OUTPUT_REPORT_SIZE - 8;
    }

    KeyAssembly& k = s_keys[key];
    if (!k.buf) {
        k.buf = (uint8_t*)ps_malloc(MAX_JPEG_BYTES);
        if (!k.buf) {
            LOGF("image: no memory");
            return;
        }
    }
    if (chunk == 0) {
        k.len = 0;
        k.next_chunk = 0;
        k.broken = false;
    }
    if (k.broken) {
        return;
    }
    if (chunk != k.next_chunk || k.len + size > MAX_JPEG_BYTES) {
        LOGF("image: key %u chunk %u (expected %u) len %u -> discard", key, chunk, k.next_chunk,
             (unsigned)(k.len + size));
        k.broken = true;
        return;
    }
    memcpy(k.buf + k.len, data, size);
    k.len += size;
    k.next_chunk++;

    if (done) {
        Display::submitKeyJpeg(key, k.buf, k.len);
        k.len = 0;
        k.next_chunk = 0;
    }
}

void handleOutputReport(const uint8_t* r) {
    if (r[0] != 0x02) {
        return;
    }
    switch (r[1]) {
        case 0x07:  // Update Key Image
            handleKeyImageChunk(r);
            break;
        case 0x08:  // Update Full Screen Image（無視）
        case 0x0D:  // Update Background（無視）
            break;
        default:
            LOGF("output: unknown cmd 0x%02X", r[1]);
            break;
    }
}

// 64 バイト（あるいはそれ以上）の断片を受け取り、1024 バイトのレポートに組み立てる
void feedOutStream(const uint8_t* p, size_t n) {
    const uint32_t now = millis();
    if (s_out_len != 0 && now - s_out_last_ms > 200) {
        LOGF("output: timeout, drop %u bytes", (unsigned)s_out_len);
        s_out_len = 0;
    }
    s_out_last_ms = now;

    const bool short_packet = (n % 64) != 0;  // 短いパケット＝転送の終わり

    while (n > 0) {
        if (s_out_len == 0 && p[0] != 0x02) {
            // レポートの先頭ではない。次の先頭まで捨てて同期を取り直す
            LOGF("output: resync, drop %u bytes", (unsigned)n);
            return;
        }
        size_t take = SD_OUTPUT_REPORT_SIZE - s_out_len;
        if (take > n) take = n;
        memcpy(s_out_report + s_out_len, p, take);
        s_out_len += take;
        p += take;
        n -= take;
        if (s_out_len == SD_OUTPUT_REPORT_SIZE) {
            handleOutputReport(s_out_report);
            s_out_len = 0;
        }
    }

    if (short_packet && s_out_len != 0) {
        // 1024 バイトに満たないまま終わった（パディングしないホスト向け）
        memset(s_out_report + s_out_len, 0, SD_OUTPUT_REPORT_SIZE - s_out_len);
        handleOutputReport(s_out_report);
        s_out_len = 0;
    }
}

// ---------------------------------------------------------------------------
//  Feature レポート
// ---------------------------------------------------------------------------
inline uint8_t rgbToGray(uint8_t r, uint8_t g, uint8_t b) {
    return (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
}

void handleSetFeature(uint8_t report_id, const uint8_t* buf, uint16_t len) {
    if (report_id != 0x03 || len < 1) {
        return;
    }
    switch (buf[0]) {
        case 0x02:  // Show Logo
            Display::showIdle();
            break;
        case 0x05:  // Fill LCD with Color
            if (len >= 4) Display::fillAll(rgbToGray(buf[1], buf[2], buf[3]));
            break;
        case 0x06:  // Fill Key with Color
            if (len >= 5) Display::fillKey(buf[1], rgbToGray(buf[2], buf[3], buf[4]));
            break;
        case 0x08:  // Set Backlight Brightness（無視）
        case 0x0D:  // Set Sleep Mode Duration（無視）
            break;
        default:
            LOGF("feature: unknown cmd 0x%02X", buf[0]);
            break;
    }
}

// buf には Report ID を除いた中身を書く。戻り値は書いたバイト数
uint16_t buildGetFeature(uint8_t report_id, uint8_t* buf, uint16_t reqlen) {
    uint8_t tmp[SD_FEATURE_REPORT_SIZE - 1] = {0};
    switch (report_id) {
        case 0x04:
        case 0x05:
        case 0x07:  // Firmware Version: [len=0x0C][checksum u32][ASCII 8]
            tmp[0] = 0x0C;
            memcpy(&tmp[5], SD_FIRMWARE_VERSION, 8);
            break;
        case 0x06:  // Unit Serial Number: [len=0x0C][ASCII 12]
            tmp[0] = 12;
            memcpy(&tmp[1], s_serial, 12);
            break;
        case 0x08:  // Unit Information
            tmp[0] = KEY_ROWS;
            tmp[1] = KEY_COLS;
            tmp[2] = SRC_KEY_PX & 0xFF;     tmp[3] = SRC_KEY_PX >> 8;
            tmp[4] = SRC_KEY_PX & 0xFF;     tmp[5] = SRC_KEY_PX >> 8;
            tmp[6] = SD_LCD_WIDTH & 0xFF;   tmp[7] = SD_LCD_WIDTH >> 8;
            tmp[8] = SD_LCD_HEIGHT & 0xFF;  tmp[9] = SD_LCD_HEIGHT >> 8;
            tmp[10] = SD_IMAGE_BPP;
            tmp[11] = 0;  // Image Color Scheme
            break;
        case 0x0A:  // Sleep Mode Duration: [len=4][int32 0]
            tmp[0] = 4;
            break;
        case 0x03:
            break;  // 0 埋めを返す
        default:
            LOGF("get feature: unknown id 0x%02X", report_id);
            return 0;
    }
    uint16_t n = sizeof(tmp);
    if (n > reqlen) n = reqlen;
    memcpy(buf, tmp, n);
    return n;
}

// ---------------------------------------------------------------------------
//  入力レポート（キー押下）
// ---------------------------------------------------------------------------
uint8_t s_in_report[SD_INPUT_REPORT_SIZE] __attribute__((aligned(4)));

// 送信待ちの押下状態。押して離すのが転送より速くても取りこぼさないようにキューにする
constexpr int kStateQueueLen = 16;
uint8_t s_state_queue[kStateQueueLen][KEY_COUNT];
int s_q_head = 0;  // 次に送るもの
int s_q_count = 0;

bool trySendPending() {
    while (s_q_count > 0) {
        if (!s_ep_allocated || !tud_ready()) return false;
        if (usbd_edpt_busy(0, s_ep_in)) return false;
        if (!usbd_edpt_claim(0, s_ep_in)) return false;

        memset(s_in_report, 0, sizeof(s_in_report));
        s_in_report[0] = 0x01;          // Report ID
        s_in_report[1] = 0x00;          // Command: key state
        s_in_report[2] = KEY_COUNT;     // Payload length (LE16)
        s_in_report[3] = 0x00;
        memcpy(&s_in_report[4], s_state_queue[s_q_head], KEY_COUNT);

        if (!usbd_edpt_xfer(0, s_ep_in, s_in_report, SD_INPUT_REPORT_SIZE)) {
            usbd_edpt_release(0, s_ep_in);
            return false;
        }
        s_q_head = (s_q_head + 1) % kStateQueueLen;
        s_q_count--;
        // 1 回の転送が終わるまで次は送れないので、残りは次の service() で
        return s_q_count == 0;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
//  TinyUSB HID コールバック
// ---------------------------------------------------------------------------
uint8_t const* tud_hid_descriptor_report_cb(uint8_t instance) {
    (void)instance;
    return kReportDesc;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t* buffer, uint16_t reqlen) {
    (void)instance;
    if (report_type == HID_REPORT_TYPE_FEATURE) {
        return buildGetFeature(report_id, buffer, reqlen);
    }
    LOGF("get report: type %u id 0x%02X", report_type, report_id);
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const* buffer, uint16_t bufsize) {
    (void)instance;
    if (report_type == HID_REPORT_TYPE_INVALID) {
        // 割り込み OUT エンドポイントから来た生データ（Report ID を含む）
        feedOutStream(buffer, bufsize);
        return;
    }
    if (report_type == HID_REPORT_TYPE_FEATURE) {
        // TinyUSB 0.16 は先頭の Report ID を取り除いてから渡してくる
        if (bufsize > 0 && bufsize == SD_FEATURE_REPORT_SIZE && buffer[0] == report_id) {
            buffer++;
            bufsize--;
        }
        handleSetFeature(report_id, buffer, bufsize);
        return;
    }
    if (report_type == HID_REPORT_TYPE_OUTPUT) {
        // コントロール転送で出力レポートが来た場合（通常は来ない）
        LOGF("set report via control: id 0x%02X len %u", report_id, bufsize);
        if (bufsize > 0 && buffer[0] == 0x02) feedOutStream(buffer, bufsize);
    }
}

// ---------------------------------------------------------------------------
//  公開関数
// ---------------------------------------------------------------------------
namespace UsbDeck {

void begin() {
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);

    USB.VID(SD_USB_VID);
    USB.PID(SD_USB_PID);
    USB.manufacturerName(SD_USB_MANUFACTURER);
    USB.productName(SD_USB_PRODUCT);
    USB.serialNumber(s_serial);
    USB.firmwareVersion(SD_USB_BCD_DEVICE);
    USB.usbVersion(0x0200);

    tinyusb_enable_interface(USB_INTERFACE_HID, TUD_HID_INOUT_DESC_LEN, loadInterfaceDescriptor);
}

void setKeyStates(const uint8_t states[KEY_COUNT]) {
    if (!tud_ready()) {
        // ホストがいないときの操作は送らない
        s_q_count = 0;
        return;
    }
    if (s_q_count == kStateQueueLen) {
        // あふれたら一番古いものを捨てる
        s_q_head = (s_q_head + 1) % kStateQueueLen;
        s_q_count--;
    }
    int tail = (s_q_head + s_q_count) % kStateQueueLen;
    memcpy(s_state_queue[tail], states, KEY_COUNT);
    s_q_count++;
    trySendPending();
}

void service() {
    trySendPending();
}

bool ready() {
    return tud_ready();
}

}  // namespace UsbDeck
