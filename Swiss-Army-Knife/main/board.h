// LilyGo T-LoRa Pager board support: pins, power rails, keyboard, rotary encoder.
// Pin map taken from espressif/arduino-esp32 variants/lilygo_tlora_pager/pins_arduino.h
// and Xinyuan-LilyGO/LilyGoLib (LilyGo_LoRa_Pager.cpp).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_err.h"

// --- Shared SPI bus (display, LoRa, SD, NFC) ---
#define PIN_SPI_SCK   35
#define PIN_SPI_MOSI  34
#define PIN_SPI_MISO  33
#define PIN_DISP_CS   38
#define PIN_DISP_DC   37
#define PIN_DISP_BL   42  // AW9364 pulse-dimming LED driver; HIGH = full brightness
#define PIN_LORA_CS   36
#define PIN_NFC_CS    39
#define PIN_SD_CS     21

// --- I2C (XL9555, TCA8418, PMIC, gauge, ...) ---
#define PIN_I2C_SDA   3
#define PIN_I2C_SCL   2
#define I2C_ADDR_XL9555  0x20
#define I2C_ADDR_TCA8418 0x34
#define I2C_ADDR_BQ25896 0x6B   // battery charger / power path

// --- Keyboard ---
#define PIN_KB_INT       6
#define PIN_KB_BACKLIGHT 46

// --- Rotary encoder ---
#define PIN_ROT_A   40
#define PIN_ROT_B   41
#define PIN_ROT_BTN 7   // active low, board pull-up

// --- XL9555 expander pins ---
#define XL_DRV_EN    0
#define XL_AMP_EN    1
#define XL_KB_RST    2
#define XL_LORA_EN   3
#define XL_GPS_EN    4
#define XL_NFC_EN    5
#define XL_GPS_RST   7
#define XL_KB_EN     8
#define XL_GPIO_EN   9
#define XL_SD_DET    10
#define XL_SD_PULLEN 11
#define XL_SD_EN     12

// --- Keyboard matrix (4 rows x 10 cols). Key index = row * 10 + col. ---
#define KB_ROWS 4
#define KB_COLS 10
#define KEY_ENTER     19
#define KEY_ALT       20   // bottom-left "alt" key
#define KEY_CAPS      28   // shift ("aA") key
#define KEY_BACKSPACE 29
#define KEY_SPACE     30   // also the symbol-layer key when held

typedef enum {
    INPUT_ROT_CW,       // dial turned clockwise (one detent)
    INPUT_ROT_CCW,      // dial turned counter-clockwise
    INPUT_BTN_CLICK,    // dial pressed and released quickly
    INPUT_BTN_LONG,     // dial held >= BOARD_LONG_PRESS_MS (fires while still held)
    INPUT_KEY,          // keyboard matrix key changed state
} input_type_t;

typedef struct {
    input_type_t type;
    uint8_t key;        // INPUT_KEY: matrix index 0..39
    bool pressed;       // INPUT_KEY: true = down, false = up
} input_event_t;

#define BOARD_LONG_PRESS_MS 1200

esp_err_t board_init(void);

// Blocks up to `ticks` for the next input event.
bool board_input_get(input_event_t *ev, TickType_t ticks);
void board_input_flush(void);

// True while the dial button is physically held down.
bool board_dial_held(void);

void board_kb_backlight(uint8_t percent);

// Power (BQ25896 charger). The PWR button can only turn the pager on; turning it off is
// done by opening the charger's battery switch ("ship mode", ~26 uA). That only works on
// battery: with USB power present the system stays powered.
bool board_usb_power_present(void);
// Cuts the battery. Returns only if the pager is still powered (USB connected).
void board_power_off(void);
