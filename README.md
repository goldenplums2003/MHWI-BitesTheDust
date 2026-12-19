# MHWI-BitesTheDust 败者食尘

[English](README_EN.md) | [日本語](README_JA.md)

《怪物猎人：世界 冰原》（PC 版 15.23.00，DX11）倒带插件：按住热键，画面倒放；松开后，游戏回到画面所在的时刻继续。

## 功能

- 按住热键倒带，最多倒回 10 秒，倒放速度 1.75 倍（都可以在 ini 里改）。松开后回到最近的回退点继续。
- 四种样式，按 Delete 循环切换：
  - 默认：褪色加暗角，右下角显示倒带图标。
  - 原画面：不加效果。
  - 败者食尘：粉紫双色、负片闪、冲击波。放了开场素材时，按下后先定格画面播放开场视频，再开始倒带。
  - 男人领域：漫画网点和墨线，右下角表盘的秒针随倒回的秒数逆转。
- 画面顶部常驻水印，显示插件名、版本和本任务的回退次数。水印画不出来时不能倒带。
- 联机时停用：任务中出现其他玩家，这一局就不能再倒带。
- 界面支持中文、英文、日文。
- 不依赖 mhw-tas、mhw-rng、mhw-overlay。回退引擎移植自 mhw-tas（MIT）。

## 安装

1. 装好 [Stracker's Loader](https://www.nexusmods.com/monsterhunterworld/mods/1982)：游戏根目录要有 `dinput8.dll` 和 `loader.dll`。
2. 装好 [Performance Booster and Plugin Extender](https://www.nexusmods.com/monsterhunterworld/mods/3473)（15.23 版）：`nativePC\plugins` 里要有 `!CRCBypass.dll`。
3. 把 Release 里的压缩包解压到游戏根目录。解压后的文件：
   - `winmm.dll`：放在游戏根目录。
   - `nativePC\plugins\BitesTheDust.dll`。
   - `nativePC\plugins\BitesTheDust\`：败者食尘的开场视频和倒带音频。

`winmm.dll` 是本插件的预加载器。它在游戏启动时提前加载 Stracker's Loader，让回退引擎赶在游戏初始化内存分配器之前挂好钩子。同样使用 `winmm.dll` 的模组（比如 SharpPluginLoader）不能和本插件同时装。

## 使用

- 进任务后 1.5 秒开始记录。
- 倒带：键盘按住 Backspace，手柄按住 R1+R2。松开就继续。
- 切换样式：Delete。
- 设置文件：`nativePC\plugins\BitesTheDust.ini`，第一次运行时生成，保存后两秒内生效。
- 日志：`nativePC\plugins\BitesTheDust.log`。

### 自定义素材（可选）

- 败者食尘的开场素材在 `nativePC\plugins\BitesTheDust\`，换成同名文件即可替换：
  - `bites_the_dust.mp4`：绿幕前拍的视频。按下回退时自动抠掉绿幕，叠放在定格的画面上；视频自带的声音可以在 ini 里用 `clip_audio=0` 关掉。
  - `bites_the_dust.mp3`：倒带过程中播放。
- 替换音效：在 `nativePC\plugins\BitesTheDust\sounds\` 放同名的 WAV。可替换的有 `btd_start`、`btd_loop`、`btd_end`、`mandom_start`、`mandom_tick`、`mandom_tock`、`mandom_end`。

## 注意

- 只回退游戏本身的状态，其他插件（比如 Better-IN-Q）自己的状态不会回退。
- 第一个回退点约占 420 MB 内存。ini 里的 `memory_mb` 默认 768，最少 512。
- 每记一个回退点，画面会顿约 35 毫秒（默认每 60 帧一个）。
- DX12 模式下不能用。

## 构建

需要 [w64devkit](https://github.com/skeeto/w64devkit)（MinGW-w64，静态链接）。

```sh
bash build.sh             # 编译 out/BitesTheDust.dll
bash build.sh test        # 编译并跑离线测试
sh preloader/build.sh     # 编译 preloader/out/winmm.dll
python -I tools/make_zip.py  # 打发布包 out/MHWI-BitesTheDust-v*.zip（含 assets/ 里的素材）
```

自己构建后也可以直接装进游戏（游戏关着时，在 PowerShell 里运行）：DLL、预加载器和素材一起装，游戏根目录原有的 `winmm.dll` 会先备份。

```powershell
tools\install-standalone.ps1 -Game 'D:\SteamLibrary\steamapps\common\Monster Hunter World'
```

本机路径写在 `build.local.sh` 里（不进仓库），没有就用默认值：

```sh
W64DEVKIT=/d/w64devkit       # w64devkit 目录
FFMPEG=/path/to/ffmpeg.exe   # 生成测试用的绿幕视频；没有就跳过开场视频的测试
MHW_IMG=/path/to/mhw_1523.img  # 解密后的 15.23 游戏镜像；没有就跳过镜像测试
```

## 目录

| 路径 | 内容 |
| --- | --- |
| `assets/` | 败者食尘的开场视频和倒带音频（作者制作） |
| `src/` | 插件本体：倒带流程、画面钩子、倒放画面、界面、音效、开场素材 |
| `engine/` | 回退引擎（移植自 mhw-tas，改动见 `engine/SOURCE.md`） |
| `preloader/` | `winmm.dll` 预加载器 |
| `test/` | 离线测试：假引擎加真 D3D11 设备走完整流程，截图和音效写在 `out/test/shots` |
| `tools/` | 开发时用的安装、撤回脚本 |
| `docs/` | 崩溃分析记录 |

## 致谢

- [Miraboreasyu/mhw-tas](https://github.com/Miraboreasyu/mhw-tas)：回退引擎（MIT，见 `engine/LICENSE`）
- [Miraboreasyu/mhw-rng](https://github.com/Miraboreasyu/mhw-rng)：游戏结构的地址
- Stracker's Loader、Performance Booster and Plugin Extender

## 许可

代码为 MIT，见 [LICENSE](LICENSE)。`engine/` 目录另见 `engine/LICENSE`。

`assets/` 里的视频和音频由作者本人制作，不在 MIT 许可范围内，仅供随本插件使用。
