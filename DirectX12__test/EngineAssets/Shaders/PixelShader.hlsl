#include "Common.hlsli"
#include "Lighting.hlsli"
#include "MaterialCB.hlsli"

Texture2D g_Texture : register(t0);
Texture2D g_Shadow : register(t6);
SamplerState g_Sampler : register(s0);
SamplerComparisonState g_ShadowSampler : register(s2);

float ShadowFactor(float3 worldPos)
{
    if (shadowParams.y < 0.5f) return 1.0f;

    float4 lp = mul(float4(worldPos, 1.0f), lightviewproj);
    lp.xyz /= lp.w;
    float2 uv = lp.xy * float2(0.5f, -0.5f) + 0.5f;
    if (uv.x < 0 || uv.x > 1 || uv.y < 0 || uv.y > 1) return 1.0f;

    float depth = lp.z - shadowParams.x;
    float sum = 0.0f;
    float texel = 1.0f / shadowParams.z;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    [unroll]
        for (int x = -1; x <= 1; ++x)
            sum += g_Shadow.SampleCmpLevelZero(g_ShadowSampler, uv + float2(x, y) * texel, depth);
    return sum / 9.0f;
}

// ACES Filmic Tone Mapping Curve
float3 ACESFilm(float3 x)
{
    float a = 2.51f;
    float b = 0.03f;
    float c = 2.43f;
    float d = 0.59f;
    float e = 0.14f;
    return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float GetLuminance(float3 c)
{
    return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

float4 BasicPS(PSInput input) : SV_TARGET
{
    float4 texcolor = g_Texture.Sample(g_Sampler, input.uv);
    clip(faceParam.y * input.col.a - 0.05f);

    float3 baseColor = input.col.rgb * texcolor.rgb * basecolor.rgb;
    float3 N = normalize(input.normal);

    // Orthonormal TBN basis の構築
    float3 dPdx = ddx(input.worldPos);
    float3 dPdy = ddy(input.worldPos);
    float2 dUVdx = ddx(input.uv);
    float2 dUVdy = ddy(input.uv);
    float det = dUVdx.x * dUVdy.y - dUVdx.y * dUVdy.x;

    float3 T, B;
    if (abs(det) > 1e-6f)
    {
        T = normalize((dPdx * dUVdy.y - dPdy * dUVdx.y) / det);
        T = normalize(T - N * dot(N, T));
        B = normalize(cross(N, T));
    }
    else
    {
        T = normalize(input.tangent);
        T = normalize(T - N * dot(N, T));
        B = normalize(cross(N, T));
    }

    // テクスチャの明度勾配から立体的な凹凸法線をリアルタイム生成 (Auto-Bump)
    float2 dUV = max(fwidth(input.uv), float2(1.0f / 1024.0f, 1.0f / 1024.0f));
    float hR = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv + float2(dUV.x, 0), 0).rgb);
    float hL = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv - float2(dUV.x, 0), 0).rgb);
    float hU = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv + float2(0, dUV.y), 0).rgb);
    float hD = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv - float2(0, dUV.y), 0).rgb);

    float dX = (hR - hL) * 1.5f;
    float dY = (hU - hD) * 1.5f;
    float3 nBump = normalize(float3(-dX, -dY, 1.0f));
    N = normalize(mul(nBump, float3x3(T, B, N)));

    float3 V = normalize(cameraPos.xyz - input.worldPos);
    float shadow = ShadowFactor(input.worldPos);

    // 物理的な粗さ・スペキュラ指数
    float r = clamp(roughness, 0.15f, 0.95f);
    float shininess = lerp(96.0f, 6.0f, r);
    float fresnel = pow(1.0f - saturate(dot(N, V)), 3.0f);

    float3 diffuse = 0.0f;
    float3 specular = 0.0f;
    const int count = (int)lightCount.x;
    for (int i = 0; i < count; ++i)
    {
        float3 l;
        float atten;
        ComputeLight(lights[i], input.worldPos, l, atten);
        if (atten <= 1e-3f) continue;

        float s = (i == 0) ? shadow : 1.0f;
        float ndotl = saturate(dot(N, l));

        // 半球拡散ライティング
        diffuse += lights[i].color.rgb * baseColor * ndotl * atten * s;

        // Blinn-Phong スペキュラハイライト
        float3 H = normalize(l + V);
        float ndoth = saturate(dot(N, H));
        float spec = pow(ndoth, shininess) * (1.0f - r * 0.5f);
        specular += lights[i].color.rgb * spec * ndotl * atten * s;
    }

    // キャビティ・アンビエントオクルージョン
    float lum = GetLuminance(baseColor);
    float cavity = saturate(pow(lum, 0.40f) * 1.2f);

    // 半球環境光 (スカイ / グラウンド)
    float hemiFactor = saturate(N.y * 0.5f + 0.5f);
    float3 skyAmb = ambientColor.rgb * float3(0.9f, 1.0f, 1.15f);
    float3 gndAmb = ambientColor.rgb * float3(0.35f, 0.30f, 0.25f);
    float3 envAmbient = lerp(gndAmb, skyAmb, hemiFactor) * baseColor * cavity;

    // リムライト
    float3 rim = ambientColor.rgb * fresnel * 0.35f;

    float3 color = diffuse + specular + envAmbient + rim;

    // ACES Filmic Tone Mapping
    color = ACESFilm(color * 1.12f);

    return float4(ApplyObjectTint(color), input.col.a * texcolor.a * basecolor.a);
}

float4 WireFramePS(PSInput input) : SV_Target
{
    return float4(0, 0, 0, 1);
}

float4 unlitPS(PSInput input) : SV_Target
{
    float4 texcolor = g_Texture.Sample(g_Sampler, input.uv);
    clip(faceParam.y * input.col.a - 0.05f);
    return float4(ApplyObjectTint(texcolor.rgb * basecolor.rgb),
        texcolor.a * input.col.a * faceParam.y * basecolor.a);
}
