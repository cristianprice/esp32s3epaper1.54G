# The web app (web/) is bundled and gzipped into web_assets.c by tools/build_web.py, which
# PlatformIO runs before every build. With plain ESP-IDF it runs here once if the file is
# missing; rerun it by hand after editing web/.
set(web_assets "${CMAKE_CURRENT_LIST_DIR}/web_assets.c")
if(NOT EXISTS "${web_assets}")
    idf_build_get_property(python PYTHON)
    execute_process(COMMAND "${python}" "${CMAKE_CURRENT_LIST_DIR}/../../tools/build_web.py")
endif()

idf_component_register(SRCS "web_ui.c" "web_assets.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES http_server)
