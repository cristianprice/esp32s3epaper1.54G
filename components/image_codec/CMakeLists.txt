# Image pipeline: JPEG (espressif/esp_new_jpeg), PNG (espressif/libpng, PSRAM allocations),
# BMP (own code); scaling, rotation, dithering to the 4-colour palette (e-paper) or RGB565
# output (LCD); PNG encoder.
idf_component_register(SRCS "image_codec.c"
                       INCLUDE_DIRS "include"
                       LDFRAGMENTS "linker.lf"
                       REQUIRES board
                       PRIV_REQUIRES epd_1in54g esp_timer heap log espressif__esp_new_jpeg espressif__libpng)

# esp_new_jpeg's internal-RAM-first allocators -> PSRAM-first versions in image_codec.c
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=jpeg_calloc_inner" "-Wl,--wrap=jpeg_calloc_align_inner"
    "-Wl,-u,__wrap_jpeg_calloc_inner" "-Wl,-u,__wrap_jpeg_calloc_align_inner")
