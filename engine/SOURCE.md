# 来源

本目录的代码移植自 [Miraboreasyu/mhw-tas](https://github.com/Miraboreasyu/mhw-tas)，提交 `e7ed019`（2026-12-15），MIT 协议，见同目录 `LICENSE`（Copyright 2026 Miraboreasyu）。

| 本目录 | 原位置 | 说明 |
|---|---|---|
| `boot/*.cpp`、`boot/*.h` | `boot/` | 早期分配器隔离（原 mhw_tas_boot.dll） |
| `include/mhw_tas_boot_api.h` | `include/` | |
| `rewind/tas_rewind_codec.*`、`tas_rewind_ring.*`、`tas_rewind_diag.*` | `src/` | 关键帧环、压缩、失败诊断 |
| `rewind/tas_rewind_engine.*`、`tas_rewind_types.h` | `src/` | 大幅删减后重写，见下 |
| `rewind/state_runtime/*` | `src/state_runtime/` | 内存、渲染、Wwise、线程闸门 |
| `driver/tas_hook.*` | `src/tas_hook.*` | 原子内联钩子（`AtomicDetour`） |

`driver/btd_engine.cpp`、`include/btd_engine.h`、`test/*`、`build_*.sh` 是本项目自己写的。

## 为了用 g++（w64devkit）编译做的改动

- `__try { … } __except (EXCEPTION_EXECUTE_HANDLER) { … }` 改成 `if (!probe::Try([&]() { … })) { … }`（`../src/safe_probe.h`）。大部分由 `../tools/port_seh.py` 机械改写；主体里带 `return` 的几处手工改成结果变量：`boot_hook.cpp` 三处，`tas_hook.cpp` 四处（`WriteRelayTargetSEH`、`TryReadBytesSEH`、`CompareAndPatch8SEH`、`CompareAndPatch16SEH`），`mhw_state_render_bridge.cpp` 的 `ValidateDx11UploadCmdSEH` 一处。
- `IsInBootSehProbe()` 同时认 `probe::Active()`；`tas_rewind_diag.cpp` 的崩溃记录处理器同样跳过 `probe::Active()` 期间的异常。
- `_ReturnAddress()` → `__builtin_return_address(0)`。
- mingw 没有 `_InterlockedCompareExchange128`，在 `boot_hook.cpp`、`tas_hook.cpp` 里按 MSVC 语义用 `__sync_val_compare_and_swap`（`-mcx16`）补上。
- 函数指针不能隐式转成 `const void*`：`boot_hook.h` 加了 `AnyFn`，`Install` / `InstallDynamic` 的参数和两张钩子表的 `fn` 字段改用它。
- 日志格式属性用 `gnu_printf`（mingw 的 `printf` 属性按 MS 格式检查，不认 `%zu`）。

## 独立版（不依赖 mhw-tas / mhw-rng）做的改动

- **boot 静态链接**：`boot_main.cpp` 在 `BTDE_STATIC_BOOT` 下不生成 `DllMain` 和 `MhwTasBoot_GetApi` 导出，改为 `btde_boot::Attach / Detach / GetApi`；分配器钩子装好后回调一次（`g_postBootHook`），用来挂渲染目标池的两个钩子。不定义这个宏时和原来的 DLL 一样。
- **回退引擎只回到关键帧**：删去录像/回放（`TasRewindPlaybackState`、补帧、快进 catch-up、按编辑失效）、MIRA 宿主接口、`thk`/暴击/MhwWorld 的外部状态块。保留 Wwise GameObjID 表和分配器头两块外部状态。`Init` 直接收 boot 接口和日志回调，不再经 mhw-rng 取。
- **线程数**：`CheckQuiescentSEH` 加参数 `requireSingleThread`。原版要求 `sMain+0xCC == 1`（TAS 时全程单线程）；独立版平时多线程，模式 1 在拍关键帧前一帧临时切单线程，模式 0 不要求。
- **拍帧时机**：`IsCaptureDueAt(frame)`、`OnActiveFramePre(..., requireSingleThread)` 返回 `RewindCaptureTick`（是否到点、是否拍成、耗时）；`TrimToWindow(keepF)` 丢掉窗口外的旧关键帧。
- **恢复**：`ExecuteRestoreToKeyframe(..., requireSingleThread, outErr, outMemRestored)`。不静止时返回 `NOT_QUIESCENT_AT_RESTORE`、不计失败，由驱动下一轮重试；之后的关键帧照原逻辑丢弃。
- **冲突检测**：`mhw_tas_boot.dll` 或 `mhw_rng\rng_tas.dll` 在插件目录或已加载时不启用（两套分配器钩子不能共存）。
- **二次释放保护**（`boot/boot_free_guard.h`）：`Detour_MtScalableFree` 先看块头，已释放过（`+0x28` 位 0 为 0）、分片号为 0 或块头读不到的块不交给游戏的 Free，记进 16 格的环（`tas_boot::TakeBadFrees`，驱动里是 `btde::TakeBadFrees`）。回退后不参与回退的对象（如 `nDraw::Material`）可能还指着关键帧之后才分配、恢复后已回到空闲状态的块；游戏 Free 不检查，会用无效分片号算出锁地址后崩溃（见 `../docs/CRASH_LEAVE_QUEST.md` 第二节）。

## 驱动（`driver/btd_engine.cpp`）

| 钩子 | RVA（15.23） | 做什么 |
|---|---|---|
| #27 `sMhMain::move` | `0x01AF2B60` | 每轮主循环入口：执行回退请求 → `onMainFrame` → 拍关键帧 |
| #0 `sMain::updateTiming` | `0x0225F9F0` | 原函数之后 `+0x8F == 0`（这一轮真跑模拟）才帧号 +1；消费 TAA3 历史重置 |
| #28 `WwiseQueue1::drain` | `0x02651620` | Wwise 线程协作闸门 |
| #18 `sNetwork::move` | `0x022ADAE0` | 整个放进 boot 隔离作用域 |
| #9 `sMhRender::move` | `0x0229A080` | 消费 SSLR / 历史重置（不进隔离作用域） |
| 渲染目标池 查找 / 移除 | `0x02297150` / `0x0229A9E0` | boot 装好后立即挂，整个放进隔离作用域 |
| `PeekMessageW` 导入表 | `0x04C97730` | UI 线程闸门（引擎 `Init` 时装） |

#27 和 #0 互为看门狗：一边连续 60 轮没进、补丁被别的模组盖掉时叠在对方钩子上重挂（最多 4 次），同 mhw-tas。

## 验证

`bash engine/build_engine.sh test`：

- `test/engine_smoke.cpp`：普通进程里加载测试宿主 DLL，判定不是游戏、不挂钩，主线程接口在引擎没启动时全部安全拒绝；插件目录放一个 `mhw_tas_boot.dll` 时 `BootAttach` 拒绝、状态写明冲突对象。
- `test/engine_image_harness.cpp`（配 `../test/boot_image_stub.cpp`）：把解密后的 15.23 镜像盖到测试 exe 上，分两种加载时机（已解壳 / 解壳前加载、从游戏 .text 调 `GetStartupInfoW` 触发安装）。检查 7 个钩子点原字节吻合、补丁是 `E9` 加 `NOP`，`PeekMessageW` 导入表指向本模块；其余 81 处改动和 boot 单独加载时逐条一致。再经补丁调用真实的 `updateTiming`（换上本进程的 QPC 导入）和 `WwiseQueue1::drain`：帧号只在真跑模拟时增加，暂停寄存器、单步、`+0xD0 → +0xCC` 线程数拷贝都符合预期。
- 游戏内：待实测。
