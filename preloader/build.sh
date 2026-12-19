#!/bin/sh
# 用 w64devkit 构建 out/winmm.dll；`sh build.sh test` 另外跑离线测试。
set -e
cd "$(dirname "$0")"
CC=${CC:-gcc}
mkdir -p out
$CC -O2 -s -shared -nostdlib -ffreestanding -fno-stack-protector -Wall -Wextra \
    -o out/winmm.dll preload.c winmm.def -Wl,-e,DllMain -lkernel32
echo "out/winmm.dll $(stat -c %s out/winmm.dll) 字节"
[ "$1" = test ] || exit 0

T=out/test
rm -rf "$T" && mkdir -p "$T"
$CC -O2 -shared -o "$T/dinput8.dll" test/fake_dinput8.c
$CC -O2 -o "$T/MonsterHunterWorld.exe" test/host.c -lwinmm -Wl,-e,FakeCrtStartup
cp out/winmm.dll "$T/"
(cd "$T" && ./MonsterHunterWorld.exe) || rc=$?
echo "---- btd_preload.log"
cat "$T/btd_preload.log"
exit ${rc:-0}
