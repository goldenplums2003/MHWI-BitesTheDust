# MHWI-BitesTheDust バイツァ・ダスト

[中文](README.md) | [English](README_EN.md)

『モンスターハンターワールド：アイスボーン』（PC 版 15.23.00、DX11）用の巻き戻しプラグインです。ホットキーを押している間は画面が逆再生され、離すと画面の時点からゲームが再開します。

## 機能

- 押している間、最大 10 秒を 1.75 倍速で巻き戻します（どちらも ini で変更可能）。離すと最寄りの巻き戻し地点から再開します。
- 4 種類のスタイル（Delete で切り替え）：
  - デフォルト：色褪せとビネット、右下に巻き戻しアイコン。
  - エフェクトなし：効果なし。
  - バイツァ・ダスト：ピンクと紫の二色、ネガフラッシュ、衝撃波。オープニング素材を置いた場合、押すとまず画面が止まって素材の映像が流れ、その後に巻き戻しが始まります。
  - マンダム：漫画のスクリーントーンと墨線。右下の文字盤の秒針が、巻き戻した秒数に合わせて逆回転します。
- 画面上部に常に透かしを表示します（プラグイン名、バージョン、このクエストでの巻き戻し回数）。透かしを描画できない場合は巻き戻しできません。
- オンラインでは無効：クエスト中にほかのプレイヤーを検出すると、そのクエストでは巻き戻しできなくなります。
- 表示言語は中国語・英語・日本語。
- mhw-tas、mhw-rng、mhw-overlay は不要です。巻き戻しエンジンは mhw-tas（MIT）から移植しています。

## インストール

1. [Stracker's Loader](https://www.nexusmods.com/monsterhunterworld/mods/1982) を導入します（ゲームフォルダに `dinput8.dll` と `loader.dll`）。
2. [Performance Booster and Plugin Extender](https://www.nexusmods.com/monsterhunterworld/mods/3473)（15.23 版）を導入します（`nativePC\plugins` に `!CRCBypass.dll`）。
3. Release のアーカイブをゲームフォルダに展開します。中身は次のとおりです：
   - `winmm.dll`（ゲームフォルダ）
   - `nativePC\plugins\BitesTheDust.dll`
   - `nativePC\plugins\BitesTheDust\`：バイツァ・ダストのオープニング映像と巻き戻し音声

`winmm.dll` はこのプラグインのプリローダーです。起動時に Stracker's Loader を早めに読み込み、ゲームがメモリアロケータを初期化する前に巻き戻しエンジンがフックを仕掛けられるようにします。同じく `winmm.dll` を使う MOD（SharpPluginLoader など）とは併用できません。

## 使い方

- クエスト開始から 1.5 秒後に記録が始まります。
- 巻き戻し：キーボードは Backspace、コントローラーは R1+R2 を押し続けます。離すと再開します。
- スタイル切り替え：Delete。
- 設定：`nativePC\plugins\BitesTheDust.ini`（初回起動時に生成、保存後 2 秒以内に反映）。
- ログ：`nativePC\plugins\BitesTheDust.log`。

### 素材の差し替え（任意）

- バイツァ・ダストのオープニング素材は `nativePC\plugins\BitesTheDust\` にあります。同名のファイルで差し替えられます：
  - `bites_the_dust.mp4`：グリーンバックで撮影した映像。実行時にグリーンバックを抜き、止まった画面に重ねます。映像の音声は ini の `clip_audio=0` で消せます。
  - `bites_the_dust.mp3`：巻き戻し中に再生されます。
- 効果音の差し替え：`nativePC\plugins\BitesTheDust\sounds\` に同名の WAV を置きます。対象は `btd_start`、`btd_loop`、`btd_end`、`mandom_start`、`mandom_tick`、`mandom_tock`、`mandom_end`。

## 注意

- 巻き戻るのはゲーム本体の状態だけです。ほかのプラグイン（Better-IN-Q など）の状態は巻き戻りません。
- 最初の巻き戻し地点で約 420 MB のメモリを使います。ini の `memory_mb` は既定 768、最小 512。
- 巻き戻し地点を記録するたびに約 35 ミリ秒止まります（既定では 60 フレームごと）。
- DX12 モードでは使えません。

## ビルド

[w64devkit](https://github.com/skeeto/w64devkit)（MinGW-w64、静的リンク）が必要です。

```sh
bash build.sh             # out/BitesTheDust.dll をビルド
bash build.sh test        # ビルドしてオフラインテストを実行
sh preloader/build.sh     # preloader/out/winmm.dll をビルド
python -I tools/make_zip.py  # 配布用 out/MHWI-BitesTheDust-v*.zip を作成（assets/ の素材を同梱）
```

ビルドしたものはそのままゲームに導入することもできます（ゲームを終了した状態で PowerShell から実行）。DLL、プリローダー、素材をまとめて導入し、ゲームフォルダに既存の `winmm.dll` があれば先にバックアップします。

```powershell
tools\install-standalone.ps1 -Game 'D:\SteamLibrary\steamapps\common\Monster Hunter World'
```

ローカルのパスは `build.local.sh`（リポジトリには含めない）に書きます。なければ既定値を使います：

```sh
W64DEVKIT=/d/w64devkit         # w64devkit のフォルダ
FFMPEG=/path/to/ffmpeg.exe     # テスト用のグリーンバック映像を生成。なければオープニングのテストを省略
MHW_IMG=/path/to/mhw_1523.img  # 復号した 15.23 のゲームイメージ。なければイメージテストを省略
```

## 構成

| パス | 内容 |
| --- | --- |
| `assets/` | バイツァ・ダストのオープニング映像と巻き戻し音声（作者制作） |
| `src/` | プラグイン本体：巻き戻しの流れ、描画フック、逆再生、UI、効果音、オープニング素材 |
| `engine/` | 巻き戻しエンジン（mhw-tas から移植。変更点は `engine/SOURCE.md`） |
| `preloader/` | `winmm.dll` プリローダー |
| `test/` | オフラインテスト：偽エンジンと実際の D3D11 デバイスで一連の流れを実行し、スクリーンショットと効果音を `out/test/shots` に出力 |
| `tools/` | 開発用のインストール／アンインストールスクリプト |
| `docs/` | クラッシュ解析の記録 |

## クレジット

- [Miraboreasyu/mhw-tas](https://github.com/Miraboreasyu/mhw-tas)：巻き戻しエンジン（MIT、`engine/LICENSE` を参照）
- [Miraboreasyu/mhw-rng](https://github.com/Miraboreasyu/mhw-rng)：ゲーム構造のアドレス
- Stracker's Loader、Performance Booster and Plugin Extender

## ライセンス

コードは MIT（[LICENSE](LICENSE) を参照）。`engine/` フォルダには `engine/LICENSE` も適用されます。

`assets/` の映像と音声は作者本人が制作したもので、MIT ライセンスの対象外です。本プラグインと一緒に使う場合に限り利用できます。
