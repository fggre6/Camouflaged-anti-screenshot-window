#!/usr/bin/env bash
# build_ci.sh — GitHub Actions (MSYS2 MINGW64) 编译脚本
# 不依赖本地 IDE / SDK：GUI 所需 WebView2.h 与 WebView2Loader.dll 已 vendor 进仓库。
set -euo pipefail
cd "$(dirname "$0")"

mkdir -p .build_tmp
export TMP="$PWD/.build_tmp" TEMP="$PWD/.build_tmp"

# 显式锁定 64 位编译器，绝不依赖 PATH 顺序（/mingw32/bin 可能被前置，
# 一旦 gcc/g++ 被解析成 32 位，GUI 就会与 64 位 WebView2Loader.dll 位数不符）。
if [ -z "${CC:-}" ]; then
    for cand in /mingw64/bin/gcc.exe x86_64-w64-mingw32-gcc gcc; do
        if command -v "$cand" >/dev/null 2>&1; then CC="$cand"; break; fi
    done
fi
if [ -z "${CXX:-}" ]; then
    for cand in /mingw64/bin/g++.exe x86_64-w64-mingw32-g++ g++; do
        if command -v "$cand" >/dev/null 2>&1; then CXX="$cand"; break; fi
    done
fi
if [ -z "${WINDRES:-}" ]; then
    for cand in /mingw64/bin/windres.exe x86_64-w64-mingw32-windres windres; do
        if command -v "$cand" >/dev/null 2>&1; then WINDRES="$cand"; break; fi
    done
fi
CC="${CC:-gcc}"; CXX="${CXX:-g++}"; WINDRES="${WINDRES:-windres}"
echo "使用编译器：CC=$CC  CXX=$CXX  WINDRES=$WINDRES"

ENC="-finput-charset=UTF-8 -fexec-charset=UTF-8 -fwide-exec-charset=UTF-16LE"
# 静态链接 MinGW 运行时，避免产物依赖 libgcc_s_*.dll / libstdc++-6.dll / libwinpthread-1.dll
STATIC="-static -static-libgcc -static-libstdc++"
WV2INC="-Ivendor/webview2"
GUI_SRC="gui.cpp"

echo "[1/5] exclude_dll64.dll"
"$CC" -static -shared -O2 $ENC -o exclude_dll64.dll exclude_dll.c -luser32

echo "[2/5] exclude_dll32.dll + msedgewebview.exe (32-bit)"
# 注意：绝不能把 /mingw32/bin 加进 PATH，否则后面 64 位目标的 gcc/g++ 会被解析成
# 32 位版本，产出 32 位 exe 与 64 位 WebView2Loader.dll 位数不匹配（表现为“缺少 DLL”）。
# 只通过绝对路径/带前缀命令定位 i686 工具链，不改变全局 PATH。
CC32="${CC32:-}"
WINDRES32="${WINDRES32:-}"
if [ -z "$CC32" ]; then
    for cand in i686-w64-mingw32-gcc /mingw32/bin/gcc.exe /mingw32/bin/i686-w64-mingw32-gcc.exe; do
        if command -v "$cand" >/dev/null 2>&1; then CC32="$cand"; break; fi
    done
fi
if [ -z "$WINDRES32" ]; then
    for cand in i686-w64-mingw32-windres /mingw32/bin/windres.exe /mingw32/bin/i686-w64-mingw32-windres.exe; do
        if command -v "$cand" >/dev/null 2>&1; then WINDRES32="$cand"; break; fi
    done
fi
if [ -n "$CC32" ] && command -v "$CC32" >/dev/null 2>&1; then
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

echo "[4.5/5] 校验位数一致"
# camouflage-gui.exe 必须与 WebView2Loader.dll 同为 64 位，否则运行时报“缺少 DLL”。
is_64bit_pe() { objdump -f "$1" 2>/dev/null | grep -q "pei-x86-64"; }
if command -v objdump >/dev/null 2>&1; then
    if is_64bit_pe camouflage-gui.exe; then
        echo "  camouflage-gui.exe = 64-bit OK"
    else
        echo "[ERROR] camouflage-gui.exe 不是 64 位！会导致加载 WebView2Loader.dll 失败"
        objdump -f camouflage-gui.exe | head -3
        exit 1
    fi
    is_64bit_pe WebView2Loader.dll && echo "  WebView2Loader.dll = 64-bit OK" \
        || { echo "[ERROR] WebView2Loader.dll 不是 64 位"; exit 1; }
fi

echo "[5/5] 组装可直接运行的 dist 目录"
rm -rf dist && mkdir -p dist/ui
cp msedgewebview2.exe msedgewebview.exe exclude_dll32.dll exclude_dll64.dll dist/ 2>/dev/null || true
cp camouflage-gui.exe WebView2Loader.dll dist/
cp ui/index.html ui/style.css ui/app.js dist/ui/
# 附带一份默认配置，首次运行即读取
[ -f config.ini ] && cp config.ini dist/ || true
cat > dist/运行说明.txt <<'EOF'
运行方法：
1. 请先把整个 dist 文件夹解压到磁盘（不要直接在压缩包里双击运行）。
2. 双击 camouflage-gui.exe 启动图形界面。
3. 必须与本文件同目录存在：WebView2Loader.dll 和 ui 文件夹。
4. 需要系统已安装 Microsoft Edge WebView2 运行时（Win10/11 一般已内置）。
5. 以管理员身份运行才能处理高权限程序。
EOF

echo "Done"
ls -lh dist/ 2>/dev/null || true
