#include "display.h"

#include <string.h>
#include "board.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "font8x8.h"

static const char *TAG = "display";

// Landscape orientation used by LilyGo's firmware (rotation 0): MADCTL 0xE8,
// panel RAM is offset 49 rows. If the image is upside down use 0x28.
#define DISP_MADCTL   0xE8
#define DISP_OFFSET_X 0
#define DISP_OFFSET_Y 49

#define SPI_HOST_ID   SPI2_HOST
#define SPI_CLOCK_HZ  (40 * 1000 * 1000)

// Two DMA bounce buffers, each holding up to BAND_PIXELS pixels.
#define BAND_PIXELS   (DISP_W * 16)
static uint16_t *s_buf[2];
static int s_buf_idx;
static SemaphoreHandle_t s_buf_free;
static SemaphoreHandle_t s_lock;
static esp_lcd_panel_io_handle_t s_io;

typedef struct {
    uint8_t cmd;
    uint8_t data[14];
    uint8_t len;        // number of data bytes
    uint16_t delay_ms;
} lcd_cmd_t;

// ST7796 init sequence from LilyGoLib (LilyGo_LoRa_Pager.cpp, st7796_init_list).
static const lcd_cmd_t s_init[] = {
    { 0x01, {0}, 0, 120 },                      // SWRESET
    { 0x11, {0}, 0, 120 },                      // SLPOUT
    { 0xF0, {0xC3}, 1, 0 },
    { 0xF0, {0xC3}, 1, 0 },
    { 0xF0, {0x96}, 1, 0 },
    { 0x36, {DISP_MADCTL}, 1, 0 },
    { 0x3A, {0x55}, 1, 0 },                     // 16 bpp
    { 0xB4, {0x01}, 1, 0 },
    { 0xB6, {0x80, 0x02, 0x3B}, 3, 0 },
    { 0xE8, {0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33}, 8, 0 },
    { 0xC1, {0x06}, 1, 0 },
    { 0xC2, {0xA7}, 1, 0 },
    { 0xC5, {0x18}, 1, 120 },
    { 0xE0, {0xF0, 0x09, 0x0b, 0x06, 0x04, 0x15, 0x2F, 0x54, 0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B}, 14, 0 },
    { 0xE1, {0xE0, 0x09, 0x0b, 0x06, 0x04, 0x03, 0x2B, 0x43, 0x42, 0x3B, 0x16, 0x14, 0x17, 0x1B}, 14, 120 },
    { 0xF0, {0x3C}, 1, 0 },
    { 0xF0, {0x69}, 1, 120 },
    { 0x21, {0}, 0, 0 },                        // INVON (IPS panel)
    { 0x29, {0}, 0, 0 },                        // DISPON
};

static bool on_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_buf_free, &woken);
    return woken == pdTRUE;
}

static inline uint16_t swap16(uint16_t c)
{
    return (uint16_t)((c >> 8) | (c << 8));
}

static uint16_t *acquire_buf(void)
{
    xSemaphoreTake(s_buf_free, portMAX_DELAY);
    uint16_t *b = s_buf[s_buf_idx];
    s_buf_idx ^= 1;
    return b;
}

// Queue `buf` (already filled, byte-swapped) for the window x..x+w-1, y..y+h-1.
static void push(int x, int y, int w, int h, uint16_t *buf)
{
    int x0 = x + DISP_OFFSET_X, x1 = x + w - 1 + DISP_OFFSET_X;
    int y0 = y + DISP_OFFSET_Y, y1 = y + h - 1 + DISP_OFFSET_Y;
    uint8_t caset[4] = { x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF };
    uint8_t raset[4] = { y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF };
    esp_lcd_panel_io_tx_param(s_io, 0x2A, caset, 4);
    esp_lcd_panel_io_tx_param(s_io, 0x2B, raset, 4);
    esp_lcd_panel_io_tx_color(s_io, 0x2C, buf, (size_t)w * h * 2);
}

static bool clip(int *x, int *y, int *w, int *h)
{
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > DISP_W) { *w = DISP_W - *x; }
    if (*y + *h > DISP_H) { *h = DISP_H - *y; }
    return *w > 0 && *h > 0;
}

