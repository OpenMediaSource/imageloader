@echo off
setlocal EnableExtensions DisableDelayedExpansion

for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "SRC=%ROOT%\third_party\dav1d"
set "BUILD=%ROOT%\build-dav1d\obj"
set "PREFIX=%ROOT%\build-dav1d\prefix"

if not exist "%SRC%\meson.build" (
    echo error: third_party\dav1d is missing. Run: git submodule update --init --recursive 1>&2
    exit /b 1
)

where meson >nul 2>nul
if errorlevel 1 (
    echo error: meson not found in PATH 1>&2
    exit /b 1
)
where ninja >nul 2>nul
if errorlevel 1 (
    echo error: ninja not found in PATH 1>&2
    exit /b 1
)

set "ASM_ARG=-Denable_asm=true"
where nasm >nul 2>nul
if errorlevel 1 (
    echo note: nasm not found; building dav1d without assembly optimizations
    set "ASM_ARG=-Denable_asm=false"
)

if exist "%BUILD%\build.ninja" (
    meson setup --reconfigure "%BUILD%" "%SRC%" --prefix="%PREFIX%" --vsenv ^
        --default-library=static --buildtype=release -Db_vscrt=mt %ASM_ARG% ^
        -Denable_tools=false -Denable_tests=false -Denable_examples=false -Denable_docs=false
) else (
    meson setup "%BUILD%" "%SRC%" --prefix="%PREFIX%" --vsenv ^
        --default-library=static --buildtype=release -Db_vscrt=mt %ASM_ARG% ^
        -Denable_tools=false -Denable_tests=false -Denable_examples=false -Denable_docs=false
)
if errorlevel 1 exit /b %ERRORLEVEL%

meson compile -C "%BUILD%"
if errorlevel 1 exit /b %ERRORLEVEL%

meson install -C "%BUILD%"
if errorlevel 1 exit /b %ERRORLEVEL%

echo built: %PREFIX%
exit /b 0
