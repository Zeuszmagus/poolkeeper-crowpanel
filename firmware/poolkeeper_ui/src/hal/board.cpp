#include "board.h"

#include <Arduino.h>
#include <Wire.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <Adafruit_NeoPixel.h>
#include <cst816t.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include "../app_config.h"

namespace {

// --- ST77961 kijelző (gyári konfiguráció szerint) ---
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST77961 panel_;
  lgfx::Bus_SPI bus_;

public:
  LGFX() {
    {
      auto cfg = bus_.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 80000000;
      cfg.freq_read = 20000000;
      cfg.spi_3wire = true;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = pins::LCD_SCLK;
      cfg.pin_mosi = pins::LCD_MOSI;
      cfg.pin_miso = -1;
      cfg.pin_dc = pins::LCD_DC;
      bus_.config(cfg);
      panel_.setBus(&bus_);
    }
    {
      auto cfg = panel_.config();
      cfg.pin_cs = pins::LCD_CS;
      cfg.pin_rst = pins::LCD_RST;
      cfg.pin_busy = -1;
      cfg.memory_width = PK_SCREEN_W;
      cfg.memory_height = PK_SCREEN_H;
      cfg.panel_width = PK_SCREEN_W;
      cfg.panel_height = PK_SCREEN_H;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits = 1;
      cfg.readable = false;
      cfg.invert = false;
      cfg.rgb_order = true;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      panel_.config(cfg);
    }
    setPanel(&panel_);
  }
};

LGFX gfx;
cst816t touch(Wire, pins::TOUCH_RST, pins::TOUCH_INT);
Adafruit_NeoPixel ring(8, pins::RGB_LED, NEO_GRB + NEO_KHZ800);

lv_display_t *g_disp = nullptr;
volatile uint32_t g_knob_activity_ms = 0;
QueueHandle_t g_knob_q = nullptr;

// --- Szoftveres képdöntés (a ferdén beépített kijelző kiegyenesítése) ---
// Az LVGL a teljes képet egy PSRAM-pufferbe rajzolja (DIRECT mód), a kiküldés a változott
// terület elforgatott befoglaló téglalapját bilineáris mintavétellel számolja újra.
// + szög = a kép az óramutató járásával egyezően fordul.
constexpr int TILT_MAX = 100;     // ±10,0°
constexpr int CHUNK_ROWS = 16;    // egyszerre számolt sorok (belső RAM, DMA)
uint16_t *g_fb = nullptr;         // LVGL képpuffer, natív RGB565
uint16_t *g_chunk[2] = {};        // bájtcserélt RGB565 a panelnek
int g_tilt = 0;                   // tized fok
int32_t g_cos = 65536, g_sin = 0; // 16.16 fixpontos
float g_cosf = 1.0f, g_sinf = 0.0f;
constexpr int MAX_PEND = 16;
lv_area_t g_pend[MAX_PEND];
int g_npend = 0;
bool g_pend_overflow = false;

inline uint32_t rgb_expand(uint16_t c) { return (c | ((uint32_t)c << 16)) & 0x07E0F81Fu; }
inline uint32_t rgb_lerp(uint32_t a, uint32_t b, uint32_t w) {  // w: 0..32
  return ((a * (32 - w) + b * w) >> 5) & 0x07E0F81Fu;
}

// Képernyő-koordináta (kijelző) → LVGL-koordináta (visszaforgatás a középpont körül)
void tilt_to_logical(float x, float y, float *lx, float *ly) {
  constexpr float c = (PK_SCREEN_W - 1) * 0.5f;
  const float dx = x - c, dy = y - c;
  *lx = c + g_cosf * dx + g_sinf * dy;
  *ly = c - g_sinf * dx + g_cosf * dy;
}

