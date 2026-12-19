#include "display.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "sdkconfig.h"

#if CONFIG_CC_DISPLAY_ENABLE
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_ssd1306.h"
#endif

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------
constexpr int     WIDTH          = 128;
constexpr int     HEIGHT         = 64;
constexpr uint8_t PAGES          = HEIGHT / 8;   // 8 text rows, 1 byte = 8 vertical pixels
constexpr int     SMALL_CELL_W   = 6;            // 5 px glyph + 1 px gap
constexpr int     BIG_CELL_W     = 12;           // 10 px glyph + 2 px gap
constexpr int     SMALL_COLS     = WIDTH / SMALL_CELL_W;  // 21
constexpr int     BIG_COLS       = WIDTH / BIG_CELL_W;    // 10

// Classic 5x7 ASCII font (0x20..0x7E), column-major, bit 0 = top pixel
static const uint8_t FONT_5X7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7F,0x14,0x7F,0x14}, // ' ' ! " #
    {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00}, // $ % & '
    {0x00,0x1C,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1C,0x00}, {0x08,0x2A,0x1C,0x2A,0x08}, {0x08,0x08,0x3E,0x08,0x08}, // ( ) * +
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02}, // , - . /
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31}, // 0 1 2 3
    {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03}, // 4 5 6 7
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00}, {0x00,0x56,0x36,0x00,0x00}, // 8 9 : ;
    {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14}, {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06}, // < = > ?
    {0x32,0x49,0x79,0x41,0x3E}, {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22}, // @ A B C
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x01,0x01}, {0x3E,0x41,0x41,0x51,0x32}, // D E F G
    {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41}, // H I J K
    {0x7F,0x40,0x40,0x40,0x40}, {0x7F,0x02,0x04,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E}, // L M N O
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31}, // P Q R S
    {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F}, {0x7F,0x20,0x18,0x20,0x7F}, // T U V W
    {0x63,0x14,0x08,0x14,0x63}, {0x03,0x04,0x78,0x04,0x03}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00}, // X Y Z [
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40}, // \ ] ^ _
    {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78}, {0x7F,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20}, // ` a b c
    {0x38,0x44,0x44,0x48,0x7F}, {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7E,0x09,0x01,0x02}, {0x08,0x14,0x54,0x54,0x3C}, // d e f g
    {0x7F,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x20,0x40,0x44,0x3D,0x00}, {0x00,0x7F,0x10,0x28,0x44}, // h i j k
    {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x18,0x04,0x78}, {0x7C,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38}, // l m n o
    {0x7C,0x14,0x14,0x14,0x08}, {0x08,0x14,0x14,0x18,0x7C}, {0x7C,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20}, // p q r s
    {0x04,0x3F,0x44,0x40,0x20}, {0x3C,0x40,0x40,0x20,0x7C}, {0x1C,0x20,0x40,0x20,0x1C}, {0x3C,0x40,0x30,0x40,0x3C}, // t u v w
    {0x44,0x28,0x10,0x28,0x44}, {0x0C,0x50,0x50,0x50,0x3C}, {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00}, // x y z {
    {0x00,0x00,0x7F,0x00,0x00}, {0x00,0x41,0x36,0x08,0x00}, {0x08,0x04,0x08,0x10,0x08},                              // | } ~
};

// 8x8 key icons, same column-major layout; numbers match CC_ICON_* in careconnect_packet.h
static const uint8_t ICONS_8X8[][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},  //  0 NONE
    {0x00,0x00,0x00,0xDF,0xDF,0x00,0x00,0x00},  //  1 SOS
    {0x18,0x18,0x18,0xFF,0xFF,0x18,0x18,0x18},  //  2 NURSE
    {0x0F,0xF8,0x0F,0x00,0x0E,0xFF,0x1F,0x0E},  //  3 FOOD
    {0xE0,0x30,0xF8,0x3C,0xF6,0x23,0x01,0x00},  //  4 CLEAN
    {0x00,0x70,0xFC,0xDF,0xFC,0x70,0x00,0x00},  //  5 WATER
    {0x1F,0x30,0x1C,0x30,0x1F,0x00,0x3F,0x21},  //  6 TOILET
    {0x00,0x88,0xCC,0x6E,0x3B,0x19,0x08,0x00},  //  7 PAIN
    {0x7F,0x1F,0x18,0x1C,0x1C,0x1C,0x1C,0x78},  //  8 BED
    {0x0C,0x12,0xE1,0xC1,0xC1,0xE1,0x12,0x0C},  //  9 LIGHT
    {0x03,0x0F,0x3E,0x70,0x60,0xC0,0xE0,0xE0},  // 10 PHONE
    {0x0C,0x32,0x71,0x79,0x3F,0x1E,0x0C,0x00},  // 11 PILL
    {0x00,0x02,0x03,0xB1,0xB9,0x0F,0x06,0x00},  // 12 HELP
};
constexpr uint8_t ICON_COUNT = sizeof(ICONS_8X8) / sizeof(ICONS_8X8[0]);

