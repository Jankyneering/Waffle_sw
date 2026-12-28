# This file was automatically generated for projects
# without default 'CMakeLists.txt' file.

FILE(GLOB_RECURSE app_sources ${CMAKE_SOURCE_DIR}/src/*.*)

idf_component_register(SRCS ${app_sources}
    REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_spi esp_driver_usb_serial_jtag esp_event esp_http_client esp_netif esp_system esp_timer esp_wifi freertos log mbedtls nvs_flash spiffs)
spiffs_create_partition_image(storage ../data FLASH_IN_PROJECT)