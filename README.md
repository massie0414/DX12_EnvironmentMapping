# DX12_EnvironmentMapping

DirectX 12 で **環境マッピング (Environment Mapping / Cube Mapping)** を行うサンプルプログラムです。
外部ライブラリや画像ファイルを使わず、キューブマップもプログラム内でプロシージャル生成しているので、ソリューションを開いてそのままビルド・実行できます。

![鏡面反射](docs/screenshot_reflection.png)
![粗い金属](docs/screenshot_gold.png)

## 機能

- **プロシージャルなキューブマップ生成**
  空のグラデーション、太陽、窓の明かりが灯るビル群、市松模様の地面を CPU で 6 面 × 512px に描き、ミップマップ (リニア空間で 2x2 ボックスフィルタ) まで生成して GPU にアップロードします。
- **スカイボックス**
  頂点バッファを使わずにフルスクリーン三角形を描き、逆ビュープロジェクション行列で各ピクセルの視線方向を復元してキューブマップを参照します。
- **4 種類の環境マッピング** (球とトーラスに適用)

  | キー | モード | 内容 |
  |---|---|---|
  | `1` | 鏡面反射 | `reflect()` で求めた反射ベクトルでキューブマップを参照 |
  | `2` | 屈折 | `refract()` で求めた屈折ベクトルでキューブマップを参照 |
  | `3` | フレネル + 色収差 (初期モード) | Schlick 近似のフレネル項で反射と屈折を合成。RGB ごとに屈折率をずらして分散を表現 |
  | `4` | 粗い金属 (金) | 粗さに応じてミップレベルを上げて参照 (`SampleLevel`) し、ぼやけた反射を表現 |

## 動作環境

- Windows 10 / 11 (x64)
- DirectX 12 対応 GPU (無い場合は WARP ソフトウェアレンダラーにフォールバック)
- **Visual Studio 2026** (プラットフォームツールセット `v145`)
  - ワークロード「C++ によるデスクトップ開発」
  - Windows 10/11 SDK

## ビルド方法

### Visual Studio から

1. `DX12_EnvironmentMapping.sln` を Visual Studio 2026 で開く
2. 構成 (`Debug` / `Release`)・プラットフォーム `x64` を選択
3. `F5` でビルド & 実行

### コマンドラインから

「Developer PowerShell for VS 2026」などで:

```powershell
msbuild DX12_EnvironmentMapping.sln /p:Configuration=Release /p:Platform=x64
```

実行ファイルは `bin\x64\<構成>\EnvironmentMapping.exe` に出力されます。
シェーダーはビルド時に FXC (Shader Model 5.1) でコンパイルされ、ヘッダーとして実行ファイルに埋め込まれるため、実行時に `.hlsl` / `.cso` ファイルは不要です。

## 操作方法

| 操作 | 内容 |
|---|---|
| マウス左ドラッグ | カメラを回転 |
| マウスホイール | ズーム |
| `1` 〜 `4` | 描画モード切替 |
| `↑` / `↓` | 屈折率を増減 (モード 2, 3) |
| `←` / `→` | 粗さを増減 (モード 4) |
| `Space` | オブジェクトの回転を一時停止 / 再開 |
| `Esc` | 終了 |

現在のモード・屈折率・粗さ・FPS はウィンドウタイトルに表示されます。

## ファイル構成

```
DX12_EnvironmentMapping.sln         ソリューション (Visual Studio 2026)
EnvironmentMapping/
  EnvironmentMapping.vcxproj        プロジェクト (v145 / C++20 / x64)
  src/main.cpp                      D3D12 初期化、キューブマップ生成、メッシュ生成、描画ループ
  shaders/Common.hlsli              定数バッファ・テクスチャ・サンプラーの共通定義
  shaders/SkyboxVS.hlsl             スカイボックス頂点シェーダー (フルスクリーン三角形)
  shaders/SkyboxPS.hlsl             スカイボックスピクセルシェーダー
  shaders/ObjectVS.hlsl             オブジェクト頂点シェーダー
  shaders/ObjectPS.hlsl             環境マッピング (反射 / 屈折 / フレネル / 粗い金属)
docs/                               スクリーンショット
```

## 実装のポイント

- **キューブマップリソース**: `DepthOrArraySize = 6` の `Texture2D` として作成し、`D3D12_SRV_DIMENSION_TEXTURECUBE` の SRV で参照します。各面のサブリソース番号は `mip + face * mipLevels` です。
- **アップロード**: `GetCopyableFootprints` で全 60 サブリソース (6 面 × 10 ミップ) のレイアウトを取得し、1 つのアップロードバッファから `CopyTextureRegion` でコピーしています。
- **ルートシグネチャ**: ルート CBV (`b0`)、SRV ディスクリプタテーブル (`t0`)、静的サンプラー (`s0`, トライリニア / クランプ) の最小構成です。
- **色空間**: キューブマップは `R8G8B8A8_UNORM_SRGB`、バックバッファの RTV も sRGB ビューにして、シェーダー内の計算をリニア空間で行っています。
- **簡略化している点**: 学習用に読みやすさを優先し、毎フレーム GPU の完了を待つ同期方式、頂点/インデックスバッファのアップロードヒープ直置きを採用しています。屈折は表面 1 回のみの近似で、物体内部での 2 回目の屈折は考慮していません。
