#include "Common.hlsli"
#include "Lighting.hlsli"

Texture2D g_Texture : register(t0);
Texture2D g_Ramp    : register(t1);
Texture2D g_Normal  : register(t2);
Texture2D g_Metal   : register(t3);
Texture2D g_Rough   : register(t4);
Texture2D g_Env     : register(t5);
Texture2D g_Shadow  : register(t6);
Texture2D g_Emissive : register(t7);
Texture2D g_Occlusion : register(t9);
SamplerState g_Sampler : register(s0);
SamplerState g_RampSampler : register(s1);
SamplerComparisonState g_ShadowSampler : register(s2);

#include "MaterialCB.hlsli"

static const float PI  = 3.14159265358979323846f;
static const float PI2 = 6.28318530717958647692f;

// 環境マップ参照用の方向→正距円筒UV変換
float2 DirToEquirect(float3 d)
{
    return float2(atan2(d.z, d.x) / PI2 + 0.5f,
                  acos(clamp(d.y, -1.0f, 1.0f)) / PI);
}

// 3x3 PCF ソフトシャドウ
float ShadowFactor(float3 worldPos)
{
    if (shadowParams.y < 0.5f)
        return 1.0f;
    float4 lp = mul(float4(worldPos, 1.0f), lightviewproj);
    lp.xyz /= lp.w;
    float2 uv = lp.xy * float2(0.5f, -0.5f) + 0.5f;
    if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f)
        return 1.0f;

    float depth = lp.z - shadowParams.x;
    float sum = 0.0f;
    float texel = 1.0f / max(shadowParams.z, 1.0f);
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            sum += g_Shadow.SampleCmpLevelZero(
                g_ShadowSampler, uv + float2(x, y) * texel, depth);
        }
    }
    return sum / 9.0f;
}

