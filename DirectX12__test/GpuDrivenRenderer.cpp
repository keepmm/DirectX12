#include "GpuDrivenRenderer.hpp"

#include "Mesh.hpp"

#include "Material.hpp"

#include "Shader.hpp"

#include "DirectX.hpp"

#include <cmath>

#include <algorithm>



namespace

{

	constexpr UINT Align256(UINT size)

	{

		return (size + 255) & ~255;

	}



	DirectX::XMFLOAT4 NormalizePlane(float a, float b, float c, float d)

	{

		float len = std::sqrt(a * a + b * b + c * c);

		if (len > 1e-6f)

		{

			return { a / len, b / len, c / len, d / len };

		}

		return { a, b, c, d };

	}

}



void GpuDrivenRenderer::Init(ID3D12Device* device, ID3D12RootSignature* graphicsRootSig)

{

	if (!device || m_CommandSignature) return;



	// 1. Command Signature の作成 (CBV + DrawIndexed)

	D3D12_INDIRECT_ARGUMENT_DESC args[2]{};

	// 描画引数 0: b1 (ObjectCB) の GPU 仮想アドレスをバインド

	args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;

	args[0].ConstantBufferView.RootParameterIndex = 1;



	// 描画引数 1: DrawIndexedInstanced

	args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;



	D3D12_COMMAND_SIGNATURE_DESC sigDesc{};

	sigDesc.ByteStride = sizeof(IndirectDrawCommand); // 32 bytes

	sigDesc.NumArgumentDescs = _countof(args);

	sigDesc.pArgumentDescs = args;

	sigDesc.NodeMask = 0;



	device->CreateCommandSignature(&sigDesc, graphicsRootSig, IID_PPV_ARGS(&m_CommandSignature));



	// 2. Culling Compute Root Signature (b0, t0, u0, u1)

	{

		CD3DX12_ROOT_PARAMETER rootParams[4]{};

		rootParams[0].InitAsConstantBufferView(0); // b0 CullingCB

		rootParams[1].InitAsShaderResourceView(0); // t0 Instances

		rootParams[2].InitAsUnorderedAccessView(0); // u0 OutputCommands

		rootParams[3].InitAsUnorderedAccessView(1); // u1 CountBuffer



		CD3DX12_ROOT_SIGNATURE_DESC rsDesc{};

		rsDesc.Init(_countof(rootParams), rootParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);



		ComPtr<ID3DBlob> blob, errorBlob;

		if (SUCCEEDED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob)))

		{

			device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_CullingRootSig));

		}



		Shader cs;

		if (cs.LoadFromFile(L"EngineAssets/Shaders/GpuCullingCS.hlsl", "CullingCS", "cs_5_0"))

		{

			D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};

			psoDesc.pRootSignature = m_CullingRootSig.Get();

			psoDesc.CS = cs.GetByteCode();

			device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&m_CullingPso));

		}

	}



	// 3. バッファの確保 (RTV_NUM スロット分)

	auto uploadHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);

	auto defaultHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);

	auto readbackHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);



	auto instDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(GpuInstanceData) * kMaxInstances);

	auto cmdDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(IndirectDrawCommand) * kMaxInstances, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

	auto countDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint32_t) * kMaxBatches, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

	auto readbackDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint32_t) * kMaxBatches);

	auto cbDesc = CD3DX12_RESOURCE_DESC::Buffer(Align256(sizeof(CullingCB)) * kMaxBatches);



	for (int i = 0; i < RTV_NUM; ++i)

	{

		device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &instDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_InstanceBuffer[i]));

		device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &cmdDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_IndirectCommandBuffer[i]));

		device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &countDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_CountBuffer[i]));

		device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_ReadbackBuffer[i]));

		device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_CullingCbBuffer[i]));

	}



	auto zeroDesc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint32_t) * kMaxBatches);

	device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &zeroDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_ZeroBuffer));

	void* pZero = nullptr;

	if (SUCCEEDED(m_ZeroBuffer->Map(0, nullptr, &pZero)))

	{

		memset(pZero, 0, sizeof(uint32_t) * kMaxBatches);

		m_ZeroBuffer->Unmap(0, nullptr);

	}

}



