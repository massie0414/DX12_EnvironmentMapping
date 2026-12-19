// 環境マッピングを施すオブジェクトのピクセルシェーダー
//
//   モード 0: 鏡面反射        reflect() で求めた反射ベクトルでキューブマップを参照
//   モード 1: 屈折            refract() で求めた屈折ベクトルでキューブマップを参照
//   モード 2: フレネル(ガラス) 反射と屈折を Schlick 近似のフレネル項で合成し、
//                             RGB ごとに屈折率をずらして色収差(分散)も表現
//   モード 3: 粗い金属        粗さに応じてミップレベルを上げて参照し、ぼやけた反射を表現

#include "Common.hlsli"

struct PSInput
{
    float4 position  : SV_Position;
    float3 positionW : TEXCOORD0;
    float3 normalW   : TEXCOORD1;
};

float3 SampleEnv(float3 dir)
{
    return gEnvMap.Sample(gSampler, dir).rgb;
}

// Schlick のフレネル近似
float3 FresnelSchlick(float3 f0, float cosTheta)
{
    return f0 + (1.0 - f0) * pow(1.0 - cosTheta, 5.0);
}

float4 main(PSInput input) : SV_Target
{
    float3 N = normalize(input.normalW);
    float3 I = normalize(input.positionW - gCameraPos); // カメラ → 表面 (入射方向)
    float cosTheta = saturate(dot(-I, N));

    float3 color;

    if (gMode == 0)
    {
        // ---- 鏡面反射 ----
        float3 R = reflect(I, N);
        color = SampleEnv(R) * gBaseColor.rgb;
    }
    else if (gMode == 1)
    {
        // ---- 屈折 ----
        float3 T = refract(I, N, 1.0 / gEta);
        color = SampleEnv(T) * gBaseColor.rgb;
    }
    else if (gMode == 2)
    {
        // ---- フレネル(反射 + 屈折 + 色収差) ----
        float3 R = reflect(I, N);
        float3 reflection = SampleEnv(R);

        const float dispersion = 0.02;
        float3 refraction;
        refraction.r = SampleEnv(refract(I, N, 1.0 / (gEta - dispersion))).r;
        refraction.g = SampleEnv(refract(I, N, 1.0 / gEta)).g;
        refraction.b = SampleEnv(refract(I, N, 1.0 / (gEta + dispersion))).b;

        float f0 = (gEta - 1.0) / (gEta + 1.0);
        f0 *= f0;
        float3 F = FresnelSchlick(f0.xxx, cosTheta);

        color = lerp(refraction * gBaseColor.rgb, reflection, F);
    }
    else
    {
        // ---- 粗い金属(金) ----
        uint width, height, mipCount;
        gEnvMap.GetDimensions(0, width, height, mipCount);

        float roughness = gBaseColor.a;
        float lod = roughness * (float)(mipCount - 1);

        float3 R = reflect(I, N);
        float3 env = gEnvMap.SampleLevel(gSampler, R, lod).rgb;

        const float3 goldF0 = float3(1.00, 0.71, 0.29);
        color = env * FresnelSchlick(goldF0, cosTheta);
    }

    return float4(color, 1.0);
}
