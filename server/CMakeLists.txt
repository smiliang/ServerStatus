cmake_minimum_required(VERSION 3.15...4.0)
project(sergate C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT MSVC)
    add_compile_options(-Wall -Wextra -O2)
    # Keep x86-64 binaries runnable on older CPUs (pre-Haswell / pre-CET).
    # Newer distro compilers (Ubuntu 25.10+) default to -march=x86-64-v3
    # with IBT/SHSTK, which older CPUs reject with "Illegal instruction".
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        add_compile_options(-march=x86-64-baseline -fcf-protection=none)
    endif()
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(CURL)

set(SRC_LIST
    src/main.cpp
    src/argparse.c
    src/json.c
    src/message.cpp
    src/netban.cpp
    src/network.cpp
    src/network_client.cpp
    src/server.cpp
    src/system.c)

add_subdirectory(tgbot-cpp)
add_executable(sergate ${SRC_LIST})

target_include_directories(sergate PRIVATE
    include
    ${OPENSSL_INCLUDE_DIR})

if (CURL_FOUND)
    target_include_directories(sergate PRIVATE ${CURL_INCLUDE_DIRS})
    target_compile_definitions(sergate PRIVATE HAVE_CURL)
endif()

target_link_libraries(sergate TgBot ${CMAKE_THREAD_LIBS_INIT} ${OPENSSL_LIBRARIES} ${CURL_LIBRARIES})

if (UNIX)
    target_link_libraries(sergate m)
endif()
