cmake_minimum_required(VERSION 3.20)
project(wavestore VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(WS_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(WS_BUILD_TESTS "Build the C unit tests" ON)

# Strict warnings apply to WaveStore's own targets only, not to Unity.
set(WS_WARNINGS -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -Wno-sign-conversion)

if(WS_SANITIZE)
    set(WS_SAN_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_compile_options(${WS_SAN_FLAGS})
    add_link_options(${WS_SAN_FLAGS})
endif()

set(WS_SOURCES
    src/status.c
    src/codec.c
    src/page.c
    src/pager.c
    src/bufpool.c
    src/bptree.c
    src/db.c
)

# Compile once, link twice: a static library for the C tests and a shared
# library (libwavestore.so) for the Python binding.
add_library(wavestore_obj OBJECT ${WS_SOURCES})
set_target_properties(wavestore_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(wavestore_obj PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
                                         PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(wavestore_obj PRIVATE ${WS_WARNINGS})

add_library(wavestore STATIC $<TARGET_OBJECTS:wavestore_obj>)
target_include_directories(wavestore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
                                     ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_library(wavestore_shared SHARED $<TARGET_OBJECTS:wavestore_obj>)
set_target_properties(wavestore_shared PROPERTIES OUTPUT_NAME wavestore)

if(WS_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(unity
        GIT_REPOSITORY https://github.com/ThrowTheSwitch/Unity.git
        GIT_TAG v2.6.0
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(unity)

    enable_testing()

    function(ws_add_test name)
        add_executable(${name} tests/c/${name}.c)
        target_link_libraries(${name} PRIVATE wavestore unity)
        target_compile_options(${name} PRIVATE ${WS_WARNINGS})
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    ws_add_test(test_codec)
    ws_add_test(test_storage)
    ws_add_test(test_bptree)
    ws_add_test(test_db)
endif()