// ハイライトのエネルギーを残しつつ暗部と中間調を整えるソフトトーンカーブ
// 1.0 を超える強いスペキュラやリム光はクランプせず残し、後段の HDR ブルームへ渡す
float3 SoftFilmicTonemap(float3 x)
{
    float3 mapped = (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
    float3 excess = max(x - 1.0f, 0.0f) * 0.45f;
    return saturate(mapped) + excess;
}

float4 ToonPS(PSInput input) : SV_TARGET
{
    float4 texSample = g_Texture.Sample(g_Sampler, input.uv);

    // マテリアルの表示/非表示(faceParam.y)とベースカラーα・テクスチャαの合成
    float alpha = faceParam.y * basecolor.a * texSample.a;
    clip(alpha - 0.05f);

    float3 albedo = input.col.rgb * texSample.rgb * basecolor.rgb;
    float lum = dot(albedo, float3(0.2126f, 0.7152f, 0.0722f));

    // ---- 1. 法線と接空間の構築 ----
    float3 N = normalize(input.normal);
    float3 V = normalize(cameraPos.xyz - input.worldPos);

    if (mapFlags.x > 0.5f)
    {
        float3 T = normalize(input.tangent - N * dot(N, input.tangent));
        float3 B = cross(N, T);
        float3 nTex = g_Normal.Sample(g_Sampler, input.uv).rgb * 2.0f - 1.0f;
        N = normalize(mul(nTex, float3x3(T, B, N)));
    }

    // 顔マテリアル(faceParam.x > 0.5)はポリゴンの細かい凹凸による鼻筋や頬の黒ずみを防ぐため、
    // 視線と上方向へ柔らかくブレンドした球面近似法線を作る
    float isFace = step(0.5f, faceParam.x);
    float3 shadingN = normalize(lerp(N, normalize(N * 0.35f + float3(0.0f, 0.40f, 0.0f) + V * 0.45f), isFace * 0.72f));

    // 髪の天使の輪（Kajiya-Kay）用の接線ベクトル（横方向の毛束に直交する縦方向ベクトル）
    float3 hairT = normalize(float3(0.0f, 1.0f, 0.0f) - N * N.y + float3(1e-5f, 0.0f, 0.0f));

    // ---- 2. 質感パラメータの展開 ----
    float m = (mapFlags.y > 0.5f) ? g_Metal.Sample(g_Sampler, input.uv).r * metallic : metallic;
    float r = (mapFlags.z > 0.5f) ? g_Rough.Sample(g_Sampler, input.uv).r * roughness : roughness;
    r = clamp(r, 0.06f, 0.98f);

    float sssStrength = sssParams.x; // 肌・衣装のサブサーフェス強度
    float sssWrap     = sssParams.y; // 光の回り込み幅
    float sssTrans    = sssParams.z; // 逆光透過の強さ
    float sheenOrHair = sssParams.w; // 髪の天使の輪 / 布のベルベット光沢

    // 黒〜濃紺の衣装が真っ黒に潰れないよう、暗部アルベドにわずかな空気感リフトを与える
    float3 liftedAlbedo = max(albedo, float3(0.025f, 0.028f, 0.038f));

    // 影色：肌は血色感のあるピーチコーラル、金髪や明色は彩度を保ったウォームアンバー、暗色は深い群青へ寄せる
    float3 skinShadowTint = albedo * lerp(float3(0.88f, 0.58f, 0.52f), sssColor.rgb, 0.45f);
    float3 warmShadowTint = pow(max(liftedAlbedo, 1e-4f), 0.88f) * float3(0.82f, 0.70f, 0.68f);
    float3 baseShadowCol  = lerp(warmShadowTint, skinShadowTint, saturate(sssStrength * 1.2f));

    float shadowMap = ShadowFactor(input.worldPos);
    float ndotv = saturate(dot(N, V));

    float3 totalDiffuse = 0.0f;
    float3 totalSpec    = 0.0f;
    float3 mainLightDir = float3(0.0f, 0.707f, -0.707f);
    float3 mainLightCol = float3(1.0f, 0.98f, 0.95f);

    // ---- 3. ライトごとの Ray-MMD 風ハイブリッド陰影計算 ----
    for (int i = 0; i < (int)lightCount.x; ++i)
    {
        float3 L;
        float atten;
        ComputeLight(lights[i], input.worldPos, L, atten);
        if (atten <= 1e-4f) continue;

        float3 lCol = lights[i].color.rgb * atten;
        if (i == 0)
        {
            mainLightDir = L;
            mainLightCol = lights[i].color.rgb;
        }

        // 顔はセルフシャドウのジャギーが乗ると見栄えが悪いため、シャドウマップの影響を和らげる
        float s = (i == 0) ? lerp(shadowMap, 1.0f, isFace * 0.78f) : 1.0f;

        // ハーフランバート＋SSSラップで柔らかい明暗境界を作る
        float wrapWidth = max(sssWrap, isFace * 0.45f);
        float ndotlRaw  = dot(shadingN, L);
        float halfLam   = saturate((ndotlRaw + wrapWidth) / (1.0f + wrapWidth));

        // 影境界を滑らかに立ち上げつつ、ランプテクスチャとシャドウマップを統合
        float shadowStep = smoothstep(0.28f, 0.62f, halfLam) * (0.25f + 0.75f * s);
        float3 rampSample = g_Ramp.SampleLevel(g_RampSampler, float2(shadowStep, 0.5f), 0).rgb;
        float rampWeight  = saturate(dot(rampSample, float3(0.333f, 0.333f, 0.333f)));
        float litFactor   = lerp(shadowStep, rampWeight, 0.35f);

        float3 litAlbedo = lerp(baseShadowCol, liftedAlbedo, litFactor);

        // 明暗境界（ターミネーター）に浮かぶ温かい血液散乱（Ray-MMD の SSS バンド）
        if (sssStrength > 0.0f)
        {
            float terminator = litFactor * (1.0f - litFactor) * 4.0f;
            float3 scatterCol = sssColor.rgb * albedo * 0.85f;
            litAlbedo += scatterCol * terminator * sssStrength;

            // 逆光時に耳・指先・輪郭が赤く透けるトランスルーセンシー
            float3 backL = normalize(-L + N * 0.35f);
            float trans  = pow(saturate(dot(V, backL)), 3.5f) * sssTrans * sssStrength;
            litAlbedo += albedo * sssColor.rgb * trans * 1.2f;
        }

        // ベルベット・サテン調の布シーン（濃紺のセーラー服のシワや輪郭に柔らかい光沢を乗せる）
        if (sheenOrHair > 0.0f && sssStrength < 0.2f && lum < 0.35f)
        {
            float3 H = normalize(L + V);
            float sinTH = sqrt(saturate(1.0f - pow(dot(N, H), 2.0f)));
            float grazing = pow(1.0f - ndotv, 2.5f);
            float clothSheen = (pow(sinTH, 4.0f) * 0.35f + grazing * 0.65f) * sheenOrHair;
            float3 sheenTint = lerp(liftedAlbedo * 2.5f, float3(0.55f, 0.65f, 0.88f), 0.45f);
            litAlbedo += sheenTint * clothSheen * saturate(ndotlRaw * 0.5f + 0.5f);
        }

        totalDiffuse += litAlbedo * lCol;

        // ---- 4. スペキュラ（GGX + 2層エンジェルリング髪ハイライト） ----
        float3 H = normalize(L + V);
        float ndoth = saturate(dot(N, H));

        // 通常のスペキュラ（金属・革手袋・瞳・肌のしっとりしたツヤ）
        float specPow = exp2(lerp(10.5f, 2.5f, r));
        float normFactor = (specPow + 2.0f) * 0.125f;
        float specRaw = pow(ndoth, specPow) * normFactor;
        // アニメ調に少しエッジを立たせつつ、ラフネスが高い部位は柔らかく広げる
        float specToon = lerp(specRaw, smoothstep(0.35f, 0.85f, specRaw) * 2.2f, saturate(1.0f - r));
        float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), albedo, m);
        float3 specCol = lerp(F0 * 4.5f, albedo, m);

        // 肌や顔はギラつかせず、しっとりした柔らかいハイライトに抑える
        float skinSpecScale = lerp(1.0f, 0.18f, saturate(sssStrength + isFace));
        totalSpec += specCol * specToon * lCol * s * skinSpecScale * (1.0f - r * 0.65f);

        // 髪の天使の輪（Kajiya-Kay 2層異方性ハイライト：鋭い白ハイライト＋広い黄金色ハイライト）
        if (sheenOrHair > 0.0f && lum >= 0.25f && isFace < 0.5f)
        {
            // 視線と法線に応じてハイライト帯が頭頂〜中間に綺麗に並ぶようシフト
            float3 shiftT1 = normalize(hairT + N * 0.12f);
            float3 shiftT2 = normalize(hairT - N * 0.08f);
            float tdoth1 = dot(shiftT1, H);
            float tdoth2 = dot(shiftT2, H);
            float sinTH1 = sqrt(saturate(1.0f - tdoth1 * tdoth1));
            float sinTH2 = sqrt(saturate(1.0f - tdoth2 * tdoth2));

            // 1層目：シャープな天使の輪、2層目：髪色を帯びた柔らかいツヤ帯
            float ring1 = smoothstep(0.75f, 0.98f, pow(sinTH1, 140.0f));
            float ring2 = smoothstep(0.45f, 0.90f, pow(sinTH2, 32.0f)) * 0.45f;
            float lightVis = saturate(ndotlRaw * 0.6f + 0.4f);

            float3 ringCol1 = lerp(float3(1.0f, 0.98f, 0.92f), albedo * 1.4f, 0.35f);
            float3 ringCol2 = albedo * float3(1.25f, 1.10f, 0.85f);
            totalSpec += (ringCol1 * ring1 + ringCol2 * ring2) * sheenOrHair * lCol * s * lightVis;
        }
    }

    // ---- 5. 半球環境光・IBL 反射（暗い場所でも立体感と色彩を残す） ----
    float3 R = reflect(-V, N);
    float hemi = saturate(N.y * 0.5f + 0.5f);
    float3 skyAmb    = max(ambientColor.rgb * 1.35f, float3(0.48f, 0.46f, 0.52f));
    float3 groundAmb = max(ambientColor.rgb * 0.65f, float3(0.24f, 0.20f, 0.22f));
    float3 envAmbient = lerp(groundAmb, skyAmb, hemi) * liftedAlbedo;

    float3 envSpec = 0.0f;
    if (mapFlags.w > 0.0f)
    {
        float maxMip = mapFlags.w;
        float3 prefiltered = g_Env.SampleLevel(g_Sampler, DirToEquirect(R), r * max(maxMip - 2.0f, 0.0f)).rgb;
        float fresnel = pow(1.0f - ndotv, 4.0f);
        float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), albedo, m);
        envSpec = prefiltered * lerp(F0, float3(1.0f, 1.0f, 1.0f), fresnel * 0.5f) * (1.0f - r * 0.75f) * lightCount.y;
    }

    // ---- 6. 逆光エッジリムライト（Ray-MMD 風の温かい輪郭ハイライト） ----
    float fresnelRim = pow(1.0f - ndotv, 3.8f);
    // ライトの反対側（逆光側）や上向きの面でより強く輝くように重み付け
    float backLightWeight = saturate(dot(-mainLightDir, V) * 0.5f + 0.5f);
    float rimMask = smoothstep(0.32f, 0.78f, fresnelRim) * (0.45f + 0.55f * backLightWeight);
    // 顔正面にはリムが強く乗りすぎないよう抑える
    rimMask *= lerp(1.0f, 0.35f, isFace);
    float3 rimTint = lerp(rimColor.rgb, mainLightCol * float3(1.0f, 0.90f, 0.75f), 0.45f);
    float3 rimLight = rimTint * rimMask * rimColor.a * 0.42f * (0.35f + 0.65f * shadowMap);

    // ---- 7. 発光（エミッシブ）と最終合成 ----
    float3 emissive = emissiveColor.rgb * pbrParams.z;
    if (pbrParams.x > 0.5f)
        emissive *= g_Emissive.Sample(g_Sampler, input.uv).rgb;

    float ao = (pbrParams.y > 0.5f) ? g_Occlusion.Sample(g_Sampler, input.uv).r : 1.0f;

    float3 color = (totalDiffuse + envAmbient * 0.55f) * ao + totalSpec + envSpec + rimLight + emissive;
    color = SoftFilmicTonemap(color * 1.06f);

    return float4(ApplyObjectTint(color), alpha);
}