static uint8_t s_fb[WIDTH * PAGES];
static bool    s_ready = false;

#if CONFIG_CC_DISPLAY_ENABLE
static const char *TAG = "display";

constexpr gpio_num_t PIN_VEXT_CTRL = GPIO_NUM_36;  // Same rail as radio_hal; powers the OLED
constexpr uint8_t    OLED_I2C_ADDR = 0x3C;

static i2c_master_bus_handle_t   s_bus   = nullptr;
static esp_lcd_panel_io_handle_t s_io    = nullptr;
static esp_lcd_panel_handle_t    s_panel = nullptr;
#endif

static const uint8_t* glyph_for(char c)
{
    if (c < 0x20 || c > 0x7E) c = '?';
    return FONT_5X7[c - 0x20];
}

static void draw_small_row(uint8_t page, const char *text, bool invert)
{
    uint8_t *row = &s_fb[page * WIDTH];
    memset(row, invert ? 0xFF : 0x00, WIDTH);

    for (int col = 0; text[col] != '\0' && col < SMALL_COLS; ++col) {
        const uint8_t *g = glyph_for(text[col]);
        for (int i = 0; i < 5; ++i) {
            row[col * SMALL_CELL_W + i] = invert ? static_cast<uint8_t>(~g[i]) : g[i];
        }
    }
}

// Double every bit: bit n of the 5x7 column becomes bits 2n and 2n+1
static uint16_t stretch_column(uint8_t bits)
{
    uint16_t out = 0;
    for (int i = 0; i < 8; ++i) {
        if (bits & (1u << i)) out |= 3u << (2 * i);
    }
    return out;
}

void display_clear(void)
{
    memset(s_fb, 0, sizeof(s_fb));
}

