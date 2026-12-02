#!/bin/sh
# Build the Yap watch simulator; any arguments run it afterwards:
#   firmware/yap/sim/build.sh               build
#   firmware/yap/sim/build.sh --window      build, then open the window
#   firmware/yap/sim/build.sh --headless    build, then walk every scenario and write PNGs to sim/out/
set -e
cd "$(dirname "$0")"
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo > build.cmake.log || { cat build.cmake.log; exit 1; }
cmake --build build -j 8 > build/build.log 2>&1 || { grep -E "error|Error" build/build.log | head -40; echo "build failed: firmware/yap/sim/build/build.log"; exit 1; }
[ "$1" = "--window" ] && shift && exec build/yap_sim "$@"
[ $# -gt 0 ] && exec build/yap_sim "$@"
echo "built firmware/yap/sim/build/yap_sim"
