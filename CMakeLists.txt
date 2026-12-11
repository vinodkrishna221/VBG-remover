cmake_minimum_required(VERSION 3.24)
project(sam3_bg_studio LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /utf-8 /Zi /D_CRT_SECURE_NO_WARNINGS /DWIN32_LEAN_AND_MEAN /DNOMINMAX)
    add_link_options(/DEBUG)
endif()

set(TP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party")

# Third-party directories verified by tools/bootstrap_deps.ps1
set(FFMPEG_INC "${TP_DIR}/ffmpeg/include")
set(FFMPEG_LIB "${TP_DIR}/ffmpeg/lib")
set(FFMPEG_BIN "${TP_DIR}/ffmpeg/bin")

set(SDL3_INC "${TP_DIR}/sdl3/include")
set(SDL3_LIB "${TP_DIR}/sdl3/lib/x64/SDL3.lib")
set(SDL3_DLL "${TP_DIR}/sdl3/lib/x64/SDL3.dll")

set(ORT_INC "${TP_DIR}/onnxruntime-dml/build/native/include")
set(ORT_LIB "${TP_DIR}/onnxruntime-dml/runtimes/win-x64/native/onnxruntime.lib")
set(ORT_BIN "${TP_DIR}/onnxruntime-dml/runtimes/win-x64/native")
set(DML_DLL "${TP_DIR}/directml/bin/x64-win/DirectML.dll")

# Vendored pure C11 helpers (cJSON, LZ4)
add_library(third_party_c STATIC
    "${TP_DIR}/cjson/cJSON.c"
    "${TP_DIR}/lz4/lz4.c"
)
target_include_directories(third_party_c PUBLIC
    "${TP_DIR}/cjson"
    "${TP_DIR}/lz4"
)
if(MSVC)
    target_compile_options(third_party_c PRIVATE /W0)
endif()

# Core static library shared by GUI and CLI
set(CORE_SOURCES
    src/core/s3_log.c
    src/core/s3_crash.c
    src/core/s3_mask_cache.c
    src/core/s3_project.c
    src/core/s3_tokenizer.c
    src/core/s3_video_dec.c
    src/core/s3_audio.c
    src/core/s3_gpu_comp.c
    src/core/s3_video_enc.c
    src/core/s3_sam3_ort.c
    src/core/s3_matting.c
    src/core/s3_engine.c
)

add_library(sam3bg_core STATIC ${CORE_SOURCES})
target_include_directories(sam3bg_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core"
)
target_include_directories(sam3bg_core SYSTEM PUBLIC
    "${FFMPEG_INC}"
    "${ORT_INC}"
)
target_link_libraries(sam3bg_core PUBLIC
    third_party_c
    "${FFMPEG_LIB}/avcodec.lib"
    "${FFMPEG_LIB}/avformat.lib"
    "${FFMPEG_LIB}/avfilter.lib"
    "${FFMPEG_LIB}/avutil.lib"
    "${FFMPEG_LIB}/swresample.lib"
    "${FFMPEG_LIB}/swscale.lib"
    "${ORT_LIB}"
    d3d11
    d3dcompiler
    dxgi
    dxguid
    dbghelp
    ole32
)

# Helper function to copy runtime DLLs next to an executable target
function(copy_runtime_dlls TARGET_NAME)
    file(GLOB FFMPEG_DLLS "${FFMPEG_BIN}/*.dll")
    add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SDL3_DLL}"
            "${ORT_BIN}/onnxruntime.dll"
            "${ORT_BIN}/onnxruntime_providers_shared.dll"
            "${DML_DLL}"
            ${FFMPEG_DLLS}
            "$<TARGET_FILE_DIR:${TARGET_NAME}>"
        COMMENT "Copying runtime DLLs for ${TARGET_NAME}"
    )
endfunction()

# Desktop Studio GUI executable (sole application target)
add_executable(sam3bg_studio WIN32
    src/gui/main_gui.c
    src/gui/d3d11_ctx.c
    src/gui/nk_sdl3_d3d11.c
    src/gui/ui_theme.c
    src/gui/ui_viewport.c
    src/gui/ui_panels.c
    src/gui/ui_export_modal.c
    src/gui/win_dialogs.c
)
target_include_directories(sam3bg_studio PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gui"
)
target_include_directories(sam3bg_studio SYSTEM PRIVATE
    "${SDL3_INC}"
    "${TP_DIR}/nuklear"
)
target_link_libraries(sam3bg_studio PRIVATE
    sam3bg_core
    "${SDL3_LIB}"
    d3d11
    dxgi
    d3dcompiler
    uuid
    shell32
    ole32
    comdlg32
    user32
)
copy_runtime_dlls(sam3bg_studio)

# Copy shaders alongside executables
add_custom_command(TARGET sam3bg_studio POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders"
        "$<TARGET_FILE_DIR:sam3bg_studio>/shaders"
)

# Unit tests
enable_testing()

add_executable(test_core tests/test_core.c)
target_link_libraries(test_core PRIVATE sam3bg_core)
copy_runtime_dlls(test_core)
add_test(NAME test_core COMMAND test_core)

add_executable(test_video tests/test_video.c)
target_link_libraries(test_video PRIVATE sam3bg_core)
copy_runtime_dlls(test_video)
add_custom_command(TARGET test_video POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders"
        "$<TARGET_FILE_DIR:test_video>/shaders"
)
add_test(NAME test_video COMMAND test_video)