void display_fill(int x, int y, int w, int h, uint16_t color)
{
    if (!clip(&x, &y, &w, &h)) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint16_t c = swap16(color);
    int rows_per_band = BAND_PIXELS / w;
    for (int row = 0; row < h; row += rows_per_band) {
        int rows = (h - row < rows_per_band) ? h - row : rows_per_band;
        uint16_t *b = acquire_buf();
        for (int i = 0; i < w * rows; i++) {
            b[i] = c;
        }
        push(x, y + row, w, rows, b);
    }
    xSemaphoreGive(s_lock);
}

void display_clear(uint16_t color)
{
    display_fill(0, 0, DISP_W, DISP_H, color);
}

int display_text_width(const char *str, int scale)
{
    return (int)strlen(str) * 8 * scale;
}

int display_text(int x, int y, const char *str, uint16_t fg, uint16_t bg, int scale)
{
    int len = (int)strlen(str);
    int w = len * 8 * scale;
    int h = 8 * scale;
    if (x + w > DISP_W) {
        len = (DISP_W - x) / (8 * scale);
        w = len * 8 * scale;
    }
    if (len <= 0 || x < 0 || y < 0 || y + h > DISP_H) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint16_t f = swap16(fg), b = swap16(bg);
    int rows_per_band = BAND_PIXELS / w;
    for (int row = 0; row < h; row += rows_per_band) {
        int rows = (h - row < rows_per_band) ? h - row : rows_per_band;
        uint16_t *buf = acquire_buf();
        for (int r = 0; r < rows; r++) {
            int gy = (row + r) / scale;
            uint16_t *line = buf + r * w;
            for (int ci = 0; ci < len; ci++) {
                uint8_t ch = (uint8_t)str[ci];
                uint8_t bits = font8x8_basic[ch < 128 ? ch : '?'][gy];
                for (int gx = 0; gx < 8; gx++) {
                    uint16_t px = (bits & (1 << gx)) ? f : b;
                    for (int s = 0; s < scale; s++) {
                        *line++ = px;
                    }
                }
            }
        }
        push(x, y + row, w, rows, buf);
    }
    xSemaphoreGive(s_lock);
    return w;
}

void display_text_centered(int y, const char *str, uint16_t fg, uint16_t bg, int scale)
{
    int w = display_text_width(str, scale);
    display_text(w >= DISP_W ? 0 : (DISP_W - w) / 2, y, str, fg, bg, scale);
}

void display_backlight(bool on)
{
    gpio_set_level(PIN_DISP_BL, on ? 1 : 0);
}

esp_err_t display_init(void)
{
    gpio_reset_pin(PIN_DISP_BL);
    gpio_set_direction(PIN_DISP_BL, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_DISP_BL, 0);

    s_lock = xSemaphoreCreateMutex();
    s_buf_free = xSemaphoreCreateCounting(2, 2);
    for (int i = 0; i < 2; i++) {
        s_buf[i] = heap_caps_malloc(BAND_PIXELS * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        ESP_RETURN_ON_FALSE(s_buf[i], ESP_ERR_NO_MEM, TAG, "band buffer");
    }

    spi_bus_config_t bus = {
        .sclk_io_num = PIN_SPI_SCK,
        .mosi_io_num = PIN_SPI_MOSI,
        .miso_io_num = PIN_SPI_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = BAND_PIXELS * 2 + 16,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI_HOST_ID, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = PIN_DISP_CS,
        .dc_gpio_num = PIN_DISP_DC,
        .spi_mode = 0,
        .pclk_hz = SPI_CLOCK_HZ,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_trans_done,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI_HOST_ID, &io_cfg, &s_io),
                        TAG, "panel io");

    for (size_t i = 0; i < sizeof(s_init) / sizeof(s_init[0]); i++) {
        esp_lcd_panel_io_tx_param(s_io, s_init[i].cmd, s_init[i].len ? s_init[i].data : NULL, s_init[i].len);
        if (s_init[i].delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(s_init[i].delay_ms));
        }
    }

    display_clear(COL_BLACK);
    display_backlight(true);
    return ESP_OK;
}
