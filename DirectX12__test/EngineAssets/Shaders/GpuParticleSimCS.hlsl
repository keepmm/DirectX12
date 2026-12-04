// ==============================================================================
//  DirectX 12 Async Compute GPU Particle Simulation Shader
//  非同期コンピュートキュー (D3D12_COMMAND_LIST_TYPE_COMPUTE) でグラフィックス描画と完全並行で実行。
//  最大 65,536 個の粒子に対して、3Dカール乱流・重力・空気抵抗・渦・衝突・寿命減衰をGPU上で一括計算する。
// ==============================================================================

struct GpuParticle
{
    float3 position;
    float life;
    float3 velocity;
    float maxLife;
    float4 color;
    float size;
    uint type; // 0: Spark/Fire, 1: Holy Wings, 2: Blizzard, 3: Stomp, 4: Void, 5: Lightning, 6: Rune, 7: Slash
    float pad0;
    float pad1;
};

RWStructuredBuffer<GpuParticle> g_Particles : register(u0);

cbuffer SimCB : register(b0)
{
    float4x4 viewProj;
    float3 camPos;
    float deltaTime;
    float3 camRight;
    float totalTime;
    float3 camUp;
    uint maxParticles;
    float4 emitPos;
    float4 emitVelocity;
    float4 emitColor;
    float emitSize;
    uint emitCount;
    uint emitType;
    float emitLife;
};

// 疑似乱数ジェネレーター (GPUハッシュ)
float Hash(uint n)
{
    n = (n << 13U) ^ n;
    n = n * (n * n * 15731U + 789221U) + 1376312589U;
    return float(n & uint(0x7fffffffU)) / float(0x7fffffff);
}

float3 Hash3(uint seed)
{
    return float3(
        Hash(seed) * 2.0f - 1.0f,
        Hash(seed + 101U) * 2.0f - 1.0f,
        Hash(seed + 203U) * 2.0f - 1.0f
    );
}

// 3D パーリン調ノイズ
float Noise3D(float3 p)
{
    float3 i = floor(p);
    float3 f = frac(p);
    f = f * f * (3.0f - 2.0f * f); // smoothstep

    uint n = uint(abs(i.x)) * 15731U + uint(abs(i.y)) * 789221U + uint(abs(i.z)) * 1376312589U;
    float n000 = Hash(n);
    float n100 = Hash(n + 15731U);
    float n010 = Hash(n + 789221U);
    float n110 = Hash(n + 15731U + 789221U);
    float n001 = Hash(n + 1376312589U);
    float n101 = Hash(n + 15731U + 1376312589U);
    float n011 = Hash(n + 789221U + 1376312589U);
    float n111 = Hash(n + 15731U + 789221U + 1376312589U);

    float nx00 = lerp(n000, n100, f.x);
    float nx10 = lerp(n010, n110, f.x);
    float nx01 = lerp(n001, n101, f.x);
    float nx11 = lerp(n011, n111, f.x);

    float nxy0 = lerp(nx00, nx10, f.y);
    float nxy1 = lerp(nx01, nx11, f.y);

    return lerp(nxy0, nxy1, f.z) * 2.0f - 1.0f;
}

// 3D カールノイズ (流体シミュレーションの渦・乱流ベクトル場)
float3 CurlNoise(float3 p)
{
    const float e = 0.15f;
    float dx = (Noise3D(p + float3(e, 0, 0)) - Noise3D(p - float3(e, 0, 0))) / (2.0f * e);
    float dy = (Noise3D(p + float3(0, e, 0)) - Noise3D(p - float3(0, e, 0))) / (2.0f * e);
    float dz = (Noise3D(p + float3(0, 0, e)) - Noise3D(p - float3(0, 0, e))) / (2.0f * e);

    return float3(dy - dz, dz - dx, dx - dy);
}

