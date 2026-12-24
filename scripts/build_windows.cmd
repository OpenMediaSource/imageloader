@echo off
setlocal EnableExtensions DisableDelayedExpansion

set "ARCH=x64"
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
goto :parse_args

:usage
echo Usage: scripts\build_windows.cmd [options]
echo.
echo Build the imageloader plugin with Visual Studio 2022:
echo   x64    produce build-win-x64\Release\imageloader_plugin.dll
echo   arm64  cross-compile build-win-arm64\Release\imageloader_plugin.dll
echo.
echo Options:
echo   -Arch x64^|arm64^|both  Target architecture ^(default: x64^)
echo   -Tests                  Also build and run the headless contract and decode tests
echo   -h, --help              Show this help
exit /b 0

:usage_error
echo Run "scripts\build_windows.cmd --help" for usage. 1>&2
exit /b 2

:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="-Arch" goto :parse_arch
if /i "%~1"=="-Tests" goto :parse_tests
if /i "%~1"=="-h" goto :usage
if /i "%~1"=="--help" goto :usage
if "%~1"=="/?" goto :usage
echo error: unknown argument: %~1 1>&2
goto :usage_error

:parse_arch
if "%~2"=="" (
    echo error: missing value for -Arch 1>&2
    goto :usage_error
)
set "ARCH=%~2"
shift
shift
goto :parse_args

:parse_tests
set "BUILD_TESTS=ON"
shift
goto :parse_args

:args_done
if /i "%ARCH%"=="x64" goto :arch_valid
if /i "%ARCH%"=="arm64" goto :arch_valid
if /i "%ARCH%"=="both" goto :arch_valid
echo error: invalid -Arch value: %ARCH%; expected x64, arm64 or both 1>&2
goto :usage_error

:arch_valid
set "TESTS_ARG="
if defined BUILD_TESTS set "TESTS_ARG=-DIMAGELOADER_BUILD_TESTS=ON"

where git >nul 2>nul
if errorlevel 1 goto :git_checked
git -C "%ROOT%" rev-parse --git-dir >nul 2>nul
if errorlevel 1 goto :git_checked
git -C "%ROOT%" submodule status --recursive 2>nul | findstr /b /c:"-" >nul
if not errorlevel 1 (
    echo error: uninitialized submodules detected. Run: git submodule update --init --recursive 1>&2
    exit /b 1
)
:git_checked

if /i "%ARCH%"=="x64" goto :build_x64
if /i "%ARCH%"=="arm64" goto :build_arm64
goto :build_both

:build_x64
call :build_one x64
if errorlevel 1 goto :build_failed
exit /b 0

:build_arm64
call :build_one arm64
if errorlevel 1 goto :build_failed
exit /b 0

:build_both
call :build_one x64
if errorlevel 1 goto :build_failed
call :build_one arm64
if errorlevel 1 goto :build_failed
exit /b 0

:build_failed
set "BUILD_RC=%ERRORLEVEL%"
exit /b %BUILD_RC%

:build_one
set "TARGET_ARCH=%~1"
if /i "%TARGET_ARCH%"=="x64" (
    set "PLATFORM=x64"
    set "BUNDLE_ARCH=win-x64"
) else (
    set "PLATFORM=ARM64"
    set "BUNDLE_ARCH=win-arm64"
)
set "BUILD_DIR=%ROOT%\build-%BUNDLE_ARCH%"

call :run_cmake -S "%ROOT%" -B "%BUILD_DIR%" -G "Visual Studio 17 2022" -A "%PLATFORM%" %TESTS_ARG%
if errorlevel 1 exit /b %ERRORLEVEL%

call :run_cmake --build "%BUILD_DIR%" --config Release --target imageloader_plugin --parallel
if errorlevel 1 exit /b %ERRORLEVEL%

rem The contract test is headless, so it runs on the build machine even for the
rem ARM64 cross build only when that architecture can execute there; otherwise
rem the x64 build covers it.
if defined BUILD_TESTS (
    if /i "%TARGET_ARCH%"=="x64" (
        call :run_cmake --build "%BUILD_DIR%" --config Release --target imageloader_contract_test imageloader_decode_test
        if errorlevel 1 exit /b %ERRORLEVEL%
        "%BUILD_DIR%\Release\imageloader_contract_test.exe"
        if errorlevel 1 exit /b %ERRORLEVEL%
        "%BUILD_DIR%\Release\imageloader_decode_test.exe"
        if errorlevel 1 exit /b %ERRORLEVEL%
    )
)

for %%F in ("%BUILD_DIR%\Release\imageloader_plugin.dll") do echo built: %%~fF
exit /b 0

:run_cmake
echo ==^> cmake %*
cmake %*
if errorlevel 1 goto :cmake_failed
exit /b 0

:cmake_failed
set "CMAKE_RC=%ERRORLEVEL%"
echo error: cmake failed with exit code %CMAKE_RC% 1>&2
exit /b %CMAKE_RC%
