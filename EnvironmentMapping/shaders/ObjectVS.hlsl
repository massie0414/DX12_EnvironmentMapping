// 環境マッピングを施すオブジェクトの頂点シェーダー

#include "Common.hlsli"

struct VSInput
{
    float3 position : POSITION;
    float3 normal   : NORMAL;
};

struct VSOutput
{
    float4 position : SV_Position;
    float3 positionW : TEXCOORD0; // ワールド座標
    float3 normalW   : TEXCOORD1; // ワールド法線
};

VSOutput main(VSInput input)
{
    VSOutput output;
    float4 worldPos = mul(float4(input.position, 1.0), gWorld);
    output.position = mul(worldPos, gViewProj);
    output.positionW = worldPos.xyz;
    // ワールド行列は回転 + 均一スケールのみなので、上 3x3 で法線を変換できる
    output.normalW = mul(input.normal, (float3x3)gWorld);
    return output;
}
