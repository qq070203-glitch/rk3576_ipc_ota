cmake_minimum_required(VERSION 3.16)
project(rk3576_ipc_ota LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(ENABLE_OPENSSL "Enable OpenSSL Ed25519 signature verification" OFF)
option(ENABLE_CURL    "Enable libcurl HTTPS Range OTA download" OFF)

# Exported shared lock-free IPC bus SDK library
add_library(ipc_bus SHARED src/shm_bus.c)
target_include_directories(ipc_bus PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(ipc_bus PRIVATE -Wall -Wextra -Werror)
target_link_libraries(ipc_bus PUBLIC pthread rt)

add_library(ipc_ota_core STATIC
    src/sha256.c
    src/ota_manager.c
    src/ota_crypto_net.c
    src/blackbox.c
    src/sys_health.c
)
target_include_directories(ipc_ota_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(ipc_ota_core PRIVATE -Wall -Wextra -Werror)
target_link_libraries(ipc_ota_core PUBLIC ipc_bus pthread rt)

if(ENABLE_OPENSSL)
    target_compile_definitions(ipc_ota_core PUBLIC HAVE_OPENSSL)
    target_link_libraries(ipc_ota_core PUBLIC crypto ssl)
endif()
if(ENABLE_CURL)
    target_compile_definitions(ipc_ota_core PUBLIC HAVE_CURL)
    target_link_libraries(ipc_ota_core PUBLIC curl)
endif()

add_executable(edge_daemon src/edge_daemon.c)
target_compile_options(edge_daemon PRIVATE -Wall -Wextra -Werror)
target_link_libraries(edge_daemon PRIVATE ipc_ota_core)

add_executable(edge_ctl src/edge_ctl.c)
target_compile_options(edge_ctl PRIVATE -Wall -Wextra -Werror)
target_link_libraries(edge_ctl PRIVATE ipc_ota_core)

add_executable(ota_cli src/ota_cli.c)
target_compile_options(ota_cli PRIVATE -Wall -Wextra -Werror)
target_link_libraries(ota_cli PRIVATE ipc_ota_core)

add_executable(fault_worker src/fault_worker.c)
target_compile_options(fault_worker PRIVATE -Wall -Wextra -Werror)
target_link_libraries(fault_worker PRIVATE ipc_ota_core)

add_executable(test_ipc_ota src/test_ipc_ota.c)
target_compile_options(test_ipc_ota PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_libraries(test_ipc_ota PRIVATE ipc_ota_core)
enable_testing()
add_test(NAME ipc_ota_tests COMMAND test_ipc_ota)

add_executable(bench_ipc_bus src/bench_ipc_bus.c)
target_compile_options(bench_ipc_bus PRIVATE -Wall -Wextra -Werror -O2)
target_link_libraries(bench_ipc_bus PRIVATE ipc_bus pthread rt)