void fill_row(uint16_t *out, int x0, int w, int y) {
  constexpr int W = PK_SCREEN_W, H = PK_SCREEN_H;
  if (g_tilt == 0) {
    const uint16_t *src = g_fb + y * W + x0;
    for (int i = 0; i < w; ++i) out[i] = __builtin_bswap16(src[i]);
    return;
  }
  // c = (W-1)/2 → 16.16-ban (W-1)*32768
  constexpr int32_t C16 = (W - 1) * 32768;
  const int32_t dx = x0 * 65536 - C16, dy = y * 65536 - C16;
  int32_t fx = C16 + (int32_t)(((int64_t)g_cos * dx + (int64_t)g_sin * dy) >> 16);
  int32_t fy = C16 + (int32_t)(((int64_t)g_cos * dy - (int64_t)g_sin * dx) >> 16);
  for (int i = 0; i < w; ++i, fx += g_cos, fy -= g_sin) {
    const int ix = fx >> 16, iy = fy >> 16;
    if ((unsigned)ix >= (unsigned)(W - 1) || (unsigned)iy >= (unsigned)(H - 1)) {
      out[i] = 0;  // a négyzet sarka: a kerek kijelzőn nem látszik
      continue;
    }
    const uint16_t *p = g_fb + iy * W + ix;
    const uint32_t wx = (fx >> 11) & 31, wy = (fy >> 11) & 31;
    const uint32_t top = rgb_lerp(rgb_expand(p[0]), rgb_expand(p[1]), wx);
    const uint32_t bot = rgb_lerp(rgb_expand(p[W]), rgb_expand(p[W + 1]), wx);
    const uint32_t v = rgb_lerp(top, bot, wy);
    out[i] = __builtin_bswap16((uint16_t)((v & 0xF81F) | ((v >> 16) & 0x07E0)));
  }
}

// Egy LVGL-terület kiküldése (elforgatva), kétpufferes DMA-val
void push_area(const lv_area_t &a, int &k) {
  int x0 = a.x1, y0 = a.y1, x1 = a.x2, y1 = a.y2;
  if (g_tilt != 0) {
    // A terület sarkainak képe a kijelzőn (előre forgatás), +2 px a bilineáris szomszédok miatt
    constexpr float c = (PK_SCREEN_W - 1) * 0.5f;
    float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;
    const float xs[2] = {(float)a.x1, (float)a.x2}, ys[2] = {(float)a.y1, (float)a.y2};
    for (float sx : xs)
      for (float sy : ys) {
        const float dx = sx - c, dy = sy - c;
        const float X = c + g_cosf * dx - g_sinf * dy, Y = c + g_sinf * dx + g_cosf * dy;
        mnx = fminf(mnx, X), mxx = fmaxf(mxx, X), mny = fminf(mny, Y), mxy = fmaxf(mxy, Y);
      }
    x0 = (int)floorf(mnx) - 2, x1 = (int)ceilf(mxx) + 2, y0 = (int)floorf(mny) - 2, y1 = (int)ceilf(mxy) + 2;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > PK_SCREEN_W - 1) x1 = PK_SCREEN_W - 1;
    if (y1 > PK_SCREEN_H - 1) y1 = PK_SCREEN_H - 1;
  }
  const int w = x1 - x0 + 1;
  if (w <= 0 || y1 < y0) return;
  const int rows_per = CHUNK_ROWS * PK_SCREEN_W / w;  // keskeny területnél több sor fér egy darabba
  for (int y = y0; y <= y1; y += rows_per) {
    const int rows = y1 - y + 1 < rows_per ? y1 - y + 1 : rows_per;
    uint16_t *buf = g_chunk[k];
    for (int r = 0; r < rows; ++r) fill_row(buf + r * w, x0, w, y + r);
    gfx.waitDMA();  // az előző darab még ment: ez a puffer csak utána kerül újra sorra
    gfx.pushImageDMA(x0, y, w, rows, (lgfx::swap565_t *)buf);
    k ^= 1;
  }
}

void disp_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *) {
  // DIRECT módban a terület már a teljes képpufferben van; a kiküldés a kör végén,
  // hogy a forgatott mintavétel minden szomszédos területet frissen lásson.
  if (g_npend < MAX_PEND) g_pend[g_npend++] = *area;
  else g_pend_overflow = true;
  if (lv_display_flush_is_last(disp)) {
    if (gfx.getStartCount() > 0) gfx.endWrite();
    int k = 0;
    if (g_pend_overflow) {
      const lv_area_t full = {0, 0, PK_SCREEN_W - 1, PK_SCREEN_H - 1};
      push_area(full, k);
    } else {
      for (int i = 0; i < g_npend; ++i) push_area(g_pend[i], k);
    }
    gfx.waitDMA();
    g_npend = 0;
    g_pend_overflow = false;
  }
  lv_display_flush_ready(disp);
}

struct VirtTouch {
  volatile bool active;
  int x0, y0, x1, y1;
  uint32_t start, dur;
} vt = {};

