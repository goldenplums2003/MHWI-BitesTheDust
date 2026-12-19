# 撤回独立版：挪走 BitesTheDust.dll，把 _plugins_off\btd-0.2-deps 里的 mhw-rng / mhw-tas / mhw-overlay 挪回 plugins。
# 游戏关着时运行。BitesTheDust.ini / .log 留在原处。
$ErrorActionPreference = 'Stop'
$game = 'D:\steam\steamapps\common\Monster Hunter World'
if (Get-Process MonsterHunterWorld -ErrorAction SilentlyContinue | Where-Object { $_.Threads.Count -gt 0 }) {
    throw '游戏还开着，先退出游戏'
}
$plugins = Join-Path $game 'nativePC\plugins'
$off = Join-Path $game '_plugins_off\btd-0.2-deps'
$dll = Join-Path $plugins 'BitesTheDust.dll'
if (Test-Path $dll) {
    $park = Join-Path $game '_plugins_off\BitesTheDust.dll'
    Move-Item $dll $park -Force
    '已挪走 BitesTheDust.dll'
}
if (Test-Path $off) {
    Get-ChildItem $off | ForEach-Object {
        $dst = Join-Path $plugins $_.Name
        if (Test-Path $dst) { "跳过 $($_.Name)（plugins 里已有）"; return }
        Move-Item $_.FullName $dst
        "已挪回 $($_.Name)"
    }
}
