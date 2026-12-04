#include "Common.hlsli"
#include "Lighting.hlsli"
#include "BRDF.hlsli"

Texture2D g_Texture : register(t0);
Texture2D g_Normal : register(t2);
Texture2D g_Metal : register(t3);
Texture2D g_Rough : register(t4);
Texture2D g_Env : register(t5);
Texture2D g_Shadow : register(t6);
Texture2D g_Emissive : register(t7);
Texture2D g_Occlusion : register(t9);
SamplerState g_Sampler : register(s0);
SamplerComparisonState g_ShadowSampler : register(s2);

float ShadowFactor(float3 worldPos)
{
    if (shadowParams.y < 0.5f)
        return 1.0f; // 影無効

    float4 lp = mul(float4(worldPos, 1.0f), lightviewproj);
    lp.xyz /= lp.w; // orthoならw=1
    float2 uv = lp.xy * float2(0.5f, -0.5f) + 0.5f; // NDC→UV(y反転)
    if (uv.x < 0 || uv.x > 1 || uv.y < 0 || uv.y > 1)
        return 1.0f;

    float depth = lp.z - shadowParams.x; // bias
    // 3x3 PCF
    float sum = 0;
    float texel = 1.0f / shadowParams.z;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    [unroll]
        for (int x = -1; x <= 1; ++x)
            sum += g_Shadow.SampleCmpLevelZero(g_ShadowSampler, uv + float2(x, y) * texel, depth);
    return sum / 9.0f;
}

static const float PI2 = 6.283185307179586476925286766559f;

float2 DirToEquirect(float3 d)
{
    // スカイボックス(SkyBoxShader.hlsl)と同じ向きに揃えること
    return float2(atan2(d.z, d.x) / PI2 + 0.5f,
                  acos(clamp(d.y, -1, 1)) / 3.1415926535897932384626433832795f);
}

// ACES Filmic Tone Mapping Curve (Academy Color Encoding System / UE5 & Cinematic standard)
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

#include "MaterialCB.hlsli"