[numthreads(256, 1, 1)]
void SimulateCS(uint3 DTid : SV_DispatchThreadID)
{
    uint id = DTid.x;
    if (id >= maxParticles) return;

    GpuParticle p = g_Particles[id];

    // 生存中のパーティクルの物理シミュレーション
    if (p.life > 0.0f)
    {
        p.life -= deltaTime;

        // タイプ別の挙動
        if (p.type == 0)
        {
            // 火花・火の粉: 重力落下 + 空気抵抗 + 3Dカール乱流 (微細な渦) + 終盤の余熱上昇気流
            float lifeRatio = saturate(p.life / max(0.01f, p.maxLife));
            p.velocity.y -= (7.0f * lifeRatio - 1.2f * (1.0f - lifeRatio)) * deltaTime;
            p.velocity *= (1.0f - 0.55f * deltaTime);
            p.velocity += CurlNoise(p.position * 1.8f + float3(0, totalTime * 1.8f, 0)) * 6.5f * deltaTime;
            p.position += p.velocity * deltaTime;
            if (p.position.y < 0.02f)
            {
                p.position.y = 0.02f;
                p.velocity.y = abs(p.velocity.y) * 0.45f;
                p.velocity.xz *= 0.7f;
            }
        }
        else if (p.type == 1)
        {
            // ホーリー (聖なる光条・星羽): 上昇気流 + 黄金の螺旋回転 + 優雅な揺らぎ
            p.velocity.y += 3.0f * deltaTime;
            float3 toCenter = p.position - emitPos.xyz;
            float3 swirl = cross(float3(0, 1, 0), toCenter);
            p.velocity += swirl * 4.0f * deltaTime;
            p.velocity += CurlNoise(p.position * 1.1f + float3(0, totalTime * 2.0f, 0)) * 3.0f * deltaTime;
            p.velocity *= (1.0f - 0.35f * deltaTime);
            p.position += p.velocity * deltaTime;
        }
        else if (p.type == 2)
        {
            // ブリザード (猛吹雪・氷晶): 激しい旋風 + 渦巻き + 乱流
            float3 d = p.position - emitPos.xyz;
            float dist = max(0.1f, length(d.xz));
            float3 tangent = float3(-d.z, 0, d.x) / dist;
            p.velocity += tangent * (14.0f + 6.0f * sin(totalTime * 5.0f + float(id) * 0.05f)) * deltaTime;
            p.velocity.y += (sin(totalTime * 7.0f + dist * 2.5f) * 5.0f - 1.2f) * deltaTime;
            p.velocity += CurlNoise(p.position * 0.5f + float3(totalTime * 2.5f, 0, 0)) * 6.5f * deltaTime;
            p.velocity *= (1.0f - 0.2f * deltaTime);
            p.position += p.velocity * deltaTime;
        }
        else if (p.type == 3)
        {
            // ウォースタンプ (地割れ衝撃波 & 破片跳ね): 地面を高速放射 + 跳ね返り
            p.velocity.y -= 16.0f * deltaTime;
            p.position += p.velocity * deltaTime;
            if (p.position.y < 0.04f)
            {
                p.position.y = 0.04f;
                p.velocity.y = abs(p.velocity.y) * 0.4f;
                p.velocity.xz *= 0.8f;
            }
        }
        else if (p.type == 4)
        {
            // アビス・ダーク (重力崩壊・特異点): 中心への吸い込み + 螺旋公転
            float3 toCenter = emitPos.xyz - p.position;
            float dist = max(0.2f, length(toCenter));
            p.velocity += normalize(toCenter) * (20.0f / (dist * dist + 0.8f)) * deltaTime;
            p.velocity += cross(float3(0, 1, 0), toCenter) * 14.0f * deltaTime;
            p.velocity *= (1.0f - 0.35f * deltaTime);
            p.position += p.velocity * deltaTime;
        }
        else if (p.type == 5)
        {
            // サンダー・ライトニング (稲妻放電): 不規則な高速ジッター
            float3 jitter = Hash3(id + uint(totalTime * 45.0f)) * 26.0f * deltaTime;
            p.velocity += jitter;
            p.velocity *= (1.0f - 1.2f * deltaTime);
            p.velocity.y -= 5.0f * deltaTime;
            p.position += p.velocity * deltaTime;
        }
        else if (p.type == 6)
        {
            // 魔法陣 (地面デカール): 地面に水平維持しつつ滑らかに拡大
            p.position.y = emitPos.y + 0.025f;
            p.velocity = float3(0, 0, 0);
            p.size += emitSize * 0.5f * deltaTime;
        }
        else if (p.type == 7)
        {
            // スラッシュトレイル (剣筋残像): 空間にその場に残り、急速に消滅
            p.velocity *= (1.0f - 2.8f * deltaTime);
            p.position += p.velocity * deltaTime;
        }

        // 寿命に応じたフェード (誕生直後はスムーズイン、終盤はスムーズアウト)
        float lifeRatio = saturate(p.life / p.maxLife);
        float fadeIn = saturate((p.maxLife - p.life) / (p.maxLife * 0.12f));
        p.color.a = fadeIn * lifeRatio;

        g_Particles[id] = p;
        return;
    }

    // 死亡スロットの再生成 (エミッション要求がある場合)
    if (emitCount > 0)
    {
        uint seed = id + uint(totalTime * 10000.0f);
        // エミット確率判定
        if ((seed % maxParticles) < emitCount)
        {
            float3 randDir = normalize(Hash3(seed));
            p.position = emitPos.xyz + randDir * (Hash(seed + 1U) * 0.3f);
            p.maxLife = max(0.18f, emitLife * (0.8f + Hash(seed + 2U) * 0.4f));
            p.life = p.maxLife;
            p.size = emitSize * (0.75f + Hash(seed + 3U) * 0.5f);
            p.color = emitColor;
            p.type = emitType;

            if (emitType == 0)
            {
                // 火花: 繊細で高密度の放射初速 (微細散乱)
                p.velocity = emitVelocity.xyz + randDir * (Hash(seed + 4U) * 15.0f + 2.5f);
            }
            else if (emitType == 1)
            {
                // ホーリー: 上向き円錐
                randDir.y = abs(randDir.y) * 1.8f + 0.8f;
                p.velocity = randDir * (Hash(seed + 4U) * 6.0f + 2.0f);
            }
            else if (emitType == 2)
            {
                // ブリザード: 円環周囲から旋回
                float ang = Hash(seed + 4U) * 6.28318f;
                float r = 2.0f + Hash(seed + 5U) * 3.5f;
                p.position = emitPos.xyz + float3(cos(ang) * r, Hash(seed + 6U) * 2.0f, sin(ang) * r);
                p.velocity = float3(-sin(ang), 0.5f, cos(ang)) * (8.0f + Hash(seed + 7U) * 4.0f);
            }
            else if (emitType == 3)
            {
                // スタンプ: 水平放射衝撃波
                randDir.y = abs(randDir.y) * 0.4f + 0.15f;
                p.velocity = randDir * (Hash(seed + 4U) * 16.0f + 7.0f);
            }
            else if (emitType == 4)
            {
                // ヴォイド: 外周球面上から中心へ
                p.position = emitPos.xyz + randDir * (2.5f + Hash(seed + 5U) * 1.5f);
                p.velocity = -randDir * (3.0f + Hash(seed + 6U) * 4.0f);
            }
            else if (emitType == 5)
            {
                // 雷放電: 高速ランダム
                p.velocity = randDir * (Hash(seed + 4U) * 20.0f + 5.0f);
            }
            else if (emitType == 6)
            {
                // 魔法陣: 地面に固定配置
                p.position = emitPos.xyz;
                p.velocity = float3(0, 0, 0);
            }
            else if (emitType == 7)
            {
                // 剣筋トレイル: 剣先の移動速度を継承
                p.position = emitPos.xyz;
                p.velocity = emitVelocity.xyz * 0.15f;
            }
            else
            {
                p.velocity = emitVelocity.xyz + randDir * (Hash(seed + 4U) * 8.0f);
            }

            g_Particles[id] = p;
        }
    }
}
