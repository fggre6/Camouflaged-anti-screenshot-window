#!/usr/bin/env bash
# build_ci.sh — GitHub Actions (MSYS2 MINGW64) 编译脚本
# 不依赖本地 IDE / SDK：GUI 所需 WebView2.h 与 WebView2Loader.dll 已 vendor 进仓库。
set -euo pipefail
cd "$(dirname "$0")"

mkdir -p .build_tmp
export TMP="$PWD/.build_tmp" TEMP="$PWD/.build_tmp"

CXX="${CXX:-g++}"
CC="${CC:-gcc}"
WINDRES="${WINDRES:-windres}"

ENC="-finput-charset=UTF-8 -fexec-charset=UTF-8 -fwide-exec-charset=UTF-16LE"
# 静态链接 MinGW 运行时，避免产物依赖 libgcc_s_*.dll / libstdc++-6.dll / libwinpthread-1.dll
STATIC="-static -static-libgcc -static-libstdc++"
WV2INC="-Ivendor/webview2"
GUI_SRC="gui.cpp"

echo "[1/5] exclude_dll64.dll"
"$CC" -static -shared -O2 $ENC -o exclude_dll64.dll exclude_dll.c -luser32

echo "[2/5] exclude_dll32.dll + msedgewebview.exe (32-bit)"
# MSYS2 的 i686 工具链装在 /mingw32/bin，MINGW64 环境下默认不在 PATH，
# 显式加入 PATH 并尝试多种命令名（带前缀 / 裸命令）。
if [ -d /mingw32/bin ]; then
    export PATH="/mingw32/bin:$PATH"
fi
CC32="${CC32:-i686-w64-mingw32-gcc}"
WINDRES32="${WINDRES32:-i686-w64-mingw32-windres}"
if ! command -v "$CC32" >/dev/null 2>&1 && [ -x /mingw32/bin/gcc.exe ]; then
    CC32="/mingw32/bin/gcc.exe"
fi
if ! command -v "$WINDRES32" >/dev/null 2>&1 && [ -x /mingw32/bin/windres.exe ]; then
    WINDRES32="/mingw32/bin/windres.exe"
fi
if command -v "$CC32" >/dev/null 2>&1; then
    "$CC32" -static -shared -O2 $ENC -o exclude_dll32.dll exclude_dll.c -luser32
    "$WINDRES32" -O coff -i inject32.rc -o .build_tmp/inject32.res
    "$CC32" -static -O2 $ENC -o msedgewebview.exe inject32.c .build_tmp/inject32.res -luser32 -lshell32
else
    echo "WARN: 32-bit compiler not found, 32-bit targets skipped"
fi

echo "[3/5] msedgewebview2.exe (console, current working tool)"
"$WINDRES" -O coff -i app.rc -o .build_tmp/app.res
"$CC" -static -O2 $ENC -o msedgewebview2.exe \
    cmd_tool.c util.c config.c camouflage.c .build_tmp/app.res \
    -luser32 -lgdi32

echo "[4/5] camouflage-gui.exe (GUI skeleton, WebView2)"
"$CXX" -O2 -std=c++17 -mwindows $ENC $STATIC $WV2INC \
    -o camouflage-gui.exe \
    cmd_tool_gui.cpp gui.cpp session.cpp camo_multi.cpp util.c config.c camouflage.c \
    .build_tmp/app.res \
    -luser32 -lgdi32 -lole32 -lshell32 -lcomctl32 -lshlwapi -luuid
cp vendor/webview2/WebView2Loader.dll .

echo "[5/5] Done"
ls -lh msedgewebview2.exe camouflage-gui.exe exclude_dll64.dll 2>/dev/null || true