float4 PbrPS(PSInput input) : SV_TARGET
{
    float4 texSample = g_Texture.Sample(g_Sampler, input.uv);

    // 不透明度は「マテリアルの表示/非表示(faceParam.y)」と「ベースカラーのα」の両方を見る
    float alpha = faceParam.y * basecolor.a * texSample.a;
    clip(alpha - 0.05f);

    // ベースカラーは頂点色・テクスチャに掛ける(白 = 素材そのまま)
    float3 albedo = input.col.rgb * texSample.rgb * basecolor.rgb;

    // ---- 法線基底(Orthonormal TBN)の構築 ----
    float3 N = normalize(input.normal);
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

    // キャラクター材質（SSS、髪/布シーン、顔フラグのいずれかが有効）かどうか
    bool isCharacterMat = (sssParams.x > 0.0f || sssParams.w > 0.0f || faceParam.x > 0.5f);

    if (mapFlags.x > 0.5f)
    {
        // 手動法線マップの適用
        float3 nTex = g_Normal.Sample(g_Sampler, input.uv).rgb * 2.0f - 1.0f;
        nTex.xy *= 1.45f; // 法線バンプ・凹凸感の強化
        nTex = normalize(nTex);
        float3x3 TBN = float3x3(T, B, N);
        N = normalize(mul(nTex, TBN));
    }
    else if (!isCharacterMat)
    {
        // ---- リアルタイム・プロシージャル法線バンプ復元 (Auto-Bump Relief) ----
        // 背景・ステージ・小道具などキャラクター以外のモデルにのみ自動バンプを適用し、
        // キャラクターの顔や肌・髪がザラつくのを防ぐ
        float2 dUV = max(fwidth(input.uv), float2(1.0f / 1024.0f, 1.0f / 1024.0f));
        float hR = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv + float2(dUV.x, 0), 0).rgb);
        float hL = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv - float2(dUV.x, 0), 0).rgb);
        float hU = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv + float2(0, dUV.y), 0).rgb);
        float hD = GetLuminance(g_Texture.SampleLevel(g_Sampler, input.uv - float2(0, dUV.y), 0).rgb);

        float dX = (hR - hL) * 1.65f;
        float dY = (hU - hD) * 1.65f;
        float3 nBump = normalize(float3(-dX, -dY, 1.0f));
        float3x3 TBN = float3x3(T, B, N);
        N = normalize(mul(nBump, TBN));

        // 微小サーフェスマイクロテクスチャ (金属のヘアライン傷・布の起毛・微細な凹凸感)
        float2 microUV = input.uv * 160.0f;
        float microNoise = (frac(sin(dot(floor(microUV), float2(12.9898f, 78.233f))) * 43758.5453f) - 0.5f) * 0.045f;
        N = normalize(N + (T + B) * microNoise);
    }

    // --- 布(起毛): Charlie近似シーン用微小粗さの法線揺らぎ ---
    if (sssParams.w > 0.0f && sssParams.x <= 0.0f)
    {
        float2 fuv = input.uv * 320.0f;
        float n1 = frac(sin(dot(floor(fuv), float2(12.9898f, 78.233f))) * 43758.5453f);
        float n2 = frac(sin(dot(floor(fuv.yx), float2(39.3468f, 11.135f))) * 24634.6345f);
        N = normalize(N + (T * (n1 - 0.5f) + B * (n2 - 0.5f)) * 0.05f);
    }

    // ---- 物理マテリアルパラメータの適応・推論 ----
    float lum = GetLuminance(albedo);
    float maxC = max(albedo.r, max(albedo.g, albedo.b));
    float minC = min(albedo.r, min(albedo.g, albedo.b));
    float sat = (maxC > 1e-4f) ? ((maxC - minC) / maxC) : 0.0f;

    // キャラクターの金髪や肌を金属と誤認しないよう、isCharacterMat が false のときのみ推論する
    bool isGold = !isCharacterMat && (albedo.r > albedo.b + 0.14f && albedo.g > albedo.b + 0.06f && lum > 0.35f);
    bool isSteel = !isCharacterMat && (sat < 0.12f && lum > 0.40f && lum < 0.96f);
    float inferredMetal = (isGold || isSteel) ? 0.85f : 0.0f;
    float inferredRough = lerp(0.65f, 0.30f, inferredMetal);
    if (sssParams.x > 0.0f) inferredRough = 0.56f; // 人肌は自然なしっとりマット

    float m = (mapFlags.y > 0.5f) ? g_Metal.Sample(g_Sampler, input.uv).r * metallic : max(metallic, inferredMetal * 0.70f);
    float r = (mapFlags.z > 0.5f) ? g_Rough.Sample(g_Sampler, input.uv).r * roughness : clamp(roughness * inferredRough, 0.16f, 0.94f);

    // テクスチャの谷間・深いくぼみに対するキャビティアンビエントオクルージョン
    float cavity = saturate(pow(lum, 0.40f) * 1.25f);
    float ao = (pbrParams.y > 0.5f) ? g_Occlusion.Sample(g_Sampler, input.uv).r : cavity;

    float3 V = normalize(cameraPos.xyz - input.worldPos);
    float3 color = 0;
    float shadow = ShadowFactor(input.worldPos);
    for (int i = 0; i < (int) lightCount.x; ++i)
    {
        float3 L;
        float atten;
        ComputeLight(lights[i], input.worldPos, L, atten);
        if (atten <= 1e-3f) continue;
        float s = (i == 0) ? shadow : 1.0f;

        float3 direct;
        
        // ---- 布 BRDF ---- //
        if (sssParams.w > 0.0f)
        {
            float3 sheenCol = sssParams.w * float3(1.0f, 1.0f, 1.0f);
            direct = ClothBRDF(albedo, sheenCol, r, N, V, L, lights[i].color.rgb);
        }
        else
        {
            direct = CookTorrance(albedo, m, r, N, V, L, lights[i].color.rgb);
        }

        // --- 肌: 血液の温かみと透過を持つ物理ベースSSS ---
        if (sssParams.x > 0.0f)
        {
            float w = max(sssParams.y, 0.25f);
            float wrap = saturate((dot(N, L) + w) / (1.0f + w));
            // 明暗境界（ターミネーター）に散乱する温かい血液散乱
            float scatter = wrap * (1.0f - wrap) * 4.2f;
            float3 sssDiff = albedo * lights[i].color.rgb
                           * (wrap + scatter * sssColor.rgb);

            // 逆光透過(耳・指先・首筋が赤く抜ける)
            float3 backL = normalize(-L + N * 0.35f);
            float trans = pow(saturate(dot(V, backL)), 4.0f) * sssParams.z;

            direct = lerp(direct, sssDiff, sssParams.x)
                   + albedo * sssColor.rgb * trans * lights[i].color.rgb;
        }

        color += direct * atten * s;
    }
    
    // ---- IBL 環境反射 (スカイ/グラウンド半球物理反射) ----
    float3 R = reflect(-V, N);
    float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), albedo, m);
    float ndotv = saturate(dot(N, V));
    float2 dfg = EnvBRDFApprox(r, ndotv);

    if (mapFlags.w > 0.0f)
    {
        float maxMip = mapFlags.w;
        float3 prefiltered = g_Env.SampleLevel(g_Sampler, DirToEquirect(R), r * max(maxMip - 2.0f, 0.0f)).rgb;
        float3 specularIBL = prefiltered * (F0 * dfg.x + dfg.y);

        float3 irradiance = g_Env.SampleLevel(g_Sampler, DirToEquirect(N), maxMip).rgb;
        float3 kD = (1.0f - F0) * (1.0f - m);
        float3 diffuseIBL = irradiance * albedo * kD;

        color += (diffuseIBL + specularIBL) * ao * lightCount.y;
    }
    else
    {
        // 環境キューブマップが無い場合でも、半球スカイ・グラウンドの物理光で金属が輝く
        float hemiFactor = saturate(R.y * 0.5f + 0.5f);
        float3 skyColor = lerp(ambientColor.rgb * 0.85f, float3(0.60f, 0.75f, 0.98f) * (ambientColor.rgb * 1.5f + 0.45f), hemiFactor);
        float3 groundColor = float3(0.20f, 0.16f, 0.12f) * (ambientColor.rgb + 0.1f);

        float3 envIrradiance = lerp(groundColor, skyColor, saturate(N.y * 0.5f + 0.5f));
        float3 specularIBL = lerp(groundColor, skyColor, hemiFactor) * (F0 * dfg.x + dfg.y) * pow(saturate(1.0f - r), 1.35f) * 1.4f;
        float3 kD = (1.0f - F0) * (1.0f - m);
        float3 diffuseIBL = envIrradiance * albedo * kD;

        color += (diffuseIBL + specularIBL) * ao;
    }

    float3 emissive = emissiveColor.rgb * pbrParams.z;
    if (pbrParams.x > 0.5f)
        emissive *= g_Emissive.Sample(g_Sampler, input.uv).rgb;
    color += emissive;

    // ---- リアル大気フォグ（距離＆高度フォグ） ----
    float camDist = length(cameraPos.xyz - input.worldPos);
    float distFog = saturate((camDist - 15.0f) / 75.0f);
    distFog = distFog * distFog; // なめらかな二乗フォールオフ
    float heightFog = saturate((20.0f - input.worldPos.y) / 18.0f);
    float fogFactor = saturate(distFog * 0.75f * (0.4f + 0.6f * heightFog));
    float3 skyTint = float3(0.65f, 0.78f, 0.92f); // 澄んだ青空の大気光散乱
    float3 fogColor = lerp(ambientColor.rgb * 1.6f, skyTint, 0.45f);
    color = lerp(color, fogColor, fogFactor);

    // ---- ACES Filmic Tone Mapping (ハイエンド映画・ゲーム水準のダイナミックレンジ圧縮) ----
    color = ACESFilm(color * 1.12f);

    return float4(ApplyObjectTint(color), input.col.a);
}
