// 深度バッファから3D空間座標を復元し、距離・高度フォグと逆光ミー散乱を合成するポストプロセス

Texture2D g_Scene : register(t0);   // 合成前のシーンカラー
Texture2D g_Dummy : register(t1);   // ルートシグネチャ共通枠(未使用)
Texture2D g_Depth : register(t2);   // シーン深度(R32_FLOAT)
SamplerState g_Sampler : register(s0);

cbuffer SpatialFog : register(b0)
{
    float4x4 invViewProj;
    float4   cameraPos;      // xyz:カメラ座標 w:経過時間
    float4   fogColor;       // rgb:フォグ基本色 a:density
    float4   fogParams;      // x:startDistance y:heightBase z:heightFalloff w:maxOpacity
    float4   inscatterColor; // rgb:散乱光カラー a:inscatterStrength
    float4   lightDirAniso;  // xyz:メインライト進行方向 w:anisotropy(g)
    float4   uvScale;        // xy:カラーuvScale zw:深度uvScale
}

struct VSOut
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD;
};

// Henyey-Greenstein 位相関数（逆光方向の前方散乱を計算）
float HenyeyGreenstein(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = max(1.0f + g2 - 2.0f * g * cosTheta, 1e-4f);
    return (1.0f - g2) / (4.0f * 3.14159265f * pow(denom, 1.5f));
}

// 空間の微細な空気の揺らぎを作る軽量3Dハッシュノイズ
float Hash31(float3 p)
{
    p = frac(p * float3(0.1031f, 0.1030f, 0.0973f));
    p += dot(p, p.yxz + 33.33f);
    return frac((p.x + p.y) * p.z);
}

float ValueNoise3D(float3 p)
{
    float3 i = floor(p);
    float3 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);

    float n000 = Hash31(i + float3(0, 0, 0));
    float n100 = Hash31(i + float3(1, 0, 0));
    float n010 = Hash31(i + float3(0, 1, 0));
    float n110 = Hash31(i + float3(1, 1, 0));
    float n001 = Hash31(i + float3(0, 0, 1));
    float n101 = Hash31(i + float3(1, 0, 1));
    float n011 = Hash31(i + float3(0, 1, 1));
    float n111 = Hash31(i + float3(1, 1, 1));

    float nx00 = lerp(n000, n100, f.x);
    float nx10 = lerp(n010, n110, f.x);
    float nx01 = lerp(n001, n101, f.x);
    float nx11 = lerp(n011, n111, f.x);

    float nxy0 = lerp(nx00, nx10, f.y);
    float nxy1 = lerp(nx01, nx11, f.y);

    return lerp(nxy0, nxy1, f.z);
}

float4 SpatialFogPS(VSOut input) : SV_TARGET
{
    float3 sceneCol = g_Scene.SampleLevel(g_Sampler, input.uv * uvScale.xy, 0).rgb;
    float  rawDepth = g_Depth.SampleLevel(g_Sampler, input.uv * uvScale.zw, 0).r;

    // スクリーンUVと深度からNDC座標を作り、ワールド座標へ逆変換する
    float2 ndcXY = float2(input.uv.x * 2.0f - 1.0f, 1.0f - input.uv.y * 2.0f);
    float4 clipP = float4(ndcXY, rawDepth, 1.0f);
    float4 worldH = mul(clipP, invViewProj);
    float3 worldPos = worldH.xyz / max(worldH.w, 1e-6f);

    float3 camToPix = worldPos - cameraPos.xyz;
    float  dist     = length(camToPix);
    float3 viewDir  = camToPix / max(dist, 1e-4f);

    // スカイボックス（深度がほぼ1.0）の場合は遠景距離として扱い、地平線側だけに霧を乗せる
    bool isSky = (rawDepth >= 0.9998f);
    float effectiveDist = isSky ? 65.0f : min(dist, 120.0f);

    // 開始距離より手前（キャラクターのすぐ近く）はフォグをかけずクリアに保つ
    float activeDist = max(effectiveDist - fogParams.x, 0.0f);
    if (activeDist <= 0.0f)
    {
        return float4(sceneCol, 1.0f);
    }

    // ---- 1. 高度減衰を伴う指数フォグの視線積分 ----
    float density  = fogColor.a;
    float baseH    = fogParams.y;
    float falloff  = max(fogParams.z, 0.001f);

    // カメラ位置と到達点の平均高度から実効的な霧の濃さを求める
    float camH = max(cameraPos.y - baseH, 0.0f);
    float endH = max(worldPos.y - baseH, 0.0f);
    float midH = (camH + endH) * 0.5f;
    float heightFactor = exp(-midH * falloff);

    // 空の天頂付近は霧が薄くなるように視線の上下角で減衰させる
    if (isSky)
    {
        heightFactor *= pow(saturate(1.0f - max(viewDir.y, 0.0f)), 2.5f);
    }

    // 空間にゆっくり漂う空気の濃淡（3Dノイズ）をわずかに混ぜて単調さを消す
    float3 windOffset = float3(cameraPos.w * 0.35f, cameraPos.w * 0.12f, -cameraPos.w * 0.25f);
    float3 samplePos  = cameraPos.xyz + viewDir * min(effectiveDist * 0.6f, 25.0f);
    float  airNoise   = lerp(0.85f, 1.15f, ValueNoise3D(samplePos * 0.18f + windOffset));

    float opticalDepth = activeDist * density * heightFactor * airNoise;
    float fogFactor    = 1.0f - exp(-opticalDepth);
    fogFactor = min(fogFactor, fogParams.w);

    // ---- 2. 逆光ミー散乱（ライト方向の柔らかい光のにじみ） ----
    // 視線ベクトル(viewDir)とライトからカメラへ向かう光線(-lightDir)の内積
    float3 lightToCam = normalize(-lightDirAniso.xyz);
    float  cosTheta   = dot(viewDir, lightToCam);
    float  phase      = HenyeyGreenstein(cosTheta, clamp(lightDirAniso.w, -0.9f, 0.9f));

    // 等方散乱の基準値で正規化し、逆光から横光にかけて滑らかに光らせる
    float inscatter = saturate(phase * 1.6f) * inscatterColor.a;
    // 距離がある程度奥に行くほど散乱光が空間に溜まって見えるようにする
    float scatterRamp = smoothstep(0.0f, 18.0f, activeDist);

    float3 finalFogColor = fogColor.rgb + inscatterColor.rgb * inscatter * scatterRamp;

    // 元シーンの色に空間フォグと散乱光をブレンド
    float3 outColor = lerp(sceneCol, finalFogColor, fogFactor);
    return float4(outColor, 1.0f);
}
