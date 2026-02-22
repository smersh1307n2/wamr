@echo off
set WASI_SDK=C:\Andrey\Programs\wasi-sdk
set WAMR_DIR=c:\Andrey\Projects\VS_Code\wamr\managed_components\espressif__wasm-micro-runtime

"%WASI_SDK%/bin/clang.exe" -O3 --target=wasm32 ^
    -z stack-size=8192 ^
    -Wl,--initial-memory=65536 ^
    -Wl,--max-memory=131072 ^
    --sysroot=%WAMR_DIR%/wamr-sdk/app/libc-builtin-sysroot ^
    -nostdlib ^
    -o main/test_simple.wasm ^
    main/test_simple.c ^
    -Wl,--export=main ^
    -Wl,--export=__main_argc_argv ^
    -Wl,--export=__heap_base ^
    -Wl,--export=__data_end ^
    -Wl,--export-memory ^
    -Wl,--no-entry ^
    -Wl,--strip-all ^
    -Wl,--allow-undefined

echo === test_simple.wasm пересобран ===
for %%I in (main/test_simple.wasm) do echo %%~zI bytes

echo.
echo === Сборка test_second.wasm (Timer callback demo) ===
"%WASI_SDK%/bin/clang.exe" -O1 --target=wasm32 ^
    -z stack-size=8192 ^
    -Wl,--initial-memory=65536 ^
    -Wl,--max-memory=131072 ^
    --sysroot=%WAMR_DIR%/wamr-sdk/app/libc-builtin-sysroot ^
    -nostdlib ^
    -o main/test_second.wasm ^
    main/test_second.c ^
    -Wl,--export=main ^
    -Wl,--export=__main_argc_argv ^
    -Wl,--export=__heap_base ^
    -Wl,--export=__data_end ^
    -Wl,--export-memory ^
    -Wl,--no-entry ^
    -Wl,--strip-all ^
    -Wl,--allow-undefined ^
    -Wl,--export-table

echo === test_second.wasm пересобран ===
for %%I in (main/test_second.wasm) do echo %%~zI bytes