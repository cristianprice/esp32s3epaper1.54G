# Frame buffer drawing (gfx.c) and the Waveshare bitmap fonts. epd_1in54g is required for
# its 2-bit buffer helpers, used only when the profile has an e-paper display.
idf_component_register(SRCS "gfx.c"
                            "fonts/font8.c" "fonts/font12.c" "fonts/font16.c"
                            "fonts/font20.c" "fonts/font24.c"
                       INCLUDE_DIRS "include" "fonts"
                       REQUIRES board epd_1in54g)
