#!/bin/sh
# 用 w64devkit 的 g++ 编 boot（移植自 mhw-tas boot/，MIT）。产物 out/mhw_tas_boot.dll：和原版同名同接口，
# M1 阶段直接替换原版，验证移植没走样。
set -e
cd "$(dirname "$0")"
mkdir -p ../out/engine
g++ -std=c++17 -O2 -Wall -Wno-unknown-pragmas -mcx16 -fno-exceptions -fno-rtti \
    -DWIN32 -DNDEBUG -D_WINDOWS -D_USRDLL -DNOMINMAX \
    -Iinclude -Iboot -I../src \
    -shared -static -s -o ../out/engine/mhw_tas_boot.dll \
    boot/boot_main.cpp boot/boot_hook.cpp boot/boot_segregation.cpp boot/boot_quarantine.cpp ../src/safe_probe.cpp
objdump -p ../out/engine/mhw_tas_boot.dll | grep "DLL Name" | sort -u
objdump -p ../out/engine/mhw_tas_boot.dll | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p'
