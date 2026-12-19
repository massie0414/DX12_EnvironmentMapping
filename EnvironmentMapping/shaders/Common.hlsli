// 全シェーダー共通の定義
// C++ 側の DrawConstants 構造体 (src/main.cpp) とレイアウトを一致させること。

cbuffer DrawConstants : register(b0)
{
    float4x4 gWorld;        // ワールド行列
    float4x4 gViewProj;     // ビュー × プロジェクション
    float4x4 gInvViewProj;  // (ビュー × プロジェクション) の逆行列 (スカイボックス用)
    float3   gCameraPos;    // カメラのワールド座標
    float    gTime;         // 経過時間 [秒]
    float4   gBaseColor;    // rgb: 色味, a: 粗さ (0 = 鏡面, 1 = 最もぼやける)
    uint     gMode;         // 0: 反射, 1: 屈折, 2: フレネル(ガラス), 3: 粗い金属
    float    gEta;          // 屈折率 (空気 → 物体)
    float2   gPadding;
};

TextureCube  gEnvMap  : register(t0); // 環境キューブマップ
SamplerState gSampler : register(s0); // トライリニア / クランプ