void GpuDrivenRenderer::BeginFrame()

{

	m_Batches.clear();

	m_TotalInstanceCount = 0;

	m_FrameStartTime = std::chrono::high_resolution_clock::now();

}



bool GpuDrivenRenderer::AddInstance(

	const Mesh* mesh,

	int subMeshIndex,

	Material* material,

	const std::string& passName,

	ID3D12PipelineState* psoOverride,

	const DirectX::XMFLOAT4X4& world,

	const DirectX::XMFLOAT3& center,

	float radius,

	D3D12_GPU_VIRTUAL_ADDRESS objectCbAddress)

{

	if (!mesh || m_TotalInstanceCount >= kMaxInstances) return false;



	BatchKey key{ mesh, subMeshIndex, material, passName, psoOverride };



	Batch* targetBatch = nullptr;

	for (auto& b : m_Batches)

	{

		if (b.key == key)

		{

			targetBatch = &b;

			break;

		}

	}



	if (!targetBatch)

	{

		if (m_Batches.size() >= kMaxBatches) return false;



		Batch newBatch{};

		newBatch.key = key;

		if (subMeshIndex >= 0 && static_cast<UINT>(subMeshIndex) < mesh->GetSubMeshCount())

		{

			const auto& sm = mesh->m_SubMeshes[subMeshIndex];

			newBatch.indexCount = sm.indexCount;

			newBatch.startIndexLocation = sm.indexStart;

		}

		else

		{

			newBatch.indexCount = mesh->m_IndexCount;

			newBatch.startIndexLocation = 0;

		}

		newBatch.baseVertexLocation = 0;



		m_Batches.push_back(newBatch);

		targetBatch = &m_Batches.back();

	}



	GpuInstanceData inst{};

	inst.world = world;

	inst.boundingSphere = { center.x, center.y, center.z, radius };

	inst.cbAddressLow = static_cast<uint32_t>(objectCbAddress & 0xFFFFFFFF);

	inst.cbAddressHigh = static_cast<uint32_t>((objectCbAddress >> 32) & 0xFFFFFFFF);



	targetBatch->instances.push_back(inst);

	m_TotalInstanceCount++;

	return true;

}



void GpuDrivenRenderer::RenderAllBatches(
	ID3D12GraphicsCommandList* cmdList,
	const DirectX::XMFLOAT4X4& view,
	const DirectX::XMFLOAT4X4& projection,
	const DirectX::XMFLOAT4X4& viewProj,
	UINT frameSlot,
	ConstantBufferAllocator* cbAllocator)

