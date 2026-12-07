// M5Stack AtomS3 Lite: one WS2812 RGB LED (GPIO35) and one button (GPIO41, active low).
// Pins from espressif/arduino-esp32 variants/m5stack_atoms3 and M5Stack docs.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "esp_err.h"

#define PIN_RGB_LED 35
#define PIN_BUTTON  41

#define BUTTON_LONG_PRESS_MS 2000

typedef enum {
    BTN_NONE,
    BTN_CLICK,
    BTN_LONG,     // fires once while still held
} button_event_t;

esp_err_t board_init(void);

// LED: on_ms > 0 and off_ms > 0 blinks; off_ms == 0 is solid; on_ms == 0 is off.
void led_set(uint8_t r, uint8_t g, uint8_t b, uint16_t on_ms, uint16_t off_ms);
// Brief flash of another colour, then the current pattern resumes.
void led_flash(uint8_t r, uint8_t g, uint8_t b, uint16_t ms);

button_event_t button_get(TickType_t ticks);