void display_header(const char *fmt, ...)
{
    if (!s_ready) return;
    char text[SMALL_COLS + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    draw_small_row(0, text, true);
}

void display_print(uint8_t row, const char *fmt, ...)
{
    if (!s_ready || row >= PAGES) return;
    char text[SMALL_COLS + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    draw_small_row(row, text, false);
}

void display_print_inverted(uint8_t row, const char *fmt, ...)
{
    if (!s_ready || row >= PAGES) return;
    char text[SMALL_COLS + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    draw_small_row(row, text, true);
}

void display_print_big(uint8_t row, const char *fmt, ...)
{
    if (!s_ready || row + 1 >= PAGES) return;
    char text[BIG_COLS + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    uint8_t *top = &s_fb[row * WIDTH];
    uint8_t *bot = &s_fb[(row + 1) * WIDTH];
    memset(top, 0, WIDTH);
    memset(bot, 0, WIDTH);

    const int len = static_cast<int>(strlen(text));
    const int x0  = (WIDTH - len * BIG_CELL_W + 2) / 2;  // +2: ignore trailing gap when centering

    for (int col = 0; col < len; ++col) {
        const uint8_t *g = glyph_for(text[col]);
        for (int i = 0; i < 5; ++i) {
            const uint16_t s = stretch_column(g[i]);
            for (int dx = 0; dx < 2; ++dx) {
                const int x = x0 + col * BIG_CELL_W + i * 2 + dx;
                if (x < 0 || x >= WIDTH) continue;
                top[x] = static_cast<uint8_t>(s & 0xFF);
                bot[x] = static_cast<uint8_t>(s >> 8);
            }
        }
    }
}

void display_icon(uint8_t row, int x, uint8_t icon, bool big)
{
    if (!s_ready || icon == 0 || icon >= ICON_COUNT || row >= PAGES || (big && row + 1 >= PAGES)) return;
    const uint8_t *g = ICONS_8X8[icon];
    for (int i = 0; i < 8; ++i) {
        if (!big) {
            if (x + i >= 0 && x + i < WIDTH) s_fb[row * WIDTH + x + i] = g[i];
            continue;
        }
        const uint16_t s = stretch_column(g[i]);
        for (int dx = 0; dx < 2; ++dx) {
            const int px = x + i * 2 + dx;
            if (px < 0 || px >= WIDTH) continue;
            s_fb[row * WIDTH + px]       = static_cast<uint8_t>(s & 0xFF);
            s_fb[(row + 1) * WIDTH + px] = static_cast<uint8_t>(s >> 8);
        }
    }
}

#if CONFIG_CC_DISPLAY_ENABLE

void display_set_contrast(uint8_t level)
{
    if (!s_ready) return;
    esp_lcd_panel_io_tx_param(s_io, 0x81, &level, 1);   // SSD1306 "set contrast"
}

bool display_init(void)
{
    if (s_ready) return true;

    // Vext powers the OLED on Heltec V3.x (active LOW). Idempotent with radio_init().
    gpio_config_t vext_cfg = {
        .pin_bit_mask = 1ULL << PIN_VEXT_CTRL,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&vext_cfg);
    gpio_set_level(PIN_VEXT_CTRL, 0);
    vTaskDelay(pdMS_TO_TICKS(50));  // Let the OLED supply settle before reset

    i2c_master_bus_config_t bus_cfg = {};
    bus_cfg.i2c_port = I2C_NUM_0;
    bus_cfg.sda_io_num = static_cast<gpio_num_t>(CONFIG_CC_OLED_SDA);
    bus_cfg.scl_io_num = static_cast<gpio_num_t>(CONFIG_CC_OLED_SCL);
    bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    bus_cfg.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&bus_cfg, &s_bus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C bus init failed — display disabled");
        return false;
    }

    esp_lcd_panel_io_i2c_config_t io_cfg = {};
    io_cfg.dev_addr = OLED_I2C_ADDR;
    io_cfg.scl_speed_hz = 400 * 1000;
    io_cfg.control_phase_bytes = 1;
    io_cfg.dc_bit_offset = 6;
    io_cfg.lcd_cmd_bits = 8;
    io_cfg.lcd_param_bits = 8;
    if (esp_lcd_new_panel_io_i2c(s_bus, &io_cfg, &s_io) != ESP_OK) {
        ESP_LOGW(TAG, "Panel IO init failed — display disabled");
        return false;
    }

    esp_lcd_panel_ssd1306_config_t ssd1306_cfg = {};
    ssd1306_cfg.height = HEIGHT;
    esp_lcd_panel_dev_config_t panel_cfg = {};
    panel_cfg.bits_per_pixel = 1;
    panel_cfg.reset_gpio_num = CONFIG_CC_OLED_RST;
    panel_cfg.vendor_config = &ssd1306_cfg;
    if (esp_lcd_new_panel_ssd1306(s_io, &panel_cfg, &s_panel) != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 panel create failed — display disabled");
        return false;
    }

    // A missing/unpowered panel NACKs here, so this is the real presence check
    if (esp_lcd_panel_reset(s_panel) != ESP_OK ||
        esp_lcd_panel_init(s_panel) != ESP_OK ||
        esp_lcd_panel_mirror(s_panel, true, true) != ESP_OK ||  // Heltec mounts the panel rotated 180°
        esp_lcd_panel_disp_on_off(s_panel, true) != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 not responding at 0x%02X — display disabled", OLED_I2C_ADDR);
        return false;
    }

    s_ready = true;
    display_clear();
    display_flush();
    ESP_LOGI(TAG, "SSD1306 128x64 OLED ready (SDA=%d, SCL=%d, RST=%d)",
             CONFIG_CC_OLED_SDA, CONFIG_CC_OLED_SCL, CONFIG_CC_OLED_RST);
    return true;
}

void display_flush(void)
{
    if (!s_ready) return;
    if (esp_lcd_panel_draw_bitmap(s_panel, 0, 0, WIDTH, HEIGHT, s_fb) != ESP_OK) {
        ESP_LOGW(TAG, "Display flush failed");
    }
}

void display_sleep(void)
{
    if (!s_ready) return;
    esp_lcd_panel_disp_on_off(s_panel, false);
}

#else // !CONFIG_CC_DISPLAY_ENABLE

bool display_init(void) { return false; }
void display_set_contrast(uint8_t) {}
void display_flush(void) {}
void display_sleep(void) {}

#endif