void touch_read(lv_indev_t *, lv_indev_data_t *data) {
  if (vt.active) {
    const uint32_t el = millis() - vt.start;
    if (el > vt.dur) {
      vt.active = false;
      data->state = LV_INDEV_STATE_RELEASED;
      return;
    }
    const float k = vt.dur ? (float)el / vt.dur : 1.0f;
    data->point.x = vt.x0 + (int)((vt.x1 - vt.x0) * k);
    data->point.y = vt.y0 + (int)((vt.y1 - vt.y0) * k);
    data->state = LV_INDEV_STATE_PRESSED;
    return;
  }
  if (touch.available()) {
    if (touch.x == 0 && touch.y == 0) {  // érvénytelen minta
      data->state = LV_INDEV_STATE_PRESSED;
      return;
    }
    if (g_tilt != 0) {
      float lx, ly;
      tilt_to_logical(touch.x, touch.y, &lx, &ly);
      data->point.x = (int32_t)lroundf(lx);
      data->point.y = (int32_t)lroundf(ly);
    } else {
      data->point.x = touch.x;
      data->point.y = touch.y;
    }
    data->state = LV_INDEV_STATE_PRESSED;
  } else {
    data->state = LV_INDEV_STATE_RELEASED;
  }
}

// Gyűrű és nyomógomb mintavételezése 2 ms-onként külön taskban.
// Csak eseményeket küld a sorba; LVGL-t kizárólag a loop() kezel.
void knob_task(void *) {
  int prev_a = digitalRead(pins::ENC_A);
  bool btn_down = false;
  uint32_t btn_change = 0, press_start = 0, last_release = 0;
  bool long_sent = false;
  // Rövid nyomás: azonnal a felengedéskor (nincs dupla nyomás-várakozás, ami késleltetné).
  // Hosszú nyomás (vissza / megszakítás): még lenyomva, 1,5 s után.
  // Pergésszűrés: 40 ms stabil állapot; 50 ms-nál rövidebb lenyomás nem számít nyomásnak.
  constexpr uint32_t DEBOUNCE = 40, MIN_PRESS = 50, LONG_MS = 1500;

  for (;;) {
    const uint32_t now = millis();
    // Kvadratúra: A felfutó élén B iránya dönt (gyári logika).
    const int a = digitalRead(pins::ENC_A);
    if (a != prev_a && a == HIGH) {
      KnobEvent ev = digitalRead(pins::ENC_B) != a ? KnobEvent::Cw : KnobEvent::Ccw;
      xQueueSend(g_knob_q, &ev, 0);
      g_knob_activity_ms = now;
    }
    prev_a = a;

    const bool raw_down = digitalRead(pins::ENC_SW) == LOW;
    if (raw_down) g_knob_activity_ms = now;
    if (raw_down != btn_down && now - btn_change >= DEBOUNCE) {
      btn_down = raw_down;
      btn_change = now;
      if (btn_down) {
        press_start = now;
        long_sent = false;
      } else {
        const uint32_t held = now - press_start;
        Serial.printf("[btn] lenyomva %lu ms, előző felengedés óta %lu ms\n", (unsigned long)held,
                      (unsigned long)(press_start - last_release));
        last_release = now;
        if (!long_sent && held >= MIN_PRESS) {
          KnobEvent ev = KnobEvent::Click;
          xQueueSend(g_knob_q, &ev, 0);
        }
      }
    }
    if (btn_down && !long_sent && now - press_start >= LONG_MS) {
      long_sent = true;
      KnobEvent ev = KnobEvent::LongPress;
      xQueueSend(g_knob_q, &ev, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

uint32_t lv_tick_cb() { return millis(); }

}  // namespace

void board_begin() {
  // Kijelző tápsínek, LCD reset
  pinMode(pins::LCD_PWR_1, OUTPUT);
  digitalWrite(pins::LCD_PWR_1, HIGH);
  pinMode(pins::LCD_PWR_2, OUTPUT);
  digitalWrite(pins::LCD_PWR_2, HIGH);
  pinMode(pins::LCD_RST, OUTPUT);
  digitalWrite(pins::LCD_RST, HIGH);
  delay(10);
  digitalWrite(pins::LCD_RST, LOW);
  delay(10);
  digitalWrite(pins::LCD_RST, HIGH);

  pinMode(pins::POWER_LED, OUTPUT);
  digitalWrite(pins::POWER_LED, LOW);

  // Háttérvilágítás a kép felépüléséig sötét
  ledcAttach(pins::BACKLIGHT, 5000, 8);
  ledcWrite(pins::BACKLIGHT, 0);

  Wire.setPins(pins::TOUCH_SDA, pins::TOUCH_SCL);
  Wire.begin();

  pinMode(pins::ENC_A, INPUT);
  pinMode(pins::ENC_B, INPUT);
  pinMode(pins::ENC_SW, INPUT_PULLUP);

  pinMode(pins::RGB_LED_PWR, OUTPUT);
  digitalWrite(pins::RGB_LED_PWR, HIGH);
  ring.begin();
  ring.setBrightness(20);
  ring.clear();
  ring.show();

  gfx.init();
  gfx.initDMA();
  gfx.startWrite();
  gfx.fillScreen(TFT_BLACK);

  touch.begin(mode_touch);

  lv_init();
  lv_tick_set_cb(lv_tick_cb);

  const size_t buf_size = PK_SCREEN_W * PK_SCREEN_H * 2;
  void *b1 = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  g_fb = (uint16_t *)b1;
  for (auto &c : g_chunk)
    c = (uint16_t *)heap_caps_malloc(CHUNK_ROWS * PK_SCREEN_W * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!b1 || !g_chunk[0] || !g_chunk[1]) Serial.println("[board] HIBA: kijelzőpuffer foglalás sikertelen");

  g_disp = lv_display_create(PK_SCREEN_W, PK_SCREEN_H);
  lv_display_set_color_format(g_disp, LV_COLOR_FORMAT_RGB565);
  lv_display_set_flush_cb(g_disp, disp_flush);
  lv_display_set_buffers(g_disp, b1, nullptr, buf_size, LV_DISPLAY_RENDER_MODE_DIRECT);

  lv_indev_t *tp = lv_indev_create();
  lv_indev_set_type(tp, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(tp, touch_read);
  lv_indev_set_display(tp, g_disp);

  g_knob_q = xQueueCreate(32, sizeof(KnobEvent));
  xTaskCreatePinnedToCore(knob_task, "knob", 3072, nullptr, 2, nullptr, 0);
}

void board_set_backlight(uint8_t pct) {
  if (pct > 100) pct = 100;
  ledcWrite(pins::BACKLIGHT, (uint32_t)pct * 255 / 100);
}

lv_display_t *board_display() { return g_disp; }

void board_set_tilt(int tenths) {
  if (tenths > TILT_MAX) tenths = TILT_MAX;
  if (tenths < -TILT_MAX) tenths = -TILT_MAX;
  const float r = tenths * (float)M_PI / 1800.0f;
  g_cosf = cosf(r);
  g_sinf = sinf(r);
  g_cos = (int32_t)lroundf(g_cosf * 65536.0f);
  g_sin = (int32_t)lroundf(g_sinf * 65536.0f);
  g_tilt = tenths;
  if (g_disp) lv_obj_invalidate(lv_display_get_screen_active(g_disp));
}

int board_tilt() { return g_tilt; }

bool board_poll_knob(KnobEvent *ev) { return g_knob_q && xQueueReceive(g_knob_q, ev, 0) == pdTRUE; }

void board_inject_knob(KnobEvent ev) {
  if (g_knob_q) xQueueSend(g_knob_q, &ev, 0);
}

void board_inject_touch(int x0, int y0, int x1, int y1, uint32_t dur_ms) {
  vt.x0 = x0;
  vt.y0 = y0;
  vt.x1 = x1;
  vt.y1 = y1;
  vt.dur = dur_ms < 60 ? 60 : dur_ms;
  vt.start = millis();
  vt.active = true;
}

uint32_t board_last_knob_activity_ms() { return g_knob_activity_ms; }

const char *knob_event_name(KnobEvent ev) {
  switch (ev) {
    case KnobEvent::Cw: return "CW";
    case KnobEvent::Ccw: return "CCW";
    case KnobEvent::Click: return "CLICK";
    case KnobEvent::DoubleClick: return "DOUBLE";
    case KnobEvent::LongPress: return "LONG";
    default: return "NONE";
  }
}

void board_ring_color(uint32_t rgb) {
  static uint32_t last = 0xFFFFFFFF;
  if (rgb == last) return;
  last = rgb;
  for (int i = 0; i < 8; ++i) ring.setPixelColor(i, ring.Color((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF));
  ring.show();
}
