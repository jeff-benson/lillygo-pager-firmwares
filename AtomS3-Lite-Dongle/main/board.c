#include "board.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "led_strip.h"

static const char *TAG = "board";

static led_strip_handle_t s_strip;
static QueueHandle_t s_btn_q;

typedef struct {
    uint8_t r, g, b;
    uint16_t on_ms, off_ms;
} led_pattern_t;

static volatile led_pattern_t s_pattern;
static volatile led_pattern_t s_flash;
static volatile uint32_t s_flash_ms;
static TaskHandle_t s_led_task;

static void led_write(uint8_t r, uint8_t g, uint8_t b)
{
    led_strip_set_pixel(s_strip, 0, r, g, b);
    led_strip_refresh(s_strip);
}

static void led_task(void *arg)
{
    bool on = false;
    while (true) {
        if (s_flash_ms) {
            uint32_t ms = s_flash_ms;
            s_flash_ms = 0;
            led_write(s_flash.r, s_flash.g, s_flash.b);
            vTaskDelay(pdMS_TO_TICKS(ms));
            on = false;
        }
        led_pattern_t p = s_pattern;
        if (p.on_ms == 0) {
            led_write(0, 0, 0);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (p.off_ms == 0) {
            led_write(p.r, p.g, p.b);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        on = !on;
        if (on) {
            led_write(p.r, p.g, p.b);
        } else {
            led_write(0, 0, 0);
        }
        // Wake early if the pattern changes.
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(on ? p.on_ms : p.off_ms));
    }
}

void led_set(uint8_t r, uint8_t g, uint8_t b, uint16_t on_ms, uint16_t off_ms)
{
    s_pattern = (led_pattern_t){ r, g, b, on_ms, off_ms };
    if (s_led_task) {
        xTaskNotifyGive(s_led_task);
    }
}

void led_flash(uint8_t r, uint8_t g, uint8_t b, uint16_t ms)
{
    s_flash = (led_pattern_t){ r, g, b, ms, 0 };
    s_flash_ms = ms;
    if (s_led_task) {
        xTaskNotifyGive(s_led_task);
    }
}

static void button_task(void *arg)
{
    bool raw_last = false, stable = false, long_sent = false;
    int stable_ms = 0;
    int64_t pressed_at = 0;
    while (true) {
        bool raw = gpio_get_level(PIN_BUTTON) == 0;
        if (raw != raw_last) {
            raw_last = raw;
            stable_ms = 0;
        } else if (stable_ms < 30) {
            stable_ms += 10;
            if (stable_ms >= 30 && stable != raw) {
                stable = raw;
                if (stable) {
                    pressed_at = esp_timer_get_time();
                    long_sent = false;
                } else if (!long_sent) {
                    button_event_t e = BTN_CLICK;
                    xQueueSend(s_btn_q, &e, 0);
                }
            }
        }
        if (stable && !long_sent && esp_timer_get_time() - pressed_at >= BUTTON_LONG_PRESS_MS * 1000LL) {
            long_sent = true;
            button_event_t e = BTN_LONG;
            xQueueSend(s_btn_q, &e, 0);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

button_event_t button_get(TickType_t ticks)
{
    button_event_t e;
    return xQueueReceive(s_btn_q, &e, ticks) == pdTRUE ? e : BTN_NONE;
}

esp_err_t board_init(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = PIN_RGB_LED,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .resolution_hz = 10 * 1000 * 1000,
    };
    ESP_RETURN_ON_ERROR(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip), TAG, "led strip");
    led_strip_clear(s_strip);

    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << PIN_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&btn), TAG, "button");

    s_btn_q = xQueueCreate(8, sizeof(button_event_t));
    xTaskCreate(led_task, "led", 2560, NULL, 3, &s_led_task);
    xTaskCreate(button_task, "button", 2560, NULL, 5, NULL);
    return ESP_OK;
}
