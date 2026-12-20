cmake_minimum_required(VERSION 3.16)
project(rk3576_ipc_ota LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(ENABLE_OPENSSL "Enable OpenSSL Ed25519 signature verification" OFF)
option(ENABLE_CURL    "Enable libcurl HTTPS Range OTA download" OFF)

add_library(ipc_ota_core STATIC
    src/shm_bus.c
    src/sha256.c
    src/ota_manager.c
    src/blackbox.c
)
target_include_directories(ipc_ota_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(ipc_ota_core PRIVATE -Wall -Wextra -Werror)
target_link_libraries(ipc_ota_core PUBLIC pthread rt)

if(ENABLE_OPENSSL)
    target_compile_definitions(ipc_ota_core PUBLIC HAVE_OPENSSL)
    target_link_libraries(ipc_ota_core PUBLIC crypto ssl)
endif()
if(ENABLE_CURL)
    target_compile_definitions(ipc_ota_core PUBLIC HAVE_CURL)
    target_link_libraries(ipc_ota_core PUBLIC curl)
endif()

add_executable(edge_daemon src/edge_daemon.c)
target_link_libraries(edge_daemon PRIVATE ipc_ota_core)

add_executable(edge_ctl src/edge_ctl.c)
target_link_libraries(edge_ctl PRIVATE ipc_ota_core)

add_executable(ota_cli src/ota_cli.c)
target_link_libraries(ota_cli PRIVATE ipc_ota_core)

add_executable(fault_worker src/fault_worker.c)
target_link_libraries(fault_worker PRIVATE ipc_ota_core)
