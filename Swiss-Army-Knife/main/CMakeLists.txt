idf_component_register(
    SRCS
        "app_main.c"
        "board.c"
        "display.c"
        "keymap.c"
        "ui.c"
        "settings.c"
        "usb_personality.c"
        "mode_wifi.c"
        "mode_ble.c"
        "mode_hid.c"
        "mode_sniffer.c"
        "msc_drive.c"
        "router.c"
    INCLUDE_DIRS "."
    EMBED_FILES "drive.img"
    REQUIRES
        esp_driver_gpio esp_driver_i2c esp_driver_ledc esp_driver_spi esp_lcd
        esp_wifi esp_event nvs_flash bt esp_timer esp_app_format espcoredump esp_netif lwip
)
