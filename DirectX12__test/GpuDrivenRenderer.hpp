#pragma once

#include <d3d12.h>

#include <wrl/client.h>

#include <DirectXMath.h>

#include <cstdint>

#include <vector>

#include <string>

#include <chrono>

#include "d3dx12.h"

#include "Defines.hpp"

#include "RenderContext.hpp"

class Mesh;

class Material;

class ConstantBufferAllocator;

/// @brief DirectX 12 GPU-Driven Rendering (ExecuteIndirect + GPU Frustum Culling)

///        CPU側での1オブジェクトごとの描画ループやCPUカリングを撤廃し、

///        GPU上で視錐台カリングを実行後、CommandSignature を通じて

///        たった1回の ExecuteIndirect 呼び出しで画面内の全インスタンスを自動描画する。

class GpuDrivenRenderer

{

public:

	static constexpr uint32_t kMaxInstances = 4096;

	static constexpr uint32_t kMaxBatches   = 128;

	struct GpuInstanceData

	{

		DirectX::XMFLOAT4X4 world;

		DirectX::XMFLOAT4 boundingSphere; // xyz: center, w: radius

		uint32_t cbAddressLow;

		uint32_t cbAddressHigh;

		uint32_t pad0;

		uint32_t pad1;

	};

	struct IndirectDrawCommand

	{

		D3D12_GPU_VIRTUAL_ADDRESS cbGpuAddress; // 64bit CBV (b1: ObjectCB)

		uint32_t indexCountPerInstance;

		uint32_t instanceCount;

		uint32_t startIndexLocation;

		int32_t  baseVertexLocation;

		uint32_t startInstanceLocation;

		uint32_t pad; // 32バイト整合用

	};

	struct CullingCB

	{

		DirectX::XMFLOAT4 frustumPlanes[6];

		uint32_t totalInstances;

		uint32_t indexCountPerInstance;

		uint32_t startIndexLocation;

		int32_t  baseVertexLocation;

		uint32_t instanceOffset;

		uint32_t commandOffset;

		uint32_t countByteOffset;

		uint32_t pad;

	};

	struct BatchKey

	{

		const Mesh* mesh = nullptr;

		int subMeshIndex = -1;

		Material* material = nullptr;

		std::string passName;

		ID3D12PipelineState* psoOverride = nullptr;

		bool operator==(const BatchKey& o) const

		{

			return mesh == o.mesh &&

				subMeshIndex == o.subMeshIndex &&

				material == o.material &&

				passName == o.passName &&

				psoOverride == o.psoOverride;

		}

	};

	struct Batch

	{

		BatchKey key;

		UINT indexCount = 0;

		UINT startIndexLocation = 0;

		int  baseVertexLocation = 0;

		std::vector<GpuInstanceData> instances;

		uint32_t instanceOffset = 0;

		uint32_t countByteOffset = 0;

	};

	struct Stats

	{

		uint32_t totalInstances = 0;

		uint32_t visibleInstances = 0;

		uint32_t culledInstances = 0;

		uint32_t batchCount = 0;

		uint32_t drawCalls = 0;

		float cpuRecordTimeMs = 0.0f;

	};

	static GpuDrivenRenderer& Get()

	{

		static GpuDrivenRenderer s_Instance;

		return s_Instance;

	}

	void Init(ID3D12Device* device, ID3D12RootSignature* graphicsRootSig);

	/// @brief フレーム開始時にバッチ・インスタンスをリセット

	void BeginFrame();

	/// @brief インスタンスをバッチに追加

	bool AddInstance(

		const Mesh* mesh,

		int subMeshIndex,

		Material* material,

		const std::string& passName,

		ID3D12PipelineState* psoOverride,

		const DirectX::XMFLOAT4X4& world,

		const DirectX::XMFLOAT3& center,

		float radius,

		D3D12_GPU_VIRTUAL_ADDRESS objectCbAddress

	);

	/// @brief GPUカリングを実行し、全バッチを ExecuteIndirect で描画

	void RenderAllBatches(
		ID3D12GraphicsCommandList* cmdList,
		const DirectX::XMFLOAT4X4& view,
		const DirectX::XMFLOAT4X4& projection,
		const DirectX::XMFLOAT4X4& viewProj,
		UINT frameSlot,
		ConstantBufferAllocator* cbAllocator
	);

	const Stats& GetLastStats() const noexcept { return m_LastStats; }

	void RecordCpuFallbackTime(uint32_t totalInstances, float cpuTimeMs);

private:

	GpuDrivenRenderer() = default;

	ComPtr<ID3D12CommandSignature> m_CommandSignature;

	ComPtr<ID3D12RootSignature> m_CullingRootSig;

	ComPtr<ID3D12PipelineState> m_CullingPso;

	ComPtr<ID3D12Resource> m_InstanceBuffer[RTV_NUM];

	ComPtr<ID3D12Resource> m_IndirectCommandBuffer[RTV_NUM];

	ComPtr<ID3D12Resource> m_CountBuffer[RTV_NUM];

	ComPtr<ID3D12Resource> m_ReadbackBuffer[RTV_NUM];

	ComPtr<ID3D12Resource> m_CullingCbBuffer[RTV_NUM];

	ComPtr<ID3D12Resource> m_ZeroBuffer;

	std::vector<Batch> m_Batches;

	uint32_t m_TotalInstanceCount = 0;

	Stats m_LastStats{};

	std::chrono::high_resolution_clock::time_point m_FrameStartTime{};

};

