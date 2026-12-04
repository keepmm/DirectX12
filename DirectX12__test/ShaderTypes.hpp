#pragma once

#include "Defines.hpp"

constexpr UINT MAX_LIGHTS = 64;

struct alignas(256) DeferredCB
{
	float4x4 invViewProj;
	float4 envParam;
};

struct alignas(256) FrameCB
{
	float4x4 viewProj;
	float4 cameraPos;
};

struct alignas(256) ObjectCB
{
	float4x4 world;
	// エンティティごとに色を寄せる(被弾の点滅など)。rgb が寄せる色、w が強さ(0 で無効)。
	// 定数バッファは 256 バイト単位で確保しているので、足しても使う量は変わらない
	float4 tint{ 0.0f, 0.0f, 0.0f, 0.0f };
};

struct alignas(256) MaterialCB
{
	float roughness;
	float metallic;
	float2 _pad;
	float4 rimColor;
	float4 mapFlags; // x: hasNormal, y: hasMetal, z: hasRough
	float4 faceParam; // x isFace w Outline
	float4 sssParams; // x = SSS強度 y = ラップ量 z = 逆光透過 w = 布シーン強度
	float4 sssColor;  // x = SSS色R y = SSS色G z = SSS色B
	float4 basecolor;
	// 平面反射。x:強度 y:フェード距離 z:ぼかし半径 w:反射RTの解像度スケール
	// x が 0 なら床シェーダー側で一切サンプルしない
	float4 reflectParam{ 0.0f, 8.0f, 1.0f, 0.5f };
	// x: hasEmissive y: hasOcclusion z: エミッシブ強度
	float4 pbrParams{ 0.0f, 0.0f, 1.0f, 0.0f };
	float4 emissiveColor{ 0.0f, 0.0f, 0.0f, 1.0f };
	// 水面 x : 法線の起伏 y: 波長 z: 流れる速さ w: 鏡面の鋭さ
	float4 waveParams{ 0.35f,2.0f,0.6f,1.0f };
	// 水 x: 最小不透明度 y: 濁りの強さ z : 白波のしきい値 w: コースティクス強度
	float4 waterParams{ 0.55f, 1.0f,0.0f,0.0f };
	// 頂点で作る波。x:振幅(m) y:尖り(0~1) z,w:予備
	float4 waveParams2{ 0.15f, 0.5f, 0.0f, 0.0f };
};

struct LightData
{
	float4 dir{ 0.0f, -1.0f, 0.0f, 0.0f };		// xyz: 方向（正規化済み）
	float4 color{ 1.0f, 1.0f, 1.0f, 1.0f };	// rgb: 色 × 強度
	float4 posRange{ 0.0f, 0.0f, 0.0f, 10.0f };	// xyz: 位置, w: 範囲
	float4 param{ 0.0f, 0.0f, 0.0f, 0.0f };	// x: タイプ, y: cos(スポット半角)
};

struct alignas(256) LightCB
{
	float4 ambientColor{ 0.1f, 0.1f, 0.1f, 1.0f };
	float4 lightCount{ 0.0f, 0.0f, 0.0f, 0.0f };	// x: 有効ライト数
	float4x4 lightviewproj{};
	float4 shadowParams{ 0.002f, 0.0f, 2048.0f, 0.0f };
	LightData lights[MAX_LIGHTS];
};

constexpr UINT MAX_BONES = 512;

struct alignas(256) BoneCB
{
	float4x4 boneMatrices[MAX_BONES];
	float3 pad{ 0.0f,0.0f,0.0f };
	float morph;
};

struct alignas(256) PostCB
{
	float2 texelSize;
	float threshold;
	float intensity;
};

struct alignas(256) DofCB
{
	float4 focus{ 6.0f, 1.0f, 12.0f, 8.0f };	// x:焦点距離 y:合焦幅 z:最大ボケ半径(px) w:立ち上がり
	float4 proj{ 0.1f, 100.0f, 0.0f, 0.0f };	// x:nearZ y:farZ
	float4 uv{ 1.0f, 1.0f, 0.0f, 0.0f };		// xy:uvScale zw:出力のテクセルサイズ
};

struct alignas(256) SpatialFogCB
{
	float4x4 invViewProj;
	float4   fogColor;        // rgb:フォグ色, a:density
	float4   fogParams;       // x:startDistance, y:heightFalloff, z:baseHeight, w:maxOpacity
	float4   inscatterColor;  // rgb:散乱光色, a:inscatteringIntensity
	float4   inscatterParams; // xyz:太陽方向(カメラ→太陽), w:anisotropy
	float4   noiseParams;     // x:noiseAmount, y:noiseScale, z:time*windSpeed, w:unused
	float4   cameraPos;       // xyz:カメラ座標, w:unused
	float4   uvScale;         // xy:colorUVScale, zw:depthUVScale
};
