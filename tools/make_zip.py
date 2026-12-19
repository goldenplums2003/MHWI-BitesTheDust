"""打发布包 out/MHWI-BitesTheDust-v<版本>.zip，解压到游戏根目录即可。

内容：winmm.dll（预加载器，游戏根目录）、nativePC/plugins/BitesTheDust.dll。
以及 assets/BitesTheDust/ 下的素材（放进 nativePC/plugins/BitesTheDust/），加 --no-assets 不带。

先跑 `bash build.sh` 和 `sh preloader/build.sh`。用法：python -I tools/make_zip.py [--no-assets]
"""
import pathlib
import re
import sys
import zipfile

root = pathlib.Path(__file__).resolve().parent.parent
version = re.search(r'kVersion = "([^"]+)"', (root / "src" / "btd_core.h").read_text(encoding="utf-8")).group(1)
files = [
    (root / "preloader" / "out" / "winmm.dll", "winmm.dll"),
    (root / "out" / "BitesTheDust.dll", "nativePC/plugins/BitesTheDust.dll"),
]
if "--no-assets" not in sys.argv[1:]:
    assets = root / "assets" / "BitesTheDust"
    files += [(p, f"nativePC/plugins/BitesTheDust/{p.name}") for p in sorted(assets.glob("*")) if p.is_file()]
missing = [str(p) for p, _ in files if not p.is_file()]
if missing:
    sys.exit("缺少：" + "、".join(missing))
out = root / "out" / f"MHWI-BitesTheDust-v{version}.zip"
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for p, name in files:
        z.write(p, name)
for p, name in files:
    print(f"  {name}  {p.stat().st_size} 字节")
print(f"{out}  {out.stat().st_size} 字节")
