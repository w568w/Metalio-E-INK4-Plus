# ebook-emulator 构建（原生 SDL / Emscripten WASM）

# 本仓：tools/ebook/emulator → ../../../main
set(ESP_MAIN "${CMAKE_CURRENT_SOURCE_DIR}/../../../main" CACHE PATH "ESP32 main 源码根")

if(NOT EXISTS "${ESP_MAIN}/business/reader/book_session.cc")
    message(FATAL_ERROR "ESP_MAIN 无效: ${ESP_MAIN}")
endif()

set(EBOOK_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/esp_compat
    ${CMAKE_CURRENT_SOURCE_DIR}/src/font
    ${CMAKE_CURRENT_SOURCE_DIR}/src/emulator
    ${ESP_MAIN}
    ${ESP_MAIN}/business/reader
    ${ESP_MAIN}/ui/common/drawing/font
    ${ESP_MAIN}/boards/common
    ${CMAKE_CURRENT_SOURCE_DIR}
)

set(EBOOK_READER_SRC
    ${ESP_MAIN}/business/reader/book_session.cc
    ${ESP_MAIN}/business/reader/book_session_nav.cc
    ${ESP_MAIN}/business/reader/book_session_structure_cache.cc
    ${ESP_MAIN}/business/reader/book_disk_cache.cc
    ${ESP_MAIN}/business/reader/book_bookmarks.cc
    ${ESP_MAIN}/business/reader/ebook_document.cc
    ${ESP_MAIN}/business/reader/epub_document.cc
    ${ESP_MAIN}/business/reader/html_content.cc
    ${ESP_MAIN}/infra/image/image_geometry.cc
    ${ESP_MAIN}/infra/image/image_tone.cc
    ${ESP_MAIN}/infra/storage/file_write.cc
    ${ESP_MAIN}/infra/storage/storage_error.cc
    ${ESP_MAIN}/infra/storage/sd_file_commit.cc
    ${ESP_MAIN}/business/reader/text_encoding.cc
    ${ESP_MAIN}/business/reader/txt_chapter.cc
    ${ESP_MAIN}/business/reader/zip_reader.cc
)

set(EBOOK_FONT_SRC
    ${ESP_MAIN}/ui/common/drawing/font/epdfont.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/font/font_loader_emulator.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/font/fontpack_lvgl_emulator.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/font/epdfont_emulator.cc
)

set(EBOOK_EMULATOR_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/book_reader_emulator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/emulator/image_decode_emulator.cc
)

function(ebook_emulator_target target_name main_src)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(language_header "${CMAKE_CURRENT_BINARY_DIR}/generated/lang_literals.h")
    if(NOT TARGET ebook_language_literals)
        add_custom_command(OUTPUT "${language_header}"
            COMMAND "${Python3_EXECUTABLE}" "${ESP_MAIN}/../tools/assets/gen_lang.py"
                --source "${ESP_MAIN}/assets/lang_home.cc" --output "${language_header}"
            DEPENDS "${ESP_MAIN}/../tools/assets/gen_lang.py" "${ESP_MAIN}/assets/lang_home.cc"
            VERBATIM)
        add_custom_target(ebook_language_literals DEPENDS "${language_header}")
    endif()
    add_executable(${target_name}
        ${main_src}
        ${EBOOK_EMULATOR_SRC}
        ${EBOOK_FONT_SRC}
        ${EBOOK_READER_SRC}
    )
    target_include_directories(${target_name} PRIVATE ${EBOOK_INCLUDES})
    target_include_directories(${target_name} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
    add_dependencies(${target_name} ebook_language_literals)
    target_compile_definitions(${target_name} PRIVATE EBOOK_EMULATOR=1)
    target_link_libraries(${target_name} lvgl_linux lvgl m z pthread)
endfunction()

# 原生 SDL 模拟器（480×800）
ebook_emulator_target(ebook_sim src/main_ebook.c)

option(APP_UI_PREVIEW "Build headless app UI checks" OFF)
if(APP_UI_PREVIEW)
    set(TESTS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../tests")
    find_path(CJSON_HEADER_DIR NAMES cJSON.h PATH_SUFFIXES cjson REQUIRED)

    function(app_ui_preview_target target_name)
        add_executable(${target_name}
            ${ARGN}
            "${ESP_MAIN}/ui/apps/settings/settings_common.cc"
            "${ESP_MAIN}/ui/common/widgets/screen_options.cc"
            "${ESP_MAIN}/ui/common/drawing/font/font_awesome_30_1.c"
            "${ESP_MAIN}/ui/common/widgets/screen_text.cc"
            "${ESP_MAIN}/business/reader/text_encoding.cc"
            src/font/fontpack_lvgl_emulator.cc
            src/font/font_loader_emulator.c)
        target_compile_definitions(${target_name} PRIVATE EBOOK_EMULATOR=1)
        target_compile_options(${target_name} PRIVATE -UNDEBUG)
        target_include_directories(${target_name} PRIVATE
            "${TESTS_DIR}/ui_preview"
            "${TESTS_DIR}/ui_preview/stubs"
            ${EBOOK_INCLUDES}
            "${ESP_MAIN}"
            "${ESP_MAIN}/ui/common/drawing"
            "${ESP_MAIN}/ui/common/drawing/adapter"
            "${ESP_MAIN}/ui/common/drawing/font"
            "${ESP_MAIN}/ui/common/runtime"
            "${ESP_MAIN}/ui/common/widgets")
        target_link_libraries(${target_name} PRIVATE lvgl m)
    endfunction()

    set(WEB_NOVEL "${ESP_MAIN}/ui/apps/web_novel")
    app_ui_preview_target(web_novel_preview
        "${TESTS_DIR}/web_novel/ui_preview.cc"
        "${TESTS_DIR}/web_novel/lang_stubs.cc"
        "${WEB_NOVEL}/web_novel_ui.cc"
        "${ESP_MAIN}/ui/common/widgets/ui_qrcode.cc")
    target_include_directories(web_novel_preview PRIVATE "${WEB_NOVEL}" "${CJSON_HEADER_DIR}")

    set(LINUX_APP "${ESP_MAIN}/ui/apps/linux")
    app_ui_preview_target(linux_preview
        "${TESTS_DIR}/linux/ui_preview.cc"
        "${LINUX_APP}/linux_ui.cc"
        "${LINUX_APP}/linux_console.cc"
        "${ESP_MAIN}/ui/common/widgets/screen_keyboard.cc")
    target_include_directories(linux_preview PRIVATE "${LINUX_APP}")
endif()
