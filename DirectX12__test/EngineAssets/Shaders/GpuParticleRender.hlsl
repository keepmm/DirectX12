// ==============================================================================
//  DirectX 12 GPU Particle Billboard Render Shader (VS / PS)
//  - SV_VertexID による頂点バッファ不要の高速ビルボード展開
//  - 速度ベクトル連動のストレッチ火花 (Velocity-Aligned Stretched Billboards)
//  - 地面水平展開の幾何学魔法陣デカール (Ground Magic Circles)
//  - タイプ別プロシージャル高精細シェイプ (火花、十字星、六角氷晶、衝撃波リング、特異点、雷、魔法陣、剣筋)
//  - マルチティア HDR エミッシブブースト (ブルームポストプロセス直結)
// ==============================================================================

struct GpuParticle
{
    float3 position;
    float life;
    float3 velocity;
    float maxLife;
    float4 color;
    float size;
    uint type;
    float pad0;
    float pad1;
};

StructuredBuffer<GpuParticle> g_Particles : register(t0);

cbuffer FrameCB : register(b0)
{
    float4x4 viewProj;
    float4 cameraPos;
    float4 cameraRight;
    float4 cameraUp;
};

struct PSInput
{
    float4 pos : SV_POSITION;
    float4 color : COLOR;
    float2 uv : TEXCOORD0;
    nointerpolation uint type : BLENDINDICES0;
    float2 param : TEXCOORD1; // x: lifeRatio, y: speed
};

PSInput ParticleVS(uint vertexId : SV_VertexID)
{
    PSInput output;
    uint particleId = vertexId / 4;
    uint cornerId = vertexId % 4;

    GpuParticle p = g_Particles[particleId];

    // 非生存パーティクルは破棄
    if (p.life <= 0.0f || p.size <= 0.0001f)
    {
        output.pos = float4(0, 0, -100.0f, 1.0f);
        output.color = float4(0, 0, 0, 0);
        output.uv = float2(0, 0);
        output.type = 0;
        output.param = float2(0, 0);
        return output;
    }

    // 四角形の4頂点 (-1,-1), (1,-1), (-1,1), (1,1)
    float2 corner = float2(
        (cornerId == 1 || cornerId == 3) ? 1.0f : -1.0f,
        (cornerId == 2 || cornerId == 3) ? 1.0f : -1.0f
    );

    float3 worldPos;
    float speed = length(p.velocity);

    if (p.type == 6)
    {
        // タイプ 6: 魔法陣 (地面 XZ 平面に水平展開)
        worldPos = p.position + float3(corner.x * p.size, 0.0f, corner.y * p.size);
    }
    else if ((p.type == 0 || p.type == 3 || p.type == 5 || p.type == 7) && speed > 2.0f)
    {
        // 速度ベクトル連動のストレッチビルボード (火花・衝撃破片・放電・剣筋)
        // カメラ平面に速度を射影
        float vRight = dot(p.velocity, cameraRight.xyz);
        float vUp = dot(p.velocity, cameraUp.xyz);
        float vLen = max(0.001f, length(float2(vRight, vUp)));

        float2 dir = float2(vRight, vUp) / vLen;
        float2 perp = float2(-dir.y, dir.x);

        float stretch = min(1.0f + speed * 0.12f, 6.5f);
        float width = max(0.16f, 1.0f / (stretch * 0.75f + 0.25f));

        float2 offset = (dir * (corner.y * stretch) + perp * (corner.x * width)) * p.size;
        worldPos = p.position + cameraRight.xyz * offset.x + cameraUp.xyz * offset.y;
    }
    else
    {
        // 標準カメラ対向ビルボード
        worldPos = p.position +
            cameraRight.xyz * (corner.x * p.size) +
            cameraUp.xyz    * (corner.y * p.size);
    }

    output.pos = mul(viewProj, float4(worldPos, 1.0f));
    output.color = p.color;
    output.uv = corner * 0.5f + 0.5f;
    output.type = p.type;
    output.param = float2(saturate(p.life / max(0.01f, p.maxLife)), speed);

    return output;
}

