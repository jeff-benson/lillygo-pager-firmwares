idf_component_register(
    SRCS
        "app_main.c"
        "board.c"
        "settings.c"
        "usb_personality.c"
        "mode_ble.c"
        "mode_wifi.c"
        "portal.c"
        "mode_sniffer.c"
        "mode_hunter.c"
        "usb_netif.c"
        "msc_drive.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "hunter.html"
    EMBED_FILES "drive.img"
    REQUIRES
        esp_driver_gpio esp_wifi esp_event esp_netif esp_http_server nvs_flash bt esp_timer lwip
)
