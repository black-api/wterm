#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

CXX="${CXX:-g++}"
VERSION="0.1.0"

"$CXX" -std=c++17 -O2 -Wall -Wextra -o wt-terminal wt_terminal.cpp \
    $(pkg-config --cflags --libs gtk+-3.0 vte-2.91) \
    $(pkg-config --cflags --libs libpcre2-8)

"$CXX" -std=c++17 -O2 -Wall -Wextra -o exe2deb exe2deb.cpp

mkdir -p dist
./exe2deb \
    --input ./wt-terminal \
    --out-dir dist \
    --name wterminal \
    --binary-name wterminal \
    --version "$VERSION" \
    --icon assets/wterminal.png \
    --depends "libgtk-3-0 (>= 3.24), libvte-2.91-0 (>= 0.68), libc6 (>= 2.34), libcairo2, libglib2.0-0, fontconfig" \
    --desktop-name WTerminal \
    --comment "WTerminal - a Linux terminal with a Windows 11-inspired interface" \
    --categories "Utility;TerminalEmulator;" \
    --assets-dir assets
