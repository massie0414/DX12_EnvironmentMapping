// スカイボックス頂点シェーダー
// 頂点バッファを使わず、SV_VertexID から画面全体を覆う 1 枚の三角形を生成する。

#include "Common.hlsli"

struct VSOutput
{
    float4 position : SV_Position;
    float2 ndc      : TEXCOORD0; // 正規化デバイス座標 (-1..1)
};

VSOutput main(uint vertexId : SV_VertexID)
{
    // id = 0,1,2 → uv = (0,0), (2,0), (0,2)
    float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);

    VSOutput output;
    output.position = float4(ndc, 1.0, 1.0); // 遠クリップ面上
    output.ndc = ndc;
    return output;
}
