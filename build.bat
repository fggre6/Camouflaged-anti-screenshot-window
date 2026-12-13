@echo off
setlocal enabledelayedexpansion

rem ===== Paths =====
rem 64-bit GCC from RedPanda-CPP (edit if yours differs)
set "GCC_BIN=D:\xiaoxiongmaoc++\MinGW64\bin"
set "BIN_GPP=%GCC_BIN%\g++.exe"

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

rem ===== Static runtime =====
rem 静态链接 MinGW 运行时，产物不再依赖 libgcc_s_*.dll / libstdc++-6.dll /
rem libwinpthread-1.dll，单文件即可运行（DLL 注入到别的进程后也不会缺库）。
set "STATIC=-static -static-libgcc -static-libstdc++"

rem ===== 1/4 exclude_dll64.dll =====
echo [1/4] Building exclude_dll64.dll ...
"%GCC_BIN%\gcc.exe" -shared -O2 %ENC% %STATIC% -o exclude_dll64.dll exclude_dll.c -luser32
if errorlevel 1 (
    echo [FAILED] exclude_dll64.dll
    pause
    exit /b 1
)
echo        exclude_dll64.dll OK.
echo.

rem ===== 2/4 exclude_dll32.dll + msedgewebview.exe (32-bit helper) =====
if exist "%GCC_BIN32%\gcc.exe" (
    echo [2/4] Building 32-bit DLL and inject helper ...
    "%GCC_BIN32%\gcc.exe" -shared -O2 %ENC% %STATIC% -o exclude_dll32.dll exclude_dll.c -luser32
    if errorlevel 1 (
        echo [FAILED] exclude_dll32.dll
        pause
        exit /b 1
    )
    if not exist "%TMP%\inject32.res" (
        "%GCC_BIN32%\windres.exe" -O coff -i inject32.rc -o "%TMP%\inject32.res"
        if errorlevel 1 (
            echo [FAILED] inject32.rc resources
            pause
            exit /b 1
        )
    )
    "%GCC_BIN32%\gcc.exe" -O2 %ENC% %STATIC% -o msedgewebview.exe inject32.c "%TMP%\inject32.res" -luser32 -lshell32
    if errorlevel 1 (
        echo [FAILED] msedgewebview.exe
        pause
        exit /b 1
    )
    echo        exclude_dll32.dll / msedgewebview.exe OK.
) else (
    echo [2/4] Skipped 32-bit outputs ^(no 32-bit compiler^).
)
echo.

rem ===== 3/4 main exe (icon + version resource, renamed) =====
echo [3/4] Building msedgewebview2.exe ...
if not exist "%TMP%\app.res" (
    "%GCC_BIN%\windres.exe" -O coff -i app.rc -o "%TMP%\app.res"
    if errorlevel 1 (
        echo [FAILED] app.rc resources
        pause
        exit /b 1
    )
)
"%GCC_BIN%\gcc.exe" -O2 %ENC% %STATIC% -o msedgewebview2.exe cmd_tool.c util.c config.c camouflage.c "%TMP%\app.res" -luser32 -lgdi32
if errorlevel 1 (
    echo [FAILED] msedgewebview2.exe
    pause
    exit /b 1
)
echo        msedgewebview2.exe OK.
echo.

rem ===== 4/4 summary =====
echo [4/4] Done:
if exist exclude_dll64.dll    echo   exclude_dll64.dll
if exist exclude_dll32.dll    echo   exclude_dll32.dll
if exist msedgewebview.exe    echo   msedgewebview.exe   (32-bit helper)
if exist msedgewebview2.exe   echo   msedgewebview2.exe
echo.
rem ===== 5/5 GUI skeleton (WebView2, optional) =====
if exist "%BIN_GPP%" (
    echo [5/5] Building camouflage-gui.exe ...
    "%BIN_GPP%" -O2 -std=c++17 -mwindows %ENC% %STATIC% -Ivendor/webview2 -o camouflage-gui.exe cmd_tool_gui.cpp gui.cpp session.cpp camo_multi.cpp util.c config.c camouflage.c "%TMP%\app.res" -luser32 -lgdi32 -lole32 -lshell32 -lcomctl32 -lshlwapi -luuid
    if errorlevel 1 (
        echo [WARN] GUI build failed, console build still OK.
    ) else (
        copy /Y vendor\webview2\WebView2Loader.dll WebView2Loader.dll >nul
        echo        camouflage-gui.exe OK.
    )
)
echo.

echo Run msedgewebview2.exe as Administrator. Config: config.ini in the same folder.
echo Note: filename/icon/version are cosmetic only; not real process hiding.
pause
