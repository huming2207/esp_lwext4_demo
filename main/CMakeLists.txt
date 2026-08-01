idf_component_register(
    SRCS
        "demo_main.cpp"
        "demo_storage.cpp"
        "demo_tests.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        esp_driver_sdmmc
        esp_lwext4
        esp_mm
        esp_timer
        sdmmc
)
