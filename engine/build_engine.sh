#!/bin/bash
# 独立回退引擎（移植自 mhw-tas，MIT）编成静态库 out/engine/libbtde.a，并跑离线测试。
#   bash engine/build_engine.sh          只编库
#   bash engine/build_engine.sh test     编库 + 冒烟测试 + 冲突检测 + 镜像测试
# 链接方：g++ ... -Iengine/include ... out/engine/libbtde.a（需要 -static 或带上 libstdc++/winpthread），
# 宿主 DLL 的 DllMain 里调 btde::BootAttach。库里已经带了 src/safe_probe.cpp。
set -e
cd "$(dirname "$0")"
# Git Bash 会把以 / 开头的参数当路径改写后再传给 w64devkit 的程序（sed/awk 的正则会被改坏），下面的正则都不以 / 开头
[ -f ../build.local.sh ] && . ../build.local.sh
export PATH=${W64DEVKIT:-/d/w64devkit}/bin:$PATH
O=../out/engine/obj
mkdir -p "$O"
COMMON="-std=c++17 -O2 -Wall -Wno-unknown-pragmas -mcx16 -DWIN32 -DNDEBUG -D_WINDOWS -DNOMINMAX -Iinclude -I../src"
# boot 保持原来的编译方式（无异常、无 RTTI），只是不要 DllMain 和导出
BOOTF="$COMMON -fno-exceptions -fno-rtti -DBTDE_STATIC_BOOT -Iboot"
# 回退引擎和驱动用到 try/catch（vector 扩容失败时降级），保留异常
ENGF="$COMMON -Irewind -Idriver"
objs=()
build() {  # build 标志 源文件
    local flags="$1" src="$2" obj="$O/$(basename "${2%.cpp}").o"
    g++ $flags -c "$src" -o "$obj"
    objs+=("$obj")
}
for f in boot/boot_main.cpp boot/boot_hook.cpp boot/boot_segregation.cpp boot/boot_quarantine.cpp; do build "$BOOTF" $f; done
for f in rewind/tas_rewind_codec.cpp rewind/tas_rewind_ring.cpp rewind/tas_rewind_diag.cpp rewind/tas_rewind_engine.cpp \
         rewind/state_runtime/mhw_state_memory.cpp rewind/state_runtime/mhw_state_render_bridge.cpp \
         rewind/state_runtime/mhw_state_thread_gates.cpp rewind/state_runtime/mhw_state_wwise_bridge.cpp \
         driver/tas_hook.cpp driver/btd_engine.cpp ../src/safe_probe.cpp; do build "$ENGF" $f; done
rm -f ../out/engine/libbtde.a
ar rcs ../out/engine/libbtde.a "${objs[@]}"
echo "out/engine/libbtde.a $(stat -c %s ../out/engine/libbtde.a) 字节，${#objs[@]} 个目标文件"
[ "$1" = test ] || exit 0

T=../out/engine/test
rm -rf "$T" && mkdir -p "$T"
g++ -std=c++17 -O2 -Wall -Iinclude -shared -static -s -o "$T/btde_test.dll" test/btde_test_dll.cpp ../out/engine/libbtde.a
echo "测试宿主 btde_test.dll 导入：$(objdump -p "$T/btde_test.dll" | grep "DLL Name" | awk '{print $3}' | sort -u | tr '\n' ' ')"
g++ -std=c++17 -O1 -Iinclude -o "$T/engine_smoke.exe" test/engine_smoke.cpp
echo "== 冒烟（普通进程）"
(cd "$T" && ./engine_smoke.exe btde_test.dll)
echo "== 冲突检测（插件目录里有 mhw_tas_boot.dll）"
C="$T/conflict"; mkdir -p "$C/nativePC/plugins"; : > "$C/nativePC/plugins/mhw_tas_boot.dll"
cp "$T/engine_smoke.exe" "$T/btde_test.dll" "$C/"
(cd "$C" && ./engine_smoke.exe btde_test.dll conflict)

IMG=${MHW_IMG:-}
if [ -z "$IMG" ] || [ ! -f "$IMG" ]; then echo "没有解密镜像 $IMG，跳过镜像测试"; exit 0; fi
echo "== 镜像测试"
sh build_boot.sh >/dev/null
D="$T/img"; mkdir -p "$D/boot" "$D/eng"
g++ -std=c++17 -O1 -o "$D/boot/stub.exe" ../test/boot_image_stub.cpp -Wl,--image-base=0x140000000 -Wl,--disable-dynamicbase -Wl,--disable-high-entropy-va
cp "$D/boot/stub.exe" "$D/eng/stub.exe"
# 参照：boot 单独编成 DLL 时改动的字节
g++ -std=c++17 -O1 -Iinclude -shared -o "$D/boot/boot_image_harness.dll" ../test/boot_image_harness.cpp
cp ../out/engine/mhw_tas_boot.dll "$D/boot/port_boot.dll"
(cd "$D/boot" && ./stub.exe "$(cygpath -w "$IMG")" port_boot.dll boot.txt)
# 引擎：boot 编进宿主 DLL + 主循环等钩子
g++ -std=c++17 -O1 -Iinclude -shared -o "$D/eng/boot_image_harness.dll" test/engine_image_harness.cpp
cp "$T/btde_test.dll" "$D/eng/"
(cd "$D/eng" && ./stub.exe "$(cygpath -w "$IMG")" btde_test.dll eng.txt)
# 正式环境的路径：游戏还没解壳时加载，等游戏 CRT 调 GetStartupInfoW 时才装
(cd "$D/eng" && BTDE_DEFERRED=1 ./stub.exe "$(cygpath -w "$IMG")" btde_test.dll deferred.txt)
grep "^rva " "$D/boot/boot.txt" | cut -c1-40 > "$D/boot.cut"
ok=1
for t in eng deferred; do
    F="$D/eng/$t.txt"
    echo "-- $t（$([ $t = eng ] && echo 已解壳时加载 || echo 解壳前加载、CRT 初始化时安装)）"
    grep -E "^(before|attach|site|sites_bad|ut|q1|free_guard|runs=)" "$F"
    grep -q "^attach=1 start=1 boot=1 hooks=1 " "$F" || { echo "  [失败] 状态不对"; ok=0; }
    grep -q "^sites_bad=0" "$F" || { echo "  [失败] 钩子点补丁不对"; ok=0; }
    grep -q "^ut_bad=0" "$F" || { echo "  [失败] 经补丁调 updateTiming / drain 的结果不对"; ok=0; }
    grep -q "free_guard_ok" "$F" || { echo "  [失败] 二次释放保护没拦下无效块"; ok=0; }
    grep "^rva " "$F" | cut -c1-40 > "$D/$t.cut"
    if cmp -s "$D/boot.cut" "$D/$t.cut"; then
        echo "  [通过] 除我们的 8 处外，改动的字节和 boot 单独加载时一致（$(wc -l < "$D/boot.cut") 处）"
    else
        echo "  [失败] 和 boot 单独加载时的改动不一致"; diff "$D/boot.cut" "$D/$t.cut" | head; ok=0
    fi
    echo "  引擎日志："; awk 'f; $0 == "--- log" {f = 1}' "$F" | sed 's/^/    /'
done
[ $ok = 1 ] && echo "镜像测试通过" || { echo "镜像测试失败"; exit 1; }
