# main 组件的构建文件
idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash esp_wifi esp_event esp_netif
              esp_http_client lwip json driver mbedtls
              mqtt esp_partition esp_timer
)