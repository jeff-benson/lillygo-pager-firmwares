// Wi-Fi setup hotspot ("captive portal").
// Opens an open access point named AtomS3-Setup-XXXX. Joining it from a phone pops up a
// page listing nearby networks; submitting the form hands the SSID/password to the app.
#pragma once

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "esp_err.h"

// Wi-Fi must already be initialised and started. Switches to AP+STA.
esp_err_t portal_start(void);
void portal_stop(void);
bool portal_running(void);

// Waits up to `ticks` for the user to submit the form.
bool portal_get_submission(char ssid[33], char pass[65], TickType_t ticks);

// One-line message shown at the top of the setup page (e.g. the last result).
void portal_set_status(const char *msg);

// Name of the setup hotspot (valid after portal_start).
const char *portal_ap_name(void);
