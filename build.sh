#!/bin/bash
# 构建 out/BitesTheDust.dll（独立版，w64devkit 的 g++）。`bash build.sh test` 另外跑离线测试。
#   回退引擎（engine/，移植自 mhw-tas，MIT）先编成 out/engine/libbtde.a，再和界面、倒带流程链接成一个 DLL。
set -e
cd "$(dirname "$0")"
# 本机路径（不进仓库）：W64DEVKIT、FFMPEG（生成测试用绿幕视频）、MHW_IMG（解密的 15.23 镜像，镜像测试用）
[ -f build.local.sh ] && . ./build.local.sh
export PATH=${W64DEVKIT:-/d/w64devkit}/bin:$PATH
mkdir -p out
bash engine/build_engine.sh >/dev/null
SRC="src/core.cpp src/config.cpp src/session.cpp src/rewind.cpp src/frame_ring.cpp src/hud.cpp src/sfx.cpp src/gfx.cpp
     src/render_hook.cpp src/crash_log.cpp src/media.cpp src/clip.cpp src/dllmain.cpp"
CXXFLAGS="-std=c++17 -O2 -Wall -Wextra -Wno-attributes -fno-exceptions -fno-rtti -mcx16"
INC="-Isrc -Iengine/include -Iengine/boot"
LIBS="out/engine/libbtde.a -lgdi32 -lwinmm -lole32 -lmfuuid"
g++ $CXXFLAGS $INC -shared -static -s -o out/BitesTheDust.dll $SRC $LIBS
echo "out/BitesTheDust.dll $(stat -c %s out/BitesTheDust.dll) 字节"
echo "导入：$(objdump -p out/BitesTheDust.dll | grep "DLL Name" | awk '{print $3}' | sort -u | tr '\n' ' ')"
[ "$1" = test ] || exit 0

# 独立版流程：假引擎 + 真 D3D11 设备
T=out/test
rm -rf "$T" && mkdir -p "$T"
g++ -std=c++17 -O1 -Wall -Wextra -Wno-attributes -fno-exceptions -DBTD_TEST -Isrc -Iengine/include -Itest \
    -o "$T/standalone_test.exe" test/standalone_test.cpp test/fake_engine.cpp src/core.cpp src/config.cpp \
    src/session.cpp src/rewind.cpp src/frame_ring.cpp src/hud.cpp src/sfx.cpp src/gfx.cpp src/safe_probe.cpp src/crash_log.cpp \
    src/media.cpp src/clip.cpp -ld3d11 -lgdi32 -lwinmm -lole32 -lmfuuid
# 败者食尘开场的测试素材（自己生成：带噪点和暗角的绿幕前三个色块，1.5 秒 1080p60 + 正弦音）
FF=${FFMPEG:-$(command -v ffmpeg || true)}
if [ -n "$FF" ] && [ -x "$FF" ]; then
    mkdir -p "$T/BitesTheDust"
    "$FF" -hide_banner -loglevel error -y -f lavfi -i "color=c=0x3c9e4b:s=1920x1080:r=60:d=1.5" \
        -f lavfi -i "color=c=0xd9a07c:s=500x700:r=60:d=1.5" -f lavfi -i "color=c=0x1a2340:s=300x200:r=60:d=1.5" \
        -f lavfi -i "color=c=0xf0f0f0:s=200x120:r=60:d=1.5" -f lavfi -i "sine=f=440:d=1.5:sample_rate=48000" \
        -filter_complex "[0]noise=alls=8:allf=t,vignette=PI/6[bg];[bg][1]overlay=x='700+200*t':y=250[a];[a][2]overlay=x=760:y=750[b];[b][3]overlay=x=1300:y=200,format=yuv420p[v]" \
        -map "[v]" -map 4:a -ac 2 -c:v libx264 -preset veryfast -crf 16 -c:a aac -shortest "$T/BitesTheDust/bites_the_dust.mp4"
    "$FF" -hide_banner -loglevel error -y -f lavfi -i "sine=f=330:d=3:sample_rate=48000" -ac 2 -c:a libmp3lame \
        "$T/BitesTheDust/bites_the_dust.mp3"
fi
(cd "$T" && ./standalone_test.exe)
# 安全读
g++ -std=c++17 -O2 -Wall -Wextra -Wno-array-bounds -Isrc -o "$T/probe_test.exe" test/probe_test.cpp src/safe_probe.cpp
"$T/probe_test.exe"
# 引擎自己的测试（冒烟、冲突检测、镜像）
bash engine/build_engine.sh test
# 成品镜像测试：测试版 BitesTheDust.dll 在盖了游戏镜像的进程里走一遍 DllMain，再装画面钩子
IMG=${MHW_IMG:-}
if [ -f "$IMG" ]; then
    D="$T/final_img"; mkdir -p "$D"
    g++ $CXXFLAGS $INC -DBTD_TEST -shared -static -s -o "$D/BitesTheDust.dll" $SRC $LIBS
    g++ -std=c++17 -O1 -o "$D/stub.exe" test/boot_image_stub.cpp -Wl,--image-base=0x140000000 -Wl,--disable-dynamicbase \
        -Wl,--disable-high-entropy-va
    g++ -std=c++17 -O1 -Iengine/include -shared -o "$D/boot_image_harness.dll" test/final_image_harness.cpp
    (cd "$D" && ./stub.exe "$(cygpath -w "$IMG")" BitesTheDust.dll final.txt) || true
    cat "$D/final.txt"
    if grep -q "boot=1 hooks=1 dx12=0 conflict=''" "$D/final.txt" && grep -q "present_hook=1 site=e9 target_in_dll=1" "$D/final.txt"; then
        echo "  [通过] 成品镜像测试：引擎启用，画面钩子接到本 DLL"
    else
        echo "  [失败] 成品镜像测试"; sed 's/^/    /' "$D/BitesTheDust.log"; exit 1
    fi
fi
