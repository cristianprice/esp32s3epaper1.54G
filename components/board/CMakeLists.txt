# Board support shared by all profiles. board.h itself lives in boards/<name>/ and is put on
# the include path by the top-level CMakeLists.txt (SIMSTATION_BOARD).
idf_component_register(SRCS "board.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_driver_gpio esp_driver_i2c
                       PRIV_REQUIRES esp_adc esp_timer)
