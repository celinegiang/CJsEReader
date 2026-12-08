idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_driver_spi esp_driver_gpio esp_wifi esp_http_server
                                     esp_event esp_netif nvs_flash
                       EMBED_TXTFILES "index.html")
