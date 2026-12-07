cmake_minimum_required(VERSION 3.15)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)

project(RemoteNoob VERSION 0.3.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(REMOTE_NOOB_STATIC_STANDALONE "Linkar FFmpeg, OpenSSL e CRT 100% estaticamente (.exe unico)" ON)

if(MSVC)
    add_compile_options(/EHsc)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDebug")
    else()
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
endif()

if(REMOTE_NOOB_STATIC_STANDALONE)
    set(OPENSSL_USE_STATIC_LIBS ON CACHE BOOL "" FORCE)
    set(OPENSSL_MSVC_STATIC_RT ON CACHE BOOL "" FORCE)
    set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "" FORCE)
endif()

include(FetchContent)

# 1. Biblioteca JSON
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

# 3. WebRTC C++ (libdatachannel com SRTP/Media habilitado)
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

# 4. Dear ImGui (Interface Profissional D3D11 + Win32 para o Painel Admin)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.8
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(imgui)

add_library(imgui_d3d11 STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui_d3d11 PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_link_libraries(imgui_d3d11 PUBLIC d3d11 dxgi dwmapi)

# 5. FFmpeg (estatico em x64-windows-static ou dinamico em x64-windows)
if(REMOTE_NOOB_STATIC_STANDALONE)
    set(FFMPEG_ROOT "C:/vcpkg/installed/x64-windows-static" CACHE PATH "Raiz do FFmpeg estatico" FORCE)
else()
    set(FFMPEG_ROOT "C:/vcpkg/installed/x64-windows" CACHE PATH "Raiz do FFmpeg")
endif()

find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS ${FFMPEG_ROOT}/include ENV FFMPEG_ROOT)
find_library(AVCODEC_LIBRARY NAMES avcodec libavcodec HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT NO_DEFAULT_PATH)
find_library(AVUTIL_LIBRARY NAMES avutil libavutil HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT NO_DEFAULT_PATH)
find_library(SWSCALE_LIBRARY NAMES swscale libswscale HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT NO_DEFAULT_PATH)
find_library(SWRESAMPLE_LIBRARY NAMES swresample libswresample HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT NO_DEFAULT_PATH)
find_library(X264_LIBRARY NAMES x264 libx264 HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT NO_DEFAULT_PATH)
find_library(VPL_LIBRARY NAMES vpl libvpl HINTS ${FFMPEG_ROOT}/lib ENV FFMPEG_ROOT NO_DEFAULT_PATH)

set(FFMPEG_EXTRA_LIBS)
if(SWRESAMPLE_LIBRARY)
    list(APPEND FFMPEG_EXTRA_LIBS ${SWRESAMPLE_LIBRARY})
endif()
if(X264_LIBRARY)
    list(APPEND FFMPEG_EXTRA_LIBS ${X264_LIBRARY})
endif()
if(VPL_LIBRARY)
    list(APPEND FFMPEG_EXTRA_LIBS ${VPL_LIBRARY})
endif()

include_directories(src/core ${FFMPEG_INCLUDE_DIR})

set(WIN_SYSTEM_LIBS
    ws2_32 crypt32 bcrypt secur32 iphlpapi
    d3d11 dxgi
    mf mfplat mfuuid wmcodecdspuuid strmiids evr
    ole32 oleaut32 winmm user32 gdi32 advapi32 shlwapi
)

# --- EXECUTAVEL: HOST (100% arquivo unico standalone) ---
add_executable(remote_noob src/client/main.cpp src/core/network/webrtc_pipeline.cpp)
target_link_libraries(remote_noob PRIVATE
    nlohmann_json::nlohmann_json
    ixwebsocket
    datachannel-static
    ${AVCODEC_LIBRARY} ${AVUTIL_LIBRARY} ${SWSCALE_LIBRARY} ${FFMPEG_EXTRA_LIBS}
    ${WIN_SYSTEM_LIBS}
)

add_custom_command(TARGET remote_noob POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/config.json"
    $<TARGET_FILE_DIR:remote_noob>
)

# --- EXECUTAVEL: ADMIN (Painel Profissional ImGui + D3D11 + Servidor WebSocket Embutido) ---
add_executable(remote_noob_admin
    src/admin/ui_main.cpp
    src/core/network/webrtc_pipeline.cpp
    src/core/network/signaling_server.cpp
)
target_link_libraries(remote_noob_admin PRIVATE
    imgui_d3d11
    nlohmann_json::nlohmann_json
    ixwebsocket
    datachannel-static
    ${AVCODEC_LIBRARY} ${AVUTIL_LIBRARY} ${SWSCALE_LIBRARY} ${FFMPEG_EXTRA_LIBS}
    ${WIN_SYSTEM_LIBS}
)

# --- EXECUTAVEL: ATUALIZADOR ---
add_executable(remote_noob_update src/client/update_main.cpp)
