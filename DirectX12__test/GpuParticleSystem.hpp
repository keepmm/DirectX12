#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <DirectXMath.h>
#include <cstdint>
#include <vector>
#include <mutex>
#include "d3dx12.h"
#include "Defines.hpp"
#include "RenderContext.hpp"

/// @brief DirectX 12 Async Compute GPU パーティクルシステム
///        グラフィックス描画パイプライン（Direct Queue）とは独立した Compute Queue 上で
///        最大 65,536 個の粒子を非同期並行シミュレーションし、HDR シーンへビルボード描画する。
class GpuParticleSystem
{
public:
	static constexpr uint32_t kMaxParticles = 65536;

	struct ParticleData
	{
		DirectX::XMFLOAT3 position;
		float life = 0.0f;
		DirectX::XMFLOAT3 velocity;
		float maxLife = 1.0f;
		DirectX::XMFLOAT4 color = { 1.0f, 1.0f, 1.0f, 1.0f };
		float size = 0.2f;
		uint32_t type = 0; // 0: Spark, 1: Holy, 2: Blizzard, 3: Stomp
		float pad0 = 0.0f;
		float pad1 = 0.0f;
	};

	struct SimCB
	{
		DirectX::XMFLOAT4X4 viewProj;
		DirectX::XMFLOAT3 camPos;
		float deltaTime;
		DirectX::XMFLOAT3 camRight;
		float totalTime;
		DirectX::XMFLOAT3 camUp;
		uint32_t maxParticles;
		DirectX::XMFLOAT4 emitPos;
		DirectX::XMFLOAT4 emitVelocity;
		DirectX::XMFLOAT4 emitColor;
		float emitSize;
		uint32_t emitCount;
		uint32_t emitType;
		float emitLife;
	};

	struct RenderCB
	{
		DirectX::XMFLOAT4X4 viewProj;
		DirectX::XMFLOAT4 cameraPos;
		DirectX::XMFLOAT4 cameraRight;
		DirectX::XMFLOAT4 cameraUp;
	};

	static GpuParticleSystem& Get()
	{
		static GpuParticleSystem s_Instance;
		return s_Instance;
	}

	void Init(ID3D12Device* device);

	/// @brief 外部スクリプト・スキルからパーティクルを噴射する
	/// @param type 0: 火花・火の粉, 1: 聖なる光羽, 2: 猛吹雪, 3: ウォースタンプ地割れ
	void Emit(
		const float3& pos,
		const float3& vel,
		const float4& color,
		float size,
		float life,
		uint32_t count,
		uint32_t type
	);

	/// @brief Compute Queue で非同期物理シミュレーションをディスパッチ
	void DispatchAsyncCompute(
		float dt,
		float totalTime,
		const DirectX::XMFLOAT4X4& viewProj,
		const DirectX::XMFLOAT3& camPos,
		const DirectX::XMFLOAT3& camRight,
		const DirectX::XMFLOAT3& camUp,
		UINT frameSlot
	);

	/// @brief Graphics Queue でパーティクルを描画 (HDRシーンへ加算合成)
	void Render(ID3D12GraphicsCommandList* cmdList, const RenderContext& ctx);

	ID3D12CommandQueue* GetComputeQueue() const noexcept { return m_ComputeQueue.Get(); }
	ID3D12Fence* GetAsyncFence() const noexcept { return m_AsyncFence.Get(); }
	UINT64 GetFenceValue() const noexcept { return m_ComputeFenceValue; }

private:
	GpuParticleSystem() = default;

	ComPtr<ID3D12CommandQueue> m_ComputeQueue;
	ComPtr<ID3D12CommandAllocator> m_ComputeAlloc[RTV_NUM];
	ComPtr<ID3D12GraphicsCommandList> m_ComputeCmdList[RTV_NUM];

	ComPtr<ID3D12Fence> m_AsyncFence;
	UINT64 m_ComputeFenceValue = 0;

	ComPtr<ID3D12Resource> m_ParticleBuffer;
	ComPtr<ID3D12Resource> m_SimCbBuffer[RTV_NUM];
	ComPtr<ID3D12Resource> m_RenderCbBuffer[RTV_NUM];

	ComPtr<ID3D12RootSignature> m_ComputeRootSig;
	ComPtr<ID3D12PipelineState> m_ComputePso;

	ComPtr<ID3D12RootSignature> m_RenderRootSig;
	ComPtr<ID3D12PipelineState> m_RenderPso;

	// ヒープ
	ComPtr<ID3D12DescriptorHeap> m_ComputeUavHeap;
	ComPtr<ID3D12DescriptorHeap> m_RenderSrvHeap;

	// エミッション要求バッファ (フレーム末でリセット)
	struct PendingEmit
	{
		float3 pos;
		float3 vel;
		float4 color;
		float size;
		float life;
		uint32_t count;
		uint32_t type;
	};
	std::vector<PendingEmit> m_PendingEmits;
	std::mutex m_EmitMutex;
};
