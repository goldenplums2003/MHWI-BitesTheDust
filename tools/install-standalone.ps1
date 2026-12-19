# 装败者食尘独立版：BitesTheDust.dll 放进 plugins，旧版用到的 mhw-rng / mhw-tas / mhw-overlay 挪到 _plugins_off\btd-0.2-deps。
# 游戏关着时运行。winmm.dll（预加载器）和 !CRCBypass.dll 保留。撤回：tools\uninstall-standalone.ps1
param([string]$Dll = (Join-Path $PSScriptRoot '..\out\BitesTheDust.dll'))
$ErrorActionPreference = 'Stop'
$game = 'D:\steam\steamapps\common\Monster Hunter World'
if (Get-Process MonsterHunterWorld -ErrorAction SilentlyContinue | Where-Object { $_.Threads.Count -gt 0 }) {
    throw '游戏还开着，先退出游戏'
}
if (-not (Test-Path $Dll)) { throw "找不到 $Dll" }
$plugins = Join-Path $game 'nativePC\plugins'
$off = Join-Path $game '_plugins_off\btd-0.2-deps'
$items = @(
    'mhw_rng.dll', 'mhw_rng.ini', 'mhw_rng.log', 'mhw_rng.prev.log', 'mhw_rng',
    'mhw_tas_boot.dll',
    'mhw_overlay.dll', 'mhw_overlay.ini', 'mhw_overlay.ini.bak-1218', 'mhw_overlay.log'
)
foreach ($rel in $items) {
    $src = Join-Path $plugins $rel
    if (-not (Test-Path $src)) { continue }
    $dst = Join-Path $off $rel
    if (Test-Path $dst) { throw "$dst 已存在，先手动处理" }
    New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
    Move-Item $src $dst
    "已挪走 $rel"
}
$target = Join-Path $plugins 'BitesTheDust.dll'
if (Test-Path $target) {
    $bak = "$target.bak-$(Get-Date -Format 'MMddHHmm')"
    Copy-Item $target $bak
    "旧的 BitesTheDust.dll 备份为 $(Split-Path $bak -Leaf)"
}
Copy-Item $Dll $target -Force
"已装 BitesTheDust.dll（md5 $((Get-FileHash $target -Algorithm MD5).Hash.ToLower())）"
# 素材（败者食尘的开场视频和倒带声）：assets\BitesTheDust 下的文件装到 plugins\BitesTheDust，内容一样就跳过
$assets = Join-Path $PSScriptRoot '..\assets\BitesTheDust'
if (Test-Path $assets) {
    $dstDir = Join-Path $plugins 'BitesTheDust'
    New-Item -ItemType Directory -Force $dstDir | Out-Null
    foreach ($f in Get-ChildItem $assets -File) {
        $dst = Join-Path $dstDir $f.Name
        if ((Test-Path $dst) -and (Get-FileHash $dst).Hash -eq (Get-FileHash $f.FullName).Hash) { continue }
        Copy-Item $f.FullName $dst -Force
        "已装素材 $($f.Name)"
    }
}