{

	if (!cmdList || !m_CommandSignature || !m_CullingPso) return;



	const UINT slot = frameSlot % RTV_NUM;



	// 1. 前フレームのリードバックバッファから生き残りインスタンス数を取得 (ストールなし)

	{

		D3D12_RANGE readRange{ 0, sizeof(uint32_t) * m_LastStats.batchCount };

		void* pReadData = nullptr;

		if (SUCCEEDED(m_ReadbackBuffer[slot]->Map(0, &readRange, &pReadData)) && pReadData)

		{

			const uint32_t* counts = reinterpret_cast<const uint32_t*>(pReadData);

			uint32_t totalVisible = 0;

			for (uint32_t b = 0; b < m_LastStats.batchCount; ++b)

			{

				totalVisible += counts[b];

			}

			m_LastStats.visibleInstances = totalVisible;

			m_LastStats.culledInstances = m_LastStats.totalInstances > totalVisible ? (m_LastStats.totalInstances - totalVisible) : 0;

			D3D12_RANGE emptyRange{ 0, 0 };

			m_ReadbackBuffer[slot]->Unmap(0, &emptyRange);

		}

	}



	if (m_Batches.empty() || m_TotalInstanceCount == 0)
	{
		return;
	}



	// 2. バッチごとのオフセット計算 & インスタンスデータを一括コピー

	uint32_t curInstOffset = 0;

	uint32_t curCountOffset = 0;

	for (auto& b : m_Batches)

	{

		b.instanceOffset = curInstOffset;

		b.countByteOffset = curCountOffset;

		curInstOffset += static_cast<uint32_t>(b.instances.size());

		curCountOffset += sizeof(uint32_t);

	}



	void* pInst = nullptr;

	if (SUCCEEDED(m_InstanceBuffer[slot]->Map(0, nullptr, &pInst)))

	{

		GpuInstanceData* dst = reinterpret_cast<GpuInstanceData*>(pInst);

		for (const auto& b : m_Batches)

		{

			if (!b.instances.empty())

			{

				memcpy(dst + b.instanceOffset, b.instances.data(), sizeof(GpuInstanceData) * b.instances.size());

			}

		}

		m_InstanceBuffer[slot]->Unmap(0, nullptr);

	}



	// 3. カウントバッファを 0 にリセット

	D3D12_RESOURCE_BARRIER toCopy = CD3DX12_RESOURCE_BARRIER::Transition(

		m_CountBuffer[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);

	cmdList->ResourceBarrier(1, &toCopy);

	cmdList->CopyBufferRegion(m_CountBuffer[slot].Get(), 0, m_ZeroBuffer.Get(), 0, sizeof(uint32_t) * m_Batches.size());



	// 4. UAV 状態へ遷移

	D3D12_RESOURCE_BARRIER toUav[2] = {

		CD3DX12_RESOURCE_BARRIER::Transition(m_IndirectCommandBuffer[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),

		CD3DX12_RESOURCE_BARRIER::Transition(m_CountBuffer[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)

	};

	cmdList->ResourceBarrier(2, toUav);



	// 5. 視錐台の6面を viewProj から算出

	const auto& m = viewProj;

	DirectX::XMFLOAT4 frustumPlanes[6];

	frustumPlanes[0] = NormalizePlane(m._14 + m._11, m._24 + m._21, m._34 + m._31, m._44 + m._41);

	frustumPlanes[1] = NormalizePlane(m._14 - m._11, m._24 - m._21, m._34 - m._31, m._44 - m._41);

	frustumPlanes[2] = NormalizePlane(m._14 + m._12, m._24 + m._22, m._34 + m._32, m._44 + m._42);

	frustumPlanes[3] = NormalizePlane(m._14 - m._12, m._24 - m._22, m._34 - m._32, m._44 - m._42);

	frustumPlanes[4] = NormalizePlane(m._13, m._23, m._33, m._43);

	frustumPlanes[5] = NormalizePlane(m._14 - m._13, m._24 - m._23, m._34 - m._33, m._44 - m._43);



	// 6. CullingCB の書き込み

	const UINT cbStride = Align256(sizeof(CullingCB));

	void* pCb = nullptr;

	if (SUCCEEDED(m_CullingCbBuffer[slot]->Map(0, nullptr, &pCb)))

	{

		uint8_t* pDst = reinterpret_cast<uint8_t*>(pCb);

		for (size_t i = 0; i < m_Batches.size(); ++i)

		{

			const auto& b = m_Batches[i];

			CullingCB cb{};

			memcpy(cb.frustumPlanes, frustumPlanes, sizeof(frustumPlanes));

			cb.totalInstances = static_cast<uint32_t>(b.instances.size());

			cb.indexCountPerInstance = b.indexCount;

			cb.startIndexLocation = b.startIndexLocation;

			cb.baseVertexLocation = b.baseVertexLocation;

			cb.instanceOffset = b.instanceOffset;

			cb.commandOffset = b.instanceOffset;

			cb.countByteOffset = b.countByteOffset;

			cb.pad = 0;

			memcpy(pDst + i * cbStride, &cb, sizeof(cb));

		}

		m_CullingCbBuffer[slot]->Unmap(0, nullptr);

	}



	// 7. GPU Culling ディスパッチ

	cmdList->SetPipelineState(m_CullingPso.Get());

	cmdList->SetComputeRootSignature(m_CullingRootSig.Get());

	cmdList->SetComputeRootShaderResourceView(1, m_InstanceBuffer[slot]->GetGPUVirtualAddress());

	cmdList->SetComputeRootUnorderedAccessView(2, m_IndirectCommandBuffer[slot]->GetGPUVirtualAddress());

	cmdList->SetComputeRootUnorderedAccessView(3, m_CountBuffer[slot]->GetGPUVirtualAddress());



	for (size_t i = 0; i < m_Batches.size(); ++i)

	{

		const auto& b = m_Batches[i];

		if (b.instances.empty()) continue;

		cmdList->SetComputeRootConstantBufferView(0, m_CullingCbBuffer[slot]->GetGPUVirtualAddress() + i * cbStride);

		UINT numGroups = (static_cast<UINT>(b.instances.size()) + 63) / 64;

		cmdList->Dispatch(numGroups, 1, 1);

	}



	// 8. INDIRECT_ARGUMENT 状態へ遷移

	D3D12_RESOURCE_BARRIER toIndirect[2] = {

		CD3DX12_RESOURCE_BARRIER::Transition(m_IndirectCommandBuffer[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),

		CD3DX12_RESOURCE_BARRIER::Transition(m_CountBuffer[slot].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)

	};

	cmdList->ResourceBarrier(2, toIndirect);



	// 9. Graphics パイプライン・ExecuteIndirect 呼び出し

	cmdList->SetGraphicsRootSignature(DirectXApp::GetCurrent()->GetRootSignature().Get());

	cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);



	for (const auto& b : m_Batches)

	{

		if (b.instances.empty() || !b.key.mesh) continue;



		cmdList->IASetVertexBuffers(0, 1, &b.key.mesh->m_VertexBufferView);

		cmdList->IASetIndexBuffer(&b.key.mesh->m_IndexBufferView);



		if (b.key.material)
		{
			float4x4 vf = *reinterpret_cast<const float4x4*>(&view);
			float4x4 pf = *reinterpret_cast<const float4x4*>(&projection);
			static const float4x4 s_Id = [] {
				float4x4 m{};
				DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(&m), DirectX::XMMatrixIdentity());
				return m;
			}();
			b.key.material->Apply(cmdList, s_Id, vf, pf, false, frameSlot, cbAllocator, b.key.passName, b.key.psoOverride);
		}



		cmdList->ExecuteIndirect(

			m_CommandSignature.Get(),

			static_cast<UINT>(b.instances.size()),

			m_IndirectCommandBuffer[slot].Get(),

			b.instanceOffset * sizeof(IndirectDrawCommand),

			m_CountBuffer[slot].Get(),

			b.countByteOffset

		);

	}



	// 10. リードバック用バッファへコピー

	D3D12_RESOURCE_BARRIER toCopySrc = CD3DX12_RESOURCE_BARRIER::Transition(

		m_CountBuffer[slot].Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE);

	cmdList->ResourceBarrier(1, &toCopySrc);



	cmdList->CopyBufferRegion(m_ReadbackBuffer[slot].Get(), 0, m_CountBuffer[slot].Get(), 0, sizeof(uint32_t) * m_Batches.size());



	// 11. リソースバリアを COMMON へ戻す

	D3D12_RESOURCE_BARRIER toCommon[2] = {

		CD3DX12_RESOURCE_BARRIER::Transition(m_CountBuffer[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),

		CD3DX12_RESOURCE_BARRIER::Transition(m_IndirectCommandBuffer[slot].Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON)

	};

	cmdList->ResourceBarrier(2, toCommon);



	// 12. 計測結果の更新

	auto now = std::chrono::high_resolution_clock::now();

	m_LastStats.cpuRecordTimeMs = std::chrono::duration<float, std::milli>(now - m_FrameStartTime).count();

	m_LastStats.totalInstances = m_TotalInstanceCount;

	m_LastStats.batchCount = static_cast<uint32_t>(m_Batches.size());

	m_LastStats.drawCalls = static_cast<uint32_t>(m_Batches.size());

}



void GpuDrivenRenderer::RecordCpuFallbackTime(uint32_t totalInstances, float cpuTimeMs)

{

	m_LastStats.totalInstances = totalInstances;

	m_LastStats.visibleInstances = totalInstances;

	m_LastStats.culledInstances = 0;

	m_LastStats.batchCount = totalInstances;

	m_LastStats.drawCalls = totalInstances;

	m_LastStats.cpuRecordTimeMs = cpuTimeMs;

}

