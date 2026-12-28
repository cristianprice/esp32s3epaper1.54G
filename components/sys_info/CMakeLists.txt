# Battery / power-source cache and periodic heap log (sys_info task).
idf_component_register(SRCS "sys_info.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES board esp_driver_usb_serial_jtag esp_timer)
