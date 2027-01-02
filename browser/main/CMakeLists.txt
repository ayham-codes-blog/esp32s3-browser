# browser/main/CMakeLists.txt
idf_component_register(
    SRCS "main.c" "lcd.c" "net.c" "html.c" "url.c" "image.c" "storage.c" "loader.c"
         "download.c" "audio.c" "youtube.c" "imgsearch.c" "search.c" "js.c" "hub.c" "chan.c" "spectrum.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        esp_wifi
        esp_netif
        esp_event
        esp_http_client
        esp_http_server
        mbedtls
        driver
        esp_driver_i2s
        json
        duktape
        esp_timer
        esp_lcd
        esp_psram
        esp_rom
        app_update
        esp_partition
        spi_flash
        fatfs
        sdmmc
        vfs
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format-truncation -Wno-stringop-truncation -Wno-restrict)

