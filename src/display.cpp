// ============================================================================
//  電子ペーパー描画
//
//  - 画像は「最後の受信から IMAGE_SETTLE_MS 待ってまとめて描く」
//  - 1 回のまとまりで FULL_REFRESH_KEY_COUNT 個以上のキーが更新されたら全画面リフレッシュ
//  - 押した瞬間はそのキーだけすぐ反転して描く（白黒 2 値の高速描画）
//  - 離したときは RELEASE_SETTLE_MS 待ち、その間に来た新しい画像とまとめて描く
//  - 全画面は 1 枚のバッファに並べて 1 回で描く
//  - 部分描画は行（キーの段）ごとにまとめて 1 回で描く
//    （このドライバの描画時間は幅ではなく高さでほぼ決まるため）
//
//  電子ペーパーのグレー: 0x0 = 黒, 0xF = 白。1 バイトに 2 画素、偶数 x が下位 4 ビット
// ============================================================================
#include "display.h"

#include <Arduino.h>
#include <esp_idf_version.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include "epd_driver.h"
#include "ed047tc1.h"
#include "firasans.h"

#if ESP_IDF_VERSION_MAJOR >= 5
#include "esp32s3/rom/tjpgd.h"
#define TJPGD_UINT UINT
#else
#include "esp32/rom/tjpgd.h"
#define TJPGD_UINT uint32_t
#endif

#include "config.h"
#include "log.h"