float4 ParticlePS(PSInput input) : SV_TARGET
{
    float2 uv = input.uv * 2.0f - 1.0f; // -1.0 〜 +1.0
    float dist = length(uv);
    if (dist > 1.0f && input.type != 7) discard;

    float alpha = 0.0f;
    float3 emissiveBoost = float3(1.0f, 1.0f, 1.0f);

    if (input.type == 0)
    {
        // ==========================================
        //  Type 0: 火花・火の粉 (Spark / Needle Glow)
        // ==========================================
        float needleX = saturate(1.0f - abs(uv.x) * 6.0f);
        float needleY = saturate(1.0f - abs(uv.y) * 1.5f);
        float spark = pow(needleX * needleY, 2.0f);
        float halo = pow(saturate(1.0f - dist), 3.0f);
        alpha = spark * 0.90f + halo * 0.12f;

        // 芯の白熱コア (超高輝度 HDR)
        float core = pow(spark, 4.0f) * 4.5f;
        emissiveBoost = float3(3.8f, 3.0f, 2.4f) + float3(core, core, core);
    }
    else if (input.type == 1)
    {
        // ==========================================
        //  Type 1: ホーリー (十字星・聖光羽・ダイヤモンド)
        // ==========================================
        float armX = max(0.0f, 1.0f - abs(uv.x) * 12.0f) * max(0.0f, 1.0f - abs(uv.y));
        float armY = max(0.0f, 1.0f - abs(uv.y) * 12.0f) * max(0.0f, 1.0f - abs(uv.x));
        float crossStar = max(armX, armY);

        float diamond = saturate(1.0f - (abs(uv.x) + abs(uv.y)) * 2.2f);
        float halo = pow(saturate(1.0f - dist), 3.0f);
        alpha = crossStar * 0.85f + diamond * 0.50f + halo * 0.18f;

        // 聖なる黄金・純白コア
        float core = pow(diamond, 3.5f) * 4.0f;
        emissiveBoost = float3(3.4f, 3.2f, 2.8f) + float3(core, core, core * 0.85f);
    }
    else if (input.type == 2)
    {
        // ==========================================
        //  Type 2: ブリザード (六角氷晶・結晶・スノーフレーク)
        // ==========================================
        float angle = atan2(uv.y, uv.x);
        float hex = cos(angle * 6.0f) * 0.6f + cos(angle * 12.0f) * 0.4f;
        float crystal = saturate(1.0f - dist * (1.85f - 0.55f * hex));
        float facets = saturate(1.0f - abs(sin(angle * 3.0f)) * 3.0f);
        float innerStar = max(0.0f, 1.0f - (abs(sin(angle * 6.0f)) * 4.0f + dist * 2.0f));
        alpha = crystal * (0.5f + 0.5f * facets) + innerStar * 0.5f;

        // 氷の冷光コア (氷白・シアン)
        emissiveBoost = float3(2.6f, 3.6f, 4.5f);
    }
    else if (input.type == 3)
    {
        // ==========================================
        //  Type 3: ウォースタンプ (地割れ衝撃波リング & 破片)
        // ==========================================
        // 外周へと広がる極薄・鋭利な衝撃波リング & 多重干渉
        // 寿命の進行(lifeRatio 1.0->0.0)に伴いリング半径が動的に外側へ高速拡張
        float curRadius = lerp(0.95f, 0.38f, input.param.x);
        float mainRing = exp(-pow(abs(dist - curRadius), 2.0f) * 200.0f);
        float subRing1 = exp(-pow(abs(dist - (curRadius - 0.10f)), 2.0f) * 120.0f) * 0.45f;
        float subRing2 = exp(-pow(abs(dist - (curRadius - 0.22f)), 2.0f) * 75.0f) * 0.25f;
        alpha = saturate(mainRing * 1.6f + subRing1 + subRing2);

        emissiveBoost = float3(4.2f, 3.0f, 1.8f);
    }
    else if (input.type == 4)
    {
        // ==========================================
        //  Type 4: ヴォイド・アビス (特異点・紫電コロナ)
        // ==========================================
        // 中心は暗黒の吸収圏、外周に激しく脈動する紫色コロナ
        float corona = exp(-pow(abs(dist - 0.65f), 2.0f) * 25.0f);
        float centerSink = saturate((dist - 0.18f) * 4.0f);
        alpha = corona * centerSink;

        emissiveBoost = float3(3.5f, 1.2f, 4.5f);
    }
    else if (input.type == 5)
    {
        // ==========================================
        //  Type 5: ライトニング (放電プラズマ・稲妻)
        // ==========================================
        float crackle = saturate(1.0f - dist * dist);
        crackle = pow(crackle, 2.5f);
        alpha = crackle;

        emissiveBoost = float3(3.0f, 4.0f, 5.0f);
    }
    else if (input.type == 6)
    {
        // ==========================================
        //  Type 6: 幾何学魔法陣 (Ground Rune Circle)
        // ==========================================
        float angle = atan2(uv.y, uv.x);
        // 精密で細い幾重の魔法陣リング
        float r1 = exp(-pow(abs(dist - 0.94f), 2.0f) * 220.0f); // 最外周細線
        float r2 = exp(-pow(abs(dist - 0.88f), 2.0f) * 160.0f) * 0.7f;
        float r3 = exp(-pow(abs(dist - 0.65f), 2.0f) * 180.0f); // 中間リング
        float r4 = exp(-pow(abs(dist - 0.38f), 2.0f) * 140.0f); // 内周リング
        float r5 = exp(-pow(abs(dist - 0.16f), 2.0f) * 100.0f) * 0.8f; // 中心核
        // 12方位の繊細な放射光線 & 幾何学星型
        float spokes12 = exp(-pow(abs(sin(angle * 6.0f)), 2.0f) * 65.0f) * saturate(dist * 1.1f);
        float star6 = exp(-pow(abs(sin(angle * 3.0f + dist * 3.14159f)), 2.0f) * 45.0f) * saturate((dist - 0.3f) * 2.0f) * saturate((0.9f - dist) * 3.0f);
        alpha = saturate(r1 * 1.5f + r2 + r3 * 1.2f + r4 * 1.1f + r5 + spokes12 * 0.55f + star6 * 0.45f);

        emissiveBoost = float3(3.2f, 3.2f, 3.2f);
    }
    else
    {
        // ==========================================
        //  Type 7: スラッシュトレイル (剣筋三日月リボン & 鋭利刃先)
        // ==========================================
        float ribbon = saturate(1.0f - abs(uv.x) * 3.2f) * saturate(1.0f - abs(uv.y));
        float edge = pow(saturate(1.0f - abs(uv.x) * 2.0f), 2.0f);
        float crest = pow(saturate(1.0f - abs(uv.x) * 7.0f), 4.0f) * 2.2f; // 刃先の一閃スペキュラクレスト
        alpha = pow(ribbon, 1.8f) * 0.75f + edge * 0.25f + crest * 0.4f;

        emissiveBoost = float3(3.6f, 3.6f, 3.6f) + float3(crest, crest, crest);
    }

    if (alpha <= 0.005f) discard;

    // 高周波スターダスト・トゥインクル（粒子の微細なきらめき）
    float lifeRatio = input.param.x;
    if (input.type == 0 || input.type == 1 || input.type == 2)
    {
        float twinkle = 0.84f + 0.16f * sin(uv.x * 24.0f + uv.y * 28.0f + lifeRatio * 32.0f);
        alpha *= twinkle;
    }

    // 動的熱放射・カラーシフト (生誕時の超高温白熱核 〜 最盛期のエレメンタル発色 〜 終盤の余熱・冷却エンバー)
    float3 baseColor = input.color.rgb;
    if (input.type == 0) // 火花・火の粉
    {
        float hotCore = saturate((lifeRatio - 0.75f) * 4.0f);
        float coolEmber = saturate((0.35f - lifeRatio) * 3.0f);
        baseColor = lerp(baseColor, float3(1.3f, 1.25f, 1.15f), hotCore);
        baseColor = lerp(baseColor, float3(0.95f, 0.15f, 0.02f), coolEmber);
    }
    else if (input.type == 1) // ホーリー
    {
        float hotCore = saturate((lifeRatio - 0.70f) * 3.3f);
        float twilight = saturate((0.30f - lifeRatio) * 3.3f);
        baseColor = lerp(baseColor, float3(1.4f, 1.35f, 1.3f), hotCore);
        baseColor = lerp(baseColor, float3(0.95f, 0.65f, 0.85f), twilight * 0.5f);
    }
    else if (input.type == 2) // 氷晶ブリザード
    {
        float hotCore = saturate((lifeRatio - 0.75f) * 4.0f);
        float deepFrost = saturate((0.30f - lifeRatio) * 3.3f);
        baseColor = lerp(baseColor, float3(1.3f, 1.4f, 1.5f), hotCore);
        baseColor = lerp(baseColor, float3(0.35f, 0.25f, 0.85f), deepFrost * 0.7f);
    }

    // ブルームに乗るよう、エミッシブブーストを掛け合わせて HDR 出力
    float3 finalRgb = baseColor * emissiveBoost;
    float finalAlpha = saturate(input.color.a * alpha);

    return float4(finalRgb, finalAlpha);
}
