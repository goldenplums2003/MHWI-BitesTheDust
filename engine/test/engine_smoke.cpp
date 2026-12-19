// 引擎冒烟测试（普通进程，不是游戏）：
//   engine_smoke btde_test.dll        → 没有冲突：BootAttach 成功，boot 判定不是游戏、不挂钩；接口调用安全
//   engine_smoke btde_test.dll conflict → 程序目录下有 nativePC\plugins\mhw_tas_boot.dll：BootAttach 拒绝，Start 失败
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "btd_engine.h"

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const bool conflict = argc > 2 && std::strcmp(argv[2], "conflict") == 0;
    int fail = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("  %s %s\n", ok ? "[通过]" : "[失败]", what);
        if (!ok) ++fail;
    };
    HMODULE m = LoadLibraryA(argv[1]);
    if (!m) { std::printf("  [失败] 加载 %s (%lu)\n", argv[1], GetLastError()); return 1; }
    auto attachOk = (int (*)())(void*)GetProcAddress(m, "T_AttachOk");
    auto start = (int (*)(int))(void*)GetProcAddress(m, "T_Start");
    auto status = (void (*)(btde::Status*))(void*)GetProcAddress(m, "T_Status");
    auto api = (void (*)(unsigned*, unsigned*, int*, int*))(void*)GetProcAddress(m, "T_Api");
    auto log = (const char* (*)())(void*)GetProcAddress(m, "T_Log");
    if (!attachOk || !start || !status || !api || !log) { std::printf("  [失败] 导出不全\n"); return 1; }

    btde::Status s;
    if (conflict) {
        check(attachOk() == 0, "插件目录里有 mhw_tas_boot.dll：BootAttach 拒绝");
        const int st = start(1);
        status(&s);
        std::printf("  conflict='%s' lastError='%s'\n", s.conflict, s.lastError);
        check(st == 0 && std::strstr(s.conflict, "mhw_tas_boot.dll") && !s.boot && !s.hooks,
              "Start 失败，状态里写明冲突对象");
    } else {
        check(attachOk() == 1, "没有冲突：BootAttach 成功");
        const int st = start(1);
        status(&s);
        std::printf("  start=%d boot=%d hooks=%d frame=%u keys=%u lastError='%s'\n", st, s.boot, s.hooks, s.frame,
                    s.keyCount, s.lastError);
        check(!s.boot && !s.hooks, "不是游戏进程：分配器和主循环都没挂");
        check(s.keyCount == 0 && s.oldestKey == 0xFFFFFFFFu && s.newestKey == 0xFFFFFFFFu, "没有关键帧时的状态");
    }
    unsigned key = 0, req = 0;
    int p0 = 0, px = 0;
    api(&key, &req, &p0, &px);
    status(&s);
    check(key == 0xFFFFFFFFu && req == 0 && p0 == -1 && px == -1, "引擎没启动时主线程接口全部安全拒绝");
    std::printf("  lastError='%s'\n", s.lastError);
    const char* l = log();
    if (l && *l) std::printf("  日志：\n%s", l);
    std::printf("%s：%d 项失败\n", fail ? "有失败" : "全部通过", fail);
    return fail;
}
