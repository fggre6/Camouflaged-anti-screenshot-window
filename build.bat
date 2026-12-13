@echo off
setlocal enabledelayedexpansion

rem ===== Paths =====
rem 64-bit GCC from RedPanda-CPP (edit if yours differs)
set "GCC_BIN=D:\xiaoxiongmaoc++\MinGW64\bin"

rem 32-bit GCC bundled in this project
set "GCC_BIN32=%~dp0RedPanda-CPP\mingw32\bin"

rem Keep compiler temp files inside the project
set "TMP=%~dp0.build_tmp"
set "TEMP=%~dp0.build_tmp"
if not exist "%TMP%" mkdir "%TMP%"

if not exist "%GCC_BIN%\gcc.exe" (
    for %%i in (gcc.exe) do set "GCC_FOUND=%%~$PATH:i"
    if defined GCC_FOUND (
        for %%j in ("!GCC_FOUND!") do set "GCC_BIN=%%~dpj"
    )
)

if not exist "%GCC_BIN%\gcc.exe" (
    echo [ERROR] 64-bit gcc.exe not found. Please edit GCC_BIN in build.bat.
    pause
    exit /b 1
)

echo 64-bit compiler: %GCC_BIN%\gcc.exe
"%GCC_BIN%\gcc.exe" --version | findstr /i "gcc"
echo.
echo 32-bit compiler: %GCC_BIN32%\gcc.exe
if exist "%GCC_BIN32%\gcc.exe" (
    "%GCC_BIN32%\gcc.exe" --version | findstr /i "gcc"
) else (
    echo [WARN] 32-bit gcc.exe not found, 32-bit outputs will be skipped.
)
echo.

rem ===== Encoding options =====
rem -finput-charset=UTF-8        source files are UTF-8
rem -fwide-exec-charset=UTF-16LE wide strings become UTF-16 (native Windows)
set "ENC=-finput-charset=UTF-8 -fexec-charset=UTF-8 -fwide-exec-charset=UTF-16LE"

rem ===== 1/4 exclude_dll64.dll =====
echo [1/4] Building exclude_dll64.dll ...
"%GCC_BIN%\gcc.exe" -shared -O2 %ENC% -o exclude_dll64.dll exclude_dll.c -luser32
if errorlevel 1 (
    echo [FAILED] exclude_dll64.dll
    pause
    exit /b 1
)
echo        exclude_dll64.dll OK.
echo.

rem ===== 2/4 exclude_dll32.dll + inject32.exe =====
if exist "%GCC_BIN32%\gcc.exe" (
    echo [2/4] Building 32-bit DLL and inject helper ...
    "%GCC_BIN32%\gcc.exe" -shared -O2 %ENC% -o exclude_dll32.dll exclude_dll.c -luser32
    if errorlevel 1 (
        echo [FAILED] exclude_dll32.dll
        pause
        exit /b 1
    )
    "%GCC_BIN32%\gcc.exe" -O2 %ENC% -o inject32.exe inject32.c -luser32 -lshell32
    if errorlevel 1 (
        echo [FAILED] inject32.exe
        pause
        exit /b 1
    )
    echo        exclude_dll32.dll / inject32.exe OK.
) else (
    echo [2/4] Skipped 32-bit outputs ^(no 32-bit compiler^).
)
echo.

rem ===== 3/4 cmd_tool.exe =====
echo [3/4] Building cmd_tool.exe ...
"%GCC_BIN%\gcc.exe" -O2 %ENC% -o cmd_tool.exe cmd_tool.c util.c config.c camouflage.c roam.c -luser32 -lgdi32
if errorlevel 1 (
    echo [FAILED] cmd_tool.exe
    pause
    exit /b 1
)
echo        cmd_tool.exe OK.
echo.

rem ===== 4/4 summary =====
echo [4/4] Done:
if exist exclude_dll64.dll echo   exclude_dll64.dll
if exist exclude_dll32.dll echo   exclude_dll32.dll
if exist inject32.exe      echo   inject32.exe
if exist cmd_tool.exe      echo   cmd_tool.exe
echo.
echo Run cmd_tool.exe as Administrator. Config file: config.ini in the same folder.
pause
