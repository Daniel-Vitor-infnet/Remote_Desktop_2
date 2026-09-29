cmake_minimum_required(VERSION 3.15)
project(RemoteNoob CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# --- COMPILAÇÃO ESTÁTICA STANDALONE (/MT - Sem DLLs externas) ---
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    add_compile_options(/MT)
endif()

# --- GERENCIAMENTO DE DEPENDÊNCIAS VIA FETCHCONTENT ---
include(FetchContent)

# 1. Biblioteca JSON (nlohmann/json)
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
)
FetchContent_MakeAvailable(nlohmann_json)

# 2. Biblioteca WebSocket (IXWebSocket - Sem TLS para compilação rápida)
set(USE_TLS OFF CACHE BOOL "" FORCE)
set(USE_ZLIB OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    ixwebsocket
    GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
    GIT_TAG v11.4.4
)
FetchContent_MakeAvailable(ixwebsocket)

# --- EXECUTÁVEL PRINCIPAL (remote_noob) ---
add_executable(remote_noob src/client/main.cpp)
target_link_libraries(remote_noob PRIVATE 
    nlohmann_json::nlohmann_json 
    ixwebsocket 
    ws2_32 
    crypt32
)

# Copia automática do arquivo de configuração para a pasta de saída
add_custom_command(TARGET remote_noob POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/config.json"
    $<TARGET_FILE_DIR:remote_noob>
)

# --- EXECUTÁVEL DO ATUALIZADOR (remote_noob_update) ---
add_executable(remote_noob_update src/client/update_main.cpp)

if(MSVC)
    target_compile_options(remote_noob_update PRIVATE /MT)
endif()