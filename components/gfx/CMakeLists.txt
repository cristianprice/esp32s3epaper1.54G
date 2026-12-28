idf_component_register(SRCS "gfx.c"
                            "fonts/font8.c" "fonts/font12.c" "fonts/font16.c"
                            "fonts/font20.c" "fonts/font24.c"
                       INCLUDE_DIRS "include" "fonts"
                       REQUIRES board epd_1in54g)