namespace {

constexpr int kKeyBytes = KEY_PX * KEY_PX / 2;

enum MsgType : uint8_t { MSG_JPEG, MSG_FILL_KEY, MSG_FILL_ALL, MSG_PRESS, MSG_RELEASE, MSG_IDLE };

struct Msg {
    MsgType type;
    uint8_t key;
    uint8_t value;
    uint8_t* data;
    size_t len;
};

struct KeyState {
    uint8_t* img = nullptr;     // 表示用 4bpp 画像（反転前）
    bool has_image = false;
    bool dirty = false;         // 画像が変わったがまだ描いていない
    bool pressed = false;       // 今押されているか
    bool shown_pressed = false; // 画面上で反転表示になっているか
};

constexpr int kLineBytes = EPD_WIDTH / 4;             // 1 行分の駆動データ（2 ビット/画素）
constexpr int kBandMaxWidth = KEY_COLS * KEY_PX + (KEY_COLS - 1) * KEY_GAP;

QueueHandle_t s_queue = nullptr;
KeyState s_keys[KEY_COUNT];
uint8_t* s_scratch = nullptr;  // 1 キー分の作業バッファ
uint8_t* s_fb = nullptr;       // 全画面バッファ（4bpp）
uint8_t* s_band = nullptr;     // 1 段分のバッファ（4bpp）
uint8_t* s_drive = nullptr;    // 高速描画用の駆動データ（KEY_PX 行分）

uint16_t s_batch_mask = 0;     // 今回のまとまりで画像が更新されたキー
uint32_t s_batch_start = 0;
uint32_t s_last_event = 0;
bool s_idle_requested = false;
volatile bool s_busy = false;  // 電子ペーパーを駆動中（タッチはこの間 I2C を読まない）
char s_reset_reason[24] = "";

const char* resetReasonName(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

// 内部 RAM の空き（今 / 起動後の最小 / 最大の連続領域）
void logHeap(const char* tag) {
    LOGF("%s heap: free %u min %u largest %u", tag,
         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
         (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

// 電子ペーパーの電源を入れて駆動を始める／終える
void beginDrive(const char* what) {
    LOGF("render %s start", what);
    logHeap("  ");
    s_busy = true;
    epd_poweron();
}

void endDrive() {
    epd_poweroff();
    s_busy = false;
}

// ---------------------------------------------------------------------------
//  座標
// ---------------------------------------------------------------------------
Rect_t keyRect(int k) {
    const int col = k % KEY_COLS;
    const int row = k / KEY_COLS;
    Rect_t r;
    r.x = GRID_X + col * (KEY_PX + KEY_GAP);
    r.y = GRID_Y + row * (KEY_PX + KEY_GAP);
    r.width = KEY_PX;
    r.height = KEY_PX;
    return r;
}

// ---------------------------------------------------------------------------
//  4bpp 変換
// ---------------------------------------------------------------------------
const uint8_t kBayer4[4][4] = {
    {0, 8, 2, 10},
    {12, 4, 14, 6},
    {3, 11, 1, 9},
    {15, 7, 13, 5},
};

inline uint8_t toLevel(uint8_t g, int x, int y) {
#if USE_DITHER
    const uint16_t scaled = (uint16_t)g * 15;       // 0..3825
    uint8_t level = scaled / 255;
    const uint16_t frac = scaled % 255;             // 0..254
    if (level < 15 && frac * 16 > (uint16_t)kBayer4[y & 3][x & 3] * 255 + 127) level++;
    return level;
#else
    (void)x;
    (void)y;
    return (uint8_t)(((uint16_t)g * 15 + 127) / 255);
#endif
}

inline void putPixel(uint8_t* buf, int x, int y, uint8_t level) {
    uint8_t* p = &buf[y * (KEY_PX / 2) + x / 2];
    if (x & 1) {
        *p = (*p & 0x0F) | (level << 4);
    } else {
        *p = (*p & 0xF0) | level;
    }
}

void fillKeyImage(uint8_t* buf, uint8_t gray8) {
    for (int y = 0; y < KEY_PX; y++)
        for (int x = 0; x < KEY_PX; x++) putPixel(buf, x, y, toLevel(gray8, x, y));
}

// ---------------------------------------------------------------------------
//  JPEG デコード（ESP32-S3 の ROM に入っている TJpgDec を使う）
// ---------------------------------------------------------------------------
struct JpegCtx {
    const uint8_t* data;
    size_t len;
    size_t pos;
    uint8_t* gray;  // デコード結果（8bit グレー、w*h）
    int w;
    int h;
};

uint8_t s_tjpgd_work[4096];

TJPGD_UINT jpegInput(JDEC* jd, uint8_t* buf, TJPGD_UINT n) {
    JpegCtx* c = (JpegCtx*)jd->device;
    size_t remain = c->len - c->pos;
    if (n > remain) n = remain;
    if (buf) memcpy(buf, c->data + c->pos, n);
    c->pos += n;
    return n;
}

TJPGD_UINT jpegOutput(JDEC* jd, void* bitmap, JRECT* rect) {
    JpegCtx* c = (JpegCtx*)jd->device;
    const uint8_t* rgb = (const uint8_t*)bitmap;
    for (int y = rect->top; y <= rect->bottom; y++) {
        for (int x = rect->left; x <= rect->right; x++) {
            const uint8_t r = *rgb++, g = *rgb++, b = *rgb++;
            if (x < c->w && y < c->h) {
                c->gray[y * c->w + x] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
            }
        }
    }
    return 1;
}

// JPEG → 180° 回転 → KEY_PX に拡大 → 4bpp
bool decodeKeyJpeg(const uint8_t* data, size_t len, uint8_t* out) {
    JpegCtx ctx = {data, len, 0, nullptr, 0, 0};
    JDEC jd;
    JRESULT rc = jd_prepare(&jd, jpegInput, s_tjpgd_work, sizeof(s_tjpgd_work), &ctx);
    if (rc != JDR_OK) {
        LOGF("jpeg: prepare error %d", rc);
        return false;
    }
    ctx.w = jd.width;
    ctx.h = jd.height;
    // 拡大計算のオーバーフローを避けるため 256px まで
    if (ctx.w <= 0 || ctx.h <= 0 || ctx.w > 256 || ctx.h > 256) {
        LOGF("jpeg: bad size %dx%d", ctx.w, ctx.h);
        return false;
    }
    ctx.gray = (uint8_t*)ps_malloc(ctx.w * ctx.h);
    if (!ctx.gray) return false;
    memset(ctx.gray, 0, ctx.w * ctx.h);

    rc = jd_decomp(&jd, jpegOutput, 0);
    if (rc != JDR_OK) {
        LOGF("jpeg: decomp error %d", rc);
        free(ctx.gray);
        return false;
    }

    // バイリニアで拡大。SRC_ROTATE_180 なら取り出し位置を反転させて回転を戻す
    const int sw = ctx.w, sh = ctx.h;
    for (int y = 0; y < KEY_PX; y++) {
        // 画素中心どうしを合わせる（16.16 固定小数点）
        int32_t fy = ((2 * y + 1) * sh * 32768) / KEY_PX - 32768;
        if (fy < 0) fy = 0;
        int y0 = fy >> 16;
        int y1 = y0 + 1 < sh ? y0 + 1 : sh - 1;
        int32_t wy = fy & 0xFFFF;
        for (int x = 0; x < KEY_PX; x++) {
            int32_t fx = ((2 * x + 1) * sw * 32768) / KEY_PX - 32768;
            if (fx < 0) fx = 0;
            int x0 = fx >> 16;
            int x1 = x0 + 1 < sw ? x0 + 1 : sw - 1;
            int32_t wx = fx & 0xFFFF;

            int sx0 = x0, sx1 = x1, sy0 = y0, sy1 = y1;
#if SRC_ROTATE_180
            sx0 = sw - 1 - x0; sx1 = sw - 1 - x1;
            sy0 = sh - 1 - y0; sy1 = sh - 1 - y1;
#endif
            const int32_t p00 = ctx.gray[sy0 * sw + sx0];
            const int32_t p01 = ctx.gray[sy0 * sw + sx1];
            const int32_t p10 = ctx.gray[sy1 * sw + sx0];
            const int32_t p11 = ctx.gray[sy1 * sw + sx1];
            const int32_t top = p00 + (((p01 - p00) * wx) >> 16);
            const int32_t bot = p10 + (((p11 - p10) * wx) >> 16);
            const int32_t v = top + (((bot - top) * wy) >> 16);
            putPixel(out, x, y, toLevel((uint8_t)v, x, y));
        }
    }
    free(ctx.gray);
    return true;
}

// ---------------------------------------------------------------------------
//  描画
// ---------------------------------------------------------------------------
// 画面に出す 1 キー分の画像を s_scratch に作る
void composeKey(int k) {
    KeyState& ks = s_keys[k];
    if (ks.has_image) {
        memcpy(s_scratch, ks.img, kKeyBytes);
    } else {
        memset(s_scratch, 0xFF, kKeyBytes);  // 白
#if DRAW_EMPTY_KEY_FRAME
        for (int i = 0; i < KEY_PX; i++) {
            for (int t = 0; t < 2; t++) {
                putPixel(s_scratch, i, t, 0x8);
                putPixel(s_scratch, i, KEY_PX - 1 - t, 0x8);
                putPixel(s_scratch, t, i, 0x8);
                putPixel(s_scratch, KEY_PX - 1 - t, i, 0x8);
            }
        }
#endif
    }
    if (ks.pressed) {
        for (int i = 0; i < kKeyBytes; i++) s_scratch[i] = ~s_scratch[i];  // 両方の画素を 15-v に
    }
}

// 4bpp の矩形画像を、より大きな 4bpp バッファの (dx, dy) に貼る（dx は偶数）
void blit(uint8_t* dst, int dst_w, int dx, int dy, const uint8_t* src, int w, int h) {
    for (int y = 0; y < h; y++) {
        memcpy(dst + (dy + y) * (dst_w / 2) + dx / 2, src + y * (w / 2), w / 2);
    }
}

void markShown(int k) {
    s_keys[k].dirty = false;
    s_keys[k].shown_pressed = s_keys[k].pressed;
}

// 通常画質の部分描画。段（行）ごとに、更新するキーの左端〜右端を 1 つの矩形にまとめる
void renderKeys(uint16_t mask) {
    const uint32_t t0 = millis();
    beginDrive("keys");
    for (int row = 0; row < KEY_ROWS; row++) {
        int c0 = -1, c1 = -1;
        for (int c = 0; c < KEY_COLS; c++) {
            if (mask & (1 << (row * KEY_COLS + c))) {
                if (c0 < 0) c0 = c;
                c1 = c;
            }
        }
        if (c0 < 0) continue;

        Rect_t area = keyRect(row * KEY_COLS + c0);
        area.width = (c1 - c0) * (KEY_PX + KEY_GAP) + KEY_PX;

        memset(s_band, 0xFF, area.width / 2 * KEY_PX);
        for (int c = c0; c <= c1; c++) {
            const int k = row * KEY_COLS + c;
            composeKey(k);
            blit(s_band, area.width, (c - c0) * (KEY_PX + KEY_GAP), 0, s_scratch, KEY_PX, KEY_PX);
            markShown(k);
        }
        epd_clear_area_cycles(area, PARTIAL_CLEAR_CYCLES, PARTIAL_CLEAR_TIME);
        epd_draw_grayscale_image(area, s_band);
    }
    endDrive();
    LOGF("render keys 0x%04X (%lu ms)", mask, (unsigned long)(millis() - t0));
}

// 全キーを全画面バッファに並べる
void composeFullScreen() {
    memset(s_fb, 0xFF, EPD_WIDTH / 2 * EPD_HEIGHT);
    for (int k = 0; k < KEY_COUNT; k++) {
        composeKey(k);
        const Rect_t r = keyRect(k);
        blit(s_fb, EPD_WIDTH, r.x, r.y, s_scratch, KEY_PX, KEY_PX);
        markShown(k);
    }
}

void renderFull() {
    const uint32_t t0 = millis();
    composeFullScreen();
    beginDrive("full");
    epd_clear();
    epd_draw_grayscale_image(epd_full_screen(), s_fb);
    endDrive();
    LOGF("render full (%lu ms)", (unsigned long)(millis() - t0));
}

void renderIdle() {
    composeFullScreen();
    int32_t x = GRID_X;
    int32_t y = EPD_HEIGHT - 30;
    char msg[96];
    snprintf(msg, sizeof(msg), "E-paper Deck  -  waiting for host   (reset: %s)", s_reset_reason);
    writeln((GFXfont*)&FiraSans, msg, &x, &y, s_fb);
    beginDrive("idle");
    epd_clear();
    epd_draw_grayscale_image(epd_full_screen(), s_fb);
    endDrive();
    LOGF("render idle done (last reset: %s)", s_reset_reason);
}

// ---------------------------------------------------------------------------
//  押下時の高速反転
//  黒にしたい画素は「黒へ」、白にしたい画素は「白へ」を同時に数回駆動する。
//  16 階調を 15 フレームかけて描く通常描画より速いが、白黒 2 値になる。
//  行データの作り方は LilyGo ドライバの epd_push_pixels と同じ
//  （1 画素 2 ビット: 01 = 黒へ, 10 = 白へ, 00 = 何もしない）
// ---------------------------------------------------------------------------
void buildDriveRows(const Rect_t& area) {
    memset(s_drive, 0, KEY_PX * kLineBytes);
    for (int y = 0; y < area.height; y++) {
        uint8_t* row = s_drive + y * kLineBytes;
        const uint8_t* src = s_scratch + y * (KEY_PX / 2);
        for (int i = 0; i < area.width; i++) {
            const uint8_t level = (i & 1) ? (src[i / 2] >> 4) : (src[i / 2] & 0x0F);
            const uint8_t code = level < PRESS_FAST_THRESHOLD ? 0b01 : 0b10;
            const int x = area.x + i;
            row[x / 4] |= code << (2 * (x % 4));
        }
        // ドライバの reorder_line_buffer と同じ並べ替え（32 ビットごとに上下 16 ビットを入れ替え）
        uint32_t* w = (uint32_t*)row;
        for (int j = 0; j < kLineBytes / 4; j++) w[j] = (w[j] >> 16) | (w[j] << 16);
    }
}

void pushDriveFrame(const Rect_t& area, uint32_t time_dus) {
    int skipping = 0;
    epd_start_frame();
    for (int i = 0; i < EPD_HEIGHT; i++) {
        if (i < area.y || i >= area.y + area.height) {
            // ドライバの skip_row と同じ手順
            if (skipping == 0) {
                epd_switch_buffer();
                memset(epd_get_current_buffer(), 0, kLineBytes);
                epd_switch_buffer();
                memset(epd_get_current_buffer(), 0, kLineBytes);
                epd_output_row(time_dus);
            } else if (skipping < 2) {
                epd_output_row(10);
            } else {
                epd_skip();
            }
            skipping++;
        } else {
            memcpy(epd_get_current_buffer(), s_drive + (i - area.y) * kLineBytes, kLineBytes);
            epd_output_row(time_dus);
            skipping = 0;
        }
    }
    if (!skipping) epd_output_row(time_dus);
    epd_end_frame();
}

void renderPressFast(uint16_t mask) {
    const uint32_t t0 = millis();
    beginDrive("press");
    for (int k = 0; k < KEY_COUNT; k++) {
        if (!(mask & (1 << k))) continue;
        composeKey(k);  // pressed なので反転済み
        const Rect_t area = keyRect(k);
        buildDriveRows(area);
        for (int f = 0; f < PRESS_FAST_FRAMES; f++) pushDriveFrame(area, PRESS_FAST_TIME * 10);
        markShown(k);
    }
    endDrive();
    LOGF("render press 0x%04X (%lu ms)", mask, (unsigned long)(millis() - t0));
}

// ---------------------------------------------------------------------------
//  メッセージ処理
// ---------------------------------------------------------------------------
void markImageChanged(int k, uint32_t now) {
    s_keys[k].has_image = true;
    s_keys[k].dirty = true;
    s_batch_mask |= (1 << k);
    if (s_batch_start == 0) s_batch_start = now;
    s_last_event = now;
}

void handleMsg(const Msg& m) {
    const uint32_t now = millis();
    switch (m.type) {
        case MSG_JPEG:
            if (m.key < KEY_COUNT && decodeKeyJpeg(m.data, m.len, s_keys[m.key].img)) {
                markImageChanged(m.key, now);
            }
            free(m.data);
            break;
        case MSG_FILL_KEY:
            if (m.key < KEY_COUNT) {
                fillKeyImage(s_keys[m.key].img, m.value);
                markImageChanged(m.key, now);
            }
            break;
        case MSG_FILL_ALL:
            for (int k = 0; k < KEY_COUNT; k++) {
                fillKeyImage(s_keys[k].img, m.value);
                markImageChanged(k, now);
            }
            break;
        case MSG_PRESS:
            if (m.key < KEY_COUNT) s_keys[m.key].pressed = true;
            break;
        case MSG_RELEASE:
            if (m.key < KEY_COUNT) {
                s_keys[m.key].pressed = false;
                if (s_batch_start == 0) s_batch_start = now;
                s_last_event = now;
            }
            break;
        case MSG_IDLE:
            for (int k = 0; k < KEY_COUNT; k++) {
                s_keys[k].has_image = false;
                s_keys[k].dirty = false;
            }
            s_batch_mask = 0;
            s_batch_start = 0;
            s_idle_requested = true;
            break;
    }
}

void renderTask(void*) {
    for (;;) {
        Msg m;
        if (xQueueReceive(s_queue, &m, pdMS_TO_TICKS(10)) == pdTRUE) {
            handleMsg(m);
            while (xQueueReceive(s_queue, &m, 0) == pdTRUE) handleMsg(m);
        }
        const uint32_t now = millis();

        if (s_idle_requested) {
            s_idle_requested = false;
            renderIdle();
            continue;
        }

        // 押した瞬間の反転は待たずに描く
        uint16_t press_mask = 0;
        for (int k = 0; k < KEY_COUNT; k++) {
            if (s_keys[k].pressed && !s_keys[k].shown_pressed) press_mask |= (1 << k);
        }
        if (press_mask) {
            renderPressFast(press_mask);
            continue;
        }

        // 画像の更新と反転解除はまとめて描く
        uint16_t dirty_mask = 0;
        for (int k = 0; k < KEY_COUNT; k++) {
            if (s_keys[k].dirty || s_keys[k].pressed != s_keys[k].shown_pressed) {
                dirty_mask |= (1 << k);
            }
        }
        if (!dirty_mask) continue;

        const uint32_t settle = IMAGE_SETTLE_MS > RELEASE_SETTLE_MS ? IMAGE_SETTLE_MS : RELEASE_SETTLE_MS;
        const bool settled = now - s_last_event >= settle;
        const bool overdue = s_batch_start != 0 && now - s_batch_start >= IMAGE_MAX_DELAY_MS;
        if (!settled && !overdue) continue;

        if (__builtin_popcount(s_batch_mask) >= FULL_REFRESH_KEY_COUNT) {
            renderFull();  // 15 キー分まとめて来た → 残像の掃除を兼ねて全画面
        } else {
            renderKeys(dirty_mask);
        }
        s_batch_mask = 0;
        s_batch_start = 0;
    }
}

bool post(const Msg& m) {
    if (!s_queue) return false;
    return xQueueSend(s_queue, &m, 0) == pdTRUE;
}

}  // namespace

namespace Display {

void begin() {
    snprintf(s_reset_reason, sizeof(s_reset_reason), "%s", resetReasonName(esp_reset_reason()));
    epd_init();
    s_scratch = (uint8_t*)ps_malloc(kKeyBytes);
    s_fb = (uint8_t*)ps_malloc(EPD_WIDTH / 2 * EPD_HEIGHT);
    s_band = (uint8_t*)ps_malloc(kBandMaxWidth / 2 * KEY_PX);
    // 内部 RAM はドライバの作業タスク用に空けておく
    s_drive = (uint8_t*)ps_malloc(KEY_PX * kLineBytes);
    for (int k = 0; k < KEY_COUNT; k++) {
        s_keys[k].img = (uint8_t*)ps_malloc(kKeyBytes);
        memset(s_keys[k].img, 0xFF, kKeyBytes);
    }
    s_queue = xQueueCreate(64, sizeof(Msg));
    s_idle_requested = true;
    // 電子ペーパーは Arduino の loop と同じコア 1 で回す
    xTaskCreatePinnedToCore(renderTask, "render", 8192, nullptr, 3, nullptr, 1);
}

void showIdle() {
    Msg m = {MSG_IDLE, 0, 0, nullptr, 0};
    post(m);
}

void submitKeyJpeg(uint8_t key, const uint8_t* jpeg, size_t len) {
    uint8_t* copy = (uint8_t*)ps_malloc(len);
    if (!copy) {
        LOGF("submit: no memory");
        return;
    }
    memcpy(copy, jpeg, len);
    Msg m = {MSG_JPEG, key, 0, copy, len};
    if (!post(m)) {
        LOGF("submit: queue full, drop key %u", key);
        free(copy);
    }
}

void fillKey(uint8_t key, uint8_t gray8) {
    Msg m = {MSG_FILL_KEY, key, gray8, nullptr, 0};
    post(m);
}

void fillAll(uint8_t gray8) {
    Msg m = {MSG_FILL_ALL, 0, gray8, nullptr, 0};
    post(m);
}

bool busy() {
    return s_busy;
}

const char* resetReason() {
    return s_reset_reason;
}

void setPressed(uint8_t key, bool pressed) {
    Msg m = {pressed ? MSG_PRESS : MSG_RELEASE, key, 0, nullptr, 0};
    post(m);
}

}  // namespace Display
