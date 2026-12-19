// スカイボックスピクセルシェーダー
// 画面上の各ピクセルについてカメラからの視線方向を復元し、キューブマップを参照する。

#include "Common.hlsli"

struct PSInput
{
    float4 position : SV_Position;
    float2 ndc      : TEXCOORD0;
};

float4 main(PSInput input) : SV_Target
{
    // 遠クリップ面上の点をワールド空間へ逆変換し、カメラ位置との差を視線方向とする
    float4 worldPos = mul(float4(input.ndc, 1.0, 1.0), gInvViewProj);
    float3 dir = normalize(worldPos.xyz / worldPos.w - gCameraPos);

    float3 color = gEnvMap.SampleLevel(gSampler, dir, 0).rgb;
    return float4(color, 1.0);
}
