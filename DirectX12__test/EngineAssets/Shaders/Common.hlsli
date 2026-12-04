#ifndef ___COMMON_HLSLI___
#define ___COMMON_HLSLI___

cbuffer Frame : register(b0)
{
    float4x4 viewProj;
    float4 cameraPos;
}
cbuffer Object : register(b1)
{
    float4x4 world;
    // エンティティごとに色を寄せる(被弾の点滅など)。rgb が寄せる色、a が強さ(0 で無効)
    float4 objectTint;
}

// 最終的な色を objectTint の色へ寄せる。a が 0 なら何もしない
float3 ApplyObjectTint(float3 c)
{
    return lerp(c, objectTint.rgb, objectTint.a);
}

struct VSInput
{
    float3 pos : POSITION;
    float3 normal : NORMAL;
    float4 col : COLOR;
    float2 uv : TEXCOORD;
    float3 tangent : TANGENT;
    uint4 boneIndices : BLENDINDICES;
    float4 boneWeights : BLENDWEIGHT;
};

struct PSInput
{
    float4 pos : SV_POSITION;
    float3 normal : NORMAL;
    float3 worldPos : TEXCOORD1;
    float4 col : COLOR;
    float2 uv : TEXCOORD;
    float3 tangent : TANGENT;
};

#endif // ___COMMON_HLSLI___