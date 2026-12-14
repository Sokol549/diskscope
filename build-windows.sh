#!/usr/bin/env bash
set -euo pipefail

if ! command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1; then
    echo "Ошибка: не найден x86_64-w64-mingw32-g++."
    echo "На Arch/Omarchy установите: sudo pacman -S mingw-w64-gcc"
    exit 1
fi

x86_64-w64-mingw32-g++ -std=c++20 -O3 -Wall -Wextra -static -s \
    main.cpp -o DiskScope.exe -lshell32 -lole32 -lpthread

ls -lh DiskScope.exe
file DiskScope.exe
