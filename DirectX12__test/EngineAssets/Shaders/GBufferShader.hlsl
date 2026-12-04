#include "Common.hlsli"

Texture2D g_Texture : register(t0);
Texture2D g_Normal  : register(t2);
Texture2D g_Metal   : register(t3);
Texture2D g_Rough :   register(t4);
Texture2D g_Emissive  : register(t7);
Texture2D g_Occlusion : register(t9);
SamplerState g_Sampler : register(s0);

#include "MaterialCB.hlsli"

struct GbufferOutput
{
    float4 albedo   : SV_TARGET0; // rgb : albedo 
    float4 normal   : SV_TARGET1; // rgb : encode(N)
    float4 orm      : SV_TARGET2; // r : metallic, g : roughness, b : occlusion
    float4 emissive : SV_TARGET3; // rgb : emissive
};

GbufferOutput GBufferPS(PSInput input)
{
    GbufferOutput o;
    
    float3 albedo = input.col.rgb * g_Texture.Sample(g_Sampler, input.uv).rgb;
    
    float3 N = normalize(input.normal);
    if(mapFlags.x > 0.5f)
    {
        float3 T = normalize(input.tangent);
        T = normalize(T - N * dot(N, T));
        float3 B = cross(N, T);
        float3 nTex = g_Normal.Sample(g_Sampler, input.uv).rgb * 2.0f - 1.0f;
        N = normalize(mul(nTex, float3x3(T, B, N)));
    }
    
    // glTF 仕様どおり、テクスチャがあれば係数を乗算する（無ければ係数そのもの）
    float m = (mapFlags.y > 0.5f) ? g_Metal.Sample(g_Sampler, input.uv).r * metallic : metallic;
    float r = (mapFlags.z > 0.5f) ? g_Rough.Sample(g_Sampler, input.uv).r * roughness : roughness;
    
    float ao = (pbrParams.y > 0.5f) ? g_Occlusion.Sample(g_Sampler, input.uv).r : 1.0f;

    float3 emissive = emissiveColor.rgb * pbrParams.z;
    if (pbrParams.x > 0.5f)
        emissive *= g_Emissive.Sample(g_Sampler, input.uv).rgb;

    o.albedo   = float4(ApplyObjectTint(albedo), input.col.a);
    o.normal   = float4(N * 0.5f + 0.5f, 0.0f);
    o.orm      = float4(m, r, ao, 0.0f);
    // 寄せた色は少し光らせる(暗い場所でも点滅が見えるように)
    o.emissive = float4(emissive + objectTint.rgb * objectTint.a * 0.5f, 1.0f);
    return o;
}