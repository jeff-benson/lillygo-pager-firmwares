#include "board.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

static const char *TAG = "board";

static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_xl9555;
static i2c_master_dev_handle_t s_tca8418;
static i2c_master_dev_handle_t s_bq25896;
static QueueHandle_t s_input_q;
static bool s_kb_ok;

// ---------------------------------------------------------------------------
// I2C helpers
// ---------------------------------------------------------------------------
static esp_err_t reg_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(dev, buf, sizeof(buf), 50);
}

static esp_err_t reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(dev, &reg, 1, val, 1, 50);
}

// ---------------------------------------------------------------------------
// XL9555 IO expander: powers the keyboard and the SPI-bus peripherals.
// ---------------------------------------------------------------------------
#define XL_REG_OUT0 0x02
#define XL_REG_OUT1 0x03
#define XL_REG_CFG0 0x06
#define XL_REG_CFG1 0x07
#define XL_BIT(n) ((uint8_t)(1u << (n)))

static esp_err_t xl9555_init(void)
{
    // Outputs on port 0: everything except bit 6 (unused). Port 1: KB_EN, GPIO_EN, SD_EN.
    // Keyboard on, and every chip that shares the SPI bus with the display powered
    // (so it holds its CS line properly). GPS, audio amp, haptics, header power stay off.
    const uint8_t out0 = XL_BIT(XL_KB_RST) | XL_BIT(XL_LORA_EN) | XL_BIT(XL_NFC_EN) | XL_BIT(XL_GPS_RST);
    const uint8_t out1 = XL_BIT(XL_KB_EN - 8) | XL_BIT(XL_SD_EN - 8);
    const uint8_t cfg0 = XL_BIT(6);   // 1 = input
    const uint8_t cfg1 = (uint8_t)~(XL_BIT(XL_KB_EN - 8) | XL_BIT(XL_GPIO_EN - 8) | XL_BIT(XL_SD_EN - 8));

    ESP_RETURN_ON_ERROR(reg_write(s_xl9555, XL_REG_OUT0, out0), TAG, "xl9555 out0");
    ESP_RETURN_ON_ERROR(reg_write(s_xl9555, XL_REG_OUT1, out1), TAG, "xl9555 out1");
    ESP_RETURN_ON_ERROR(reg_write(s_xl9555, XL_REG_CFG0, cfg0), TAG, "xl9555 cfg0");
    ESP_RETURN_ON_ERROR(reg_write(s_xl9555, XL_REG_CFG1, cfg1), TAG, "xl9555 cfg1");
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// TCA8418 keyboard matrix controller
// ---------------------------------------------------------------------------
#define TCA_REG_CFG        0x01
#define TCA_REG_INT_STAT   0x02
#define TCA_REG_KEY_LCK_EC 0x03
#define TCA_REG_KEY_EVENT  0x04
#define TCA_REG_KP_GPIO1   0x1D
#define TCA_REG_KP_GPIO2   0x1E
#define TCA_REG_KP_GPIO3   0x1F

static esp_err_t tca8418_init(void)
{
    // Rows 0-3, columns 0-9 into the key-scan matrix.
    ESP_RETURN_ON_ERROR(reg_write(s_tca8418, TCA_REG_KP_GPIO1, 0x0F), TAG, "kp_gpio1");
    ESP_RETURN_ON_ERROR(reg_write(s_tca8418, TCA_REG_KP_GPIO2, 0xFF), TAG, "kp_gpio2");
    ESP_RETURN_ON_ERROR(reg_write(s_tca8418, TCA_REG_KP_GPIO3, 0x03), TAG, "kp_gpio3");
    ESP_RETURN_ON_ERROR(reg_write(s_tca8418, TCA_REG_CFG, 0x01), TAG, "cfg");   // KE_IEN
    // Drain the FIFO and clear interrupt flags.
    uint8_t v;
    for (int i = 0; i < 16; i++) {
        if (reg_read(s_tca8418, TCA_REG_KEY_EVENT, &v) != ESP_OK || v == 0) {
            break;
        }
    }
    return reg_write(s_tca8418, TCA_REG_INT_STAT, 0x0F);
}

static void tca8418_poll(void)
{
    uint8_t count = 0;
    if (reg_read(s_tca8418, TCA_REG_KEY_LCK_EC, &count) != ESP_OK) {
        return;
    }
    count &= 0x0F;
    for (int i = 0; i < count; i++) {
        uint8_t ev = 0;
        if (reg_read(s_tca8418, TCA_REG_KEY_EVENT, &ev) != ESP_OK || ev == 0) {
            break;
        }
        uint8_t code = ev & 0x7F;
        if (code == 0 || code > KB_ROWS * KB_COLS) {
            continue;   // GPI events / out-of-matrix
        }
        input_event_t e = { .type = INPUT_KEY, .key = code - 1, .pressed = (ev & 0x80) != 0 };
        xQueueSend(s_input_q, &e, 0);
    }
    if (count) {
        reg_write(s_tca8418, TCA_REG_INT_STAT, 0x0F);
    }
}

// ---------------------------------------------------------------------------
// Rotary encoder: full-step state machine (Ben Buxton's algorithm), driven by
// GPIO edge interrupts so no detent is ever missed.
// ---------------------------------------------------------------------------
#define R_START     0x0
#define R_CW_FINAL  0x1
#define R_CW_BEGIN  0x2
#define R_CW_NEXT   0x3
#define R_CCW_BEGIN 0x4
#define R_CCW_FINAL 0x5
#define R_CCW_NEXT  0x6
#define DIR_CW      0x10
#define DIR_CCW     0x20

static const uint8_t s_rot_table[7][4] = {
    { R_START,    R_CW_BEGIN,  R_CCW_BEGIN, R_START },
    { R_CW_NEXT,  R_START,     R_CW_FINAL,  R_START | DIR_CW },
    { R_CW_NEXT,  R_CW_BEGIN,  R_START,     R_START },
    { R_CW_NEXT,  R_CW_BEGIN,  R_CW_FINAL,  R_START },
    { R_CCW_NEXT, R_START,     R_CCW_BEGIN, R_START },
    { R_CCW_NEXT, R_CCW_FINAL, R_START,     R_START | DIR_CCW },
    { R_CCW_NEXT, R_CCW_FINAL, R_CCW_BEGIN, R_START },
};
static volatile uint8_t s_rot_state = R_START;

static void IRAM_ATTR rotary_isr(void *arg)
{
    uint8_t pins = (uint8_t)((gpio_get_level(PIN_ROT_B) << 1) | gpio_get_level(PIN_ROT_A));
    s_rot_state = s_rot_table[s_rot_state & 0x0F][pins];
    uint8_t dir = s_rot_state & 0x30;
    if (dir) {
        input_event_t e = { .type = (dir == DIR_CW) ? INPUT_ROT_CW : INPUT_ROT_CCW };
        BaseType_t woken = pdFALSE;
        xQueueSendFromISR(s_input_q, &e, &woken);
        if (woken) {
            portYIELD_FROM_ISR();
        }
    }
}

// ---------------------------------------------------------------------------
// Input task: dial button debounce/long-press and keyboard polling.
// ---------------------------------------------------------------------------
bool board_dial_held(void)
{
    return gpio_get_level(PIN_ROT_BTN) == 0;
}

static void input_task(void *arg)
{
    bool last = false;
    int stable_ms = 0;
    bool debounced = false;
    int64_t pressed_at = 0;
    bool long_sent = false;

    while (true) {
        // Dial button
        bool now = board_dial_held();
        if (now != last) {
            last = now;
            stable_ms = 0;
        } else if (stable_ms < 30) {
            stable_ms += 10;
            if (stable_ms >= 30 && debounced != now) {
                debounced = now;
                if (debounced) {
                    pressed_at = esp_timer_get_time();
                    long_sent = false;
                } else if (!long_sent) {
                    input_event_t e = { .type = INPUT_BTN_CLICK };
                    xQueueSend(s_input_q, &e, 0);
                }
            }
        }
        if (debounced && !long_sent &&
            esp_timer_get_time() - pressed_at >= (int64_t)BOARD_LONG_PRESS_MS * 1000) {
            long_sent = true;
            input_event_t e = { .type = INPUT_BTN_LONG };
            xQueueSend(s_input_q, &e, 0);
        }

        // Keyboard
        if (s_kb_ok) {
            tca8418_poll();
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

bool board_input_get(input_event_t *ev, TickType_t ticks)
{
    return xQueueReceive(s_input_q, ev, ticks) == pdTRUE;
}

void board_input_flush(void)
{
    xQueueReset(s_input_q);
}

void board_kb_backlight(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (255u * percent) / 100u);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

// ---------------------------------------------------------------------------
esp_err_t board_init(void)
{
    s_input_q = xQueueCreate(32, sizeof(input_event_t));
    ESP_RETURN_ON_FALSE(s_input_q, ESP_ERR_NO_MEM, TAG, "queue");

    // Park every other chip-select on the shared SPI bus high before anything talks on it.
    const int cs_pins[] = { PIN_LORA_CS, PIN_NFC_CS, PIN_SD_CS };
    for (size_t i = 0; i < sizeof(cs_pins) / sizeof(cs_pins[0]); i++) {
        gpio_set_direction(cs_pins[i], GPIO_MODE_OUTPUT);
        gpio_set_level(cs_pins[i], 1);
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c_bus), TAG, "i2c bus");

    i2c_device_config_t dev = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .scl_speed_hz = 400000 };
    dev.device_address = I2C_ADDR_XL9555;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev, &s_xl9555), TAG, "xl9555 dev");
    dev.device_address = I2C_ADDR_TCA8418;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev, &s_tca8418), TAG, "tca8418 dev");
    dev.device_address = I2C_ADDR_BQ25896;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev, &s_bq25896), TAG, "bq25896 dev");

    if (xl9555_init() != ESP_OK) {
        ESP_LOGE(TAG, "XL9555 expander not responding; keyboard will be unavailable");
    }
    vTaskDelay(pdMS_TO_TICKS(30));   // let the keyboard controller come out of reset
    s_kb_ok = (tca8418_init() == ESP_OK);
    if (!s_kb_ok) {
        ESP_LOGE(TAG, "TCA8418 keyboard not responding");
    }

    // Keyboard backlight (GPIO46, PWM).
    ledc_timer_config_t t = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&t);
    ledc_channel_config_t ch = {
        .gpio_num = PIN_KB_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
    };
    ledc_channel_config(&ch);

    // Rotary encoder + dial button (board has external pull-ups; internal ones are harmless).
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_ROT_A) | (1ULL << PIN_ROT_B),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "rotary gpio");
    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << PIN_ROT_BTN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&btn), TAG, "button gpio");
    esp_err_t err = gpio_install_isr_service(0);
    ESP_RETURN_ON_FALSE(err == ESP_OK || err == ESP_ERR_INVALID_STATE, err, TAG, "isr service");
    gpio_isr_handler_add(PIN_ROT_A, rotary_isr, NULL);
    gpio_isr_handler_add(PIN_ROT_B, rotary_isr, NULL);

    xTaskCreate(input_task, "input", 3072, NULL, 5, NULL);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Power off
// ---------------------------------------------------------------------------
bool board_usb_power_present(void)
{
    uint8_t v = 0;
    if (reg_read(s_bq25896, 0x0B, &v) != ESP_OK) {   // REG0B: VBUS_STAT[7:5], PG_STAT[2]
        return false;
    }
    return (v & 0x04) || (v & 0xE0);
}

void board_power_off(void)
{
    uint8_t v = 0;
    if (reg_read(s_bq25896, 0x09, &v) != ESP_OK) {
        ESP_LOGE(TAG, "charger not responding");
        return;
    }
    v &= ~(1 << 3);   // BATFET_DLY = 0: switch off immediately
    v |= (1 << 5);    // BATFET_DIS = 1: open the battery switch
    reg_write(s_bq25896, 0x09, v);
    vTaskDelay(pdMS_TO_TICKS(1500));   // on battery we never get past this
}
