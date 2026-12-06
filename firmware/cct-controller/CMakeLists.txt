# CCT LED controller (Hub / Node) — ESP32-C6, ESP-IDF v6.1.1
# Описание поведения: ../../docs/BEHAVIOR.md, документация — docs/*.md.
#
# Версия прошивки задаётся в sdkconfig.defaults.<role> (CONFIG_APP_PROJECT_VER)
# и обязана содержать суффикс роли: "-hub" / "-node".
# Значение попадает в esp_app_desc_t и проверяется при приёме OTA.

cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(cct-controller)

# Помимо cct-controller.bin (его грузит OTA и esptool) в каталоге сборки
# появляется образ с ролевым именем — hub.bin или node.bin. Имя выбирается
# по CONFIG_CCT_ROLE_*, поэтому один и тот же CMakeLists годится для обеих ролей.
if(CONFIG_CCT_ROLE_NODE)
    set(CCT_ROLE_IMAGE "node.bin")
else()
    set(CCT_ROLE_IMAGE "hub.bin")
endif()

if(TARGET gen_project_binary)
    add_custom_command(TARGET gen_project_binary POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin"
                "${CMAKE_BINARY_DIR}/${CCT_ROLE_IMAGE}"
        VERBATIM
        COMMENT "Copying app image to ${CCT_ROLE_IMAGE}")
endif()
