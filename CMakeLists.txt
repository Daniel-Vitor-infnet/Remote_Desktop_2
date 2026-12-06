cmake_minimum_required(VERSION 3.15)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)

project(RemoteNoob VERSION 0.1.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    add_compile_options(/MT)
endif()

include(FetchContent)

# 1. Biblioteca JSON (Baixamos uma única vez)
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
)
FetchContent_MakeAvailable(nlohmann_json)

# 2. IXWebSocket
set(USE_TLS OFF CACHE BOOL "" FORCE)
set(USE_ZLIB OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    ixwebsocket
    GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
    GIT_TAG v11.4.4
)
FetchContent_MakeAvailable(ixwebsocket)

# 3. WebRTC C++ (libdatachannel)
set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
set(NO_MEDIA OFF CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(PLOG_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_JSON ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG v0.21.2
)
FetchContent_MakeAvailable(libdatachannel)

# --- 4. FFMPEG (NOVO) ---
# Define o diretório base do FFmpeg (Ajuste este caminho para onde você extraiu o FFmpeg Dev)
# Se você usa o vcpkg, isso geralmente é resolvido automaticamente, mas definimos o HINT para garantir.
set(FFMPEG_ROOT "C:/ffmpeg" CACHE PATH "Caminho para a pasta raiz do FFmpeg (com /include e /lib)")

find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS ${FFMPEG_ROOT}/include ENV FFMPEG_ROOT)
find_library(AVCODEC_LIBRARY NAMES avcodec HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT)
find_library(AVUTIL_LIBRARY NAMES avutil HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT)
find_library(SWSCALE_LIBRARY NAMES swscale HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT)

include_directories(src/core ${FFMPEG_INCLUDE_DIR})

# --- EXECUTÁVEL: HOST ---
add_executable(remote_noob src/client/main.cpp src/core/network/webrtc_pipeline.cpp)
target_link_libraries(remote_noob PRIVATE 
    nlohmann_json::nlohmann_json 
    ixwebsocket 
    datachannel-static
    ws2_32 crypt32 d3d11 dxgi mfplat mfuuid wmcodecdspuuid ole32 winmm evr user32 gdi32
    ${AVCODEC_LIBRARY} ${AVUTIL_LIBRARY} ${SWSCALE_LIBRARY}
)

add_custom_command(TARGET remote_noob POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/config.json"
    $<TARGET_FILE_DIR:remote_noob>
)

# --- EXECUTÁVEL: ADMIN ---
add_executable(remote_noob_admin src/admin/ui_main.cpp src/core/network/webrtc_pipeline.cpp)
target_link_libraries(remote_noob_admin PRIVATE 
    nlohmann_json::nlohmann_json 
    ixwebsocket 
    datachannel-static
    ws2_32 crypt32 d3d11 dxgi mfplat mfuuid wmcodecdspuuid ole32 winmm evr user32
    ${AVCODEC_LIBRARY} ${AVUTIL_LIBRARY} ${SWSCALE_LIBRARY}
)

# --- EXECUTÁVEL: ATUALIZADOR ---
add_executable(remote_noob_update src/client/update_main.cpp)
if(MSVC)
    target_compile_options(remote_noob_update PRIVATE /MT)
endif()