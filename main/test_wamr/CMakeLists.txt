cmake_minimum_required(VERSION 3.10)
project(test_wamr)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR wasm)
set(CMAKE_SYSROOT "${CMAKE_SOURCE_DIR}/../wamr-sdk/app/libc-builtin-sysroot")

set(WASI_SDK_DIR "C:/Andrey/Programs/wasi-sdk")

set(CMAKE_C_FLAGS "-nostdlib -z stack-size=4096" CACHE STRING "")
set(CMAKE_C_COMPILER_TARGET "wasm32")
set(CMAKE_C_COMPILER "${WASI_SDK_DIR}/bin/clang")

set(CMAKE_EXE_LINKER_FLAGS "-Wl,--initial-memory=65536,--no-entry,--strip-all,--allow-undefined-file=${CMAKE_SYSROOT}/share/defined-symbols.txt" CACHE STRING "")

add_executable(test_wamr test_wamr.c)
