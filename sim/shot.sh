#!/bin/sh
# Usage: sim/shot.sh name CMDS   -> sim/shots/name.png (via BMP + sips). CMDS: see sim_main.cpp / uiDebugCmd / notifDebugCmd
cd "$(dirname "$0")"
./build/watch_sim --shot shots/$1.bmp "$2" >/dev/null 2>&1 && sips -s format png shots/$1.bmp --out shots/$1.png >/dev/null && rm shots/$1.bmp
