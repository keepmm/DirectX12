#ifndef ___BINDLESS_HLSLI___
#define ___BINDLESS_HLSLI___

// ==============================================================================
//  DirectX 12 Bindless Texture Table (Shader Model 6.0+ / Descriptor Indexing)
//  space1 に配置された無制限テクスチャ配列。
//  オブジェクトごとにテクスチャをバインドし直すことなく、
//  マテリアルやUIが渡す整数インデックス (uint textureIndex) で直接サンプリング可能。
// ==============================================================================

Texture2D g_BindlessTextures[2048] : register(t0, space1);

float4 SampleBindless(uint textureIndex, SamplerState s, float2 uv)
{
    if (textureIndex == 0xFFFFFFFF || textureIndex == 0)
    {
        return float4(1.0f, 1.0f, 1.0f, 1.0f);
    }
    return g_BindlessTextures[NonUniformResourceIndex(textureIndex)].Sample(s, uv);
}

#endif // ___BINDLESS_HLSLI___
