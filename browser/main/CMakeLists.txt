# browser/main/CMakeLists.txt
idf_component_register(
    SRCS "main.c" "lcd.c" "net.c" "html.c" "url.c" "image.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_netif esp_event esp_http_client mbedtls app_update
             esp_partition driver esp_timer esp_rom heap)
             esp_http_server
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format-truncation -Wno-stringop-truncation)
