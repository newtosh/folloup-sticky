idf_component_register(
    SRCS "sd_card.cpp" "sd_dma_bounce.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_gpio esp_driver_sdmmc fatfs sdmmc esp_timer
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)

# Route every sdmmc_read_sectors / sdmmc_write_sectors call (FATFS diskio, USB MSC) through
# sd_dma_bounce.cpp so non-DMA buffers use a static bounce buffer instead of a heap allocation.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=sdmmc_read_sectors"
                                                 "-Wl,--wrap=sdmmc_write_sectors")
# Keep the wrappers linked even though nothing references them by their own names.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,-u,__wrap_sdmmc_read_sectors"
                                                 "-Wl,-u,__wrap_sdmmc_write_sectors")
