# Audio service (PLAN section 9). audio_stub.c replaces audio_svc.c on boards without audio
# (BOARD_HAS_AUDIO 0): each file compiles to nothing on the other boards. port_posix.c is for the host tests in test/host/audio_svc
# and is not built here.
idf_component_register(
    SRCS "au_ring.c" "au_wav.c" "au_dsp.c" "au_mp3.c" "au_src.c" "port_idf.c" "audio_svc.c" "audio_stub.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    PRIV_REQUIRES board sd_service nvs_flash esp_driver_i2s esp_timer heap freertos
                  espressif__esp_codec_dev chmorgan__esp-libhelix-mp3)

# libhelix allocates its decoder state (~28 KB, some blocks < 4 KB) with plain malloc():
# route it to au_malloc()/au_free() (PSRAM first) so none of it lands in internal RAM.
# Only buffers.c calls malloc/free in libhelix.
idf_component_get_property(helix_lib chmorgan__esp-libhelix-mp3 COMPONENT_LIB)
target_compile_definitions(${helix_lib} PRIVATE malloc=au_malloc free=au_free)
target_link_libraries(${helix_lib} PRIVATE ${COMPONENT_LIB})
