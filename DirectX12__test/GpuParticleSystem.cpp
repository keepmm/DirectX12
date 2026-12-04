#include "GpuParticleSystem.hpp"
#include "Shader.hpp"
#include "DirectX.hpp"
#include <algorithm>

namespace
{
	constexpr UINT Align256(UINT size)
	{
		return (size + 255) & ~255;
	}
}

void GpuParticleSystem::Init(ID3D12Device* device)
{
	if (!device || m_ComputeQueue) return;

	// 1. Compute Command Queue の作成 (Direct Queue とは独立した専用非同期コンピュートキュー)
	D3D12_COMMAND_QUEUE_DESC cqDesc{};
	cqDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
	cqDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	cqDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	if (FAILED(device->CreateCommandQueue(&cqDesc, IID_PPV_ARGS(&m_ComputeQueue))))
	{
		return;
	}

	for (int i = 0; i < RTV_NUM; ++i)
	{
		device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&m_ComputeAlloc[i]));
		device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, m_ComputeAlloc[i].Get(), nullptr, IID_PPV_ARGS(&m_ComputeCmdList[i]));
		m_ComputeCmdList[i]->Close();
	}

	// 2. Async Compute 用 Fence
	device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_AsyncFence));
	m_ComputeFenceValue = 0;

	// 3. パーティクル StructuredBuffer の作成 (UAV & SRV 対応 Default Heap)
	UINT bufferSize = sizeof(ParticleData) * kMaxParticles;
	auto defaultHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
	auto bufferDesc = CD3DX12_RESOURCE_DESC::Buffer(bufferSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	device->CreateCommittedResource(
		&defaultHeap,
		D3D12_HEAP_FLAG_NONE,
		&bufferDesc,
		D3D12_RESOURCE_STATE_COMMON,
		nullptr,
		IID_PPV_ARGS(&m_ParticleBuffer)
	);

	// 4. 定数バッファ (SimCB, RenderCB)
	auto uploadHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
	auto simCbDesc = CD3DX12_RESOURCE_DESC::Buffer(Align256(sizeof(SimCB)));
	auto renderCbDesc = CD3DX12_RESOURCE_DESC::Buffer(Align256(sizeof(RenderCB)));

	for (int i = 0; i < RTV_NUM; ++i)
	{
		device->CreateCommittedResource(
			&uploadHeap,
			D3D12_HEAP_FLAG_NONE,
			&simCbDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr,
			IID_PPV_ARGS(&m_SimCbBuffer[i])
		);
		device->CreateCommittedResource(
			&uploadHeap,
			D3D12_HEAP_FLAG_NONE,
			&renderCbDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr,
			IID_PPV_ARGS(&m_RenderCbBuffer[i])
		);
	}

	// 5. Compute Root Signature & PSO (Root CBV + Root UAV)
	{
		CD3DX12_ROOT_PARAMETER rootParams[2]{};
		rootParams[0].InitAsConstantBufferView(0); // b0 SimCB
		rootParams[1].InitAsUnorderedAccessView(0); // u0 g_Particles

		CD3DX12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Init(_countof(rootParams), rootParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);

		ComPtr<ID3DBlob> blob, errorBlob;
		if (SUCCEEDED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob)))
		{
			device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_ComputeRootSig));
		}

		Shader cs;
		if (cs.LoadFromFile(L"EngineAssets/Shaders/GpuParticleSimCS.hlsl", "SimulateCS", "cs_5_0"))
		{
			D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
			psoDesc.pRootSignature = m_ComputeRootSig.Get();
			psoDesc.CS = cs.GetByteCode();
			device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&m_ComputePso));
		}
	}

	// 6. Graphics Render Root Signature & PSO (Root CBV + Root SRV)
	{
		CD3DX12_ROOT_PARAMETER rootParams[2]{};
		rootParams[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_VERTEX); // b0 FrameCB
		rootParams[1].InitAsShaderResourceView(0, 0, D3D12_SHADER_VISIBILITY_VERTEX); // t0 g_Particles

		CD3DX12_ROOT_SIGNATURE_DESC rsDesc{};
		rsDesc.Init(_countof(rootParams), rootParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);

		ComPtr<ID3DBlob> blob, errorBlob;
		if (SUCCEEDED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errorBlob)))
		{
			device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_RenderRootSig));
		}

		Shader vs, ps;
		bool vsOk = vs.LoadFromFile(L"EngineAssets/Shaders/GpuParticleRender.hlsl", "ParticleVS", "vs_5_0");
		bool psOk = ps.LoadFromFile(L"EngineAssets/Shaders/GpuParticleRender.hlsl", "ParticlePS", "ps_5_0");

		if (vsOk && psOk)
		{
			D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
			psoDesc.pRootSignature = m_RenderRootSig.Get();
			psoDesc.VS = vs.GetByteCode();
			psoDesc.PS = ps.GetByteCode();

			// ビルボード加算ブレンド
			D3D12_BLEND_DESC blendDesc = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
			blendDesc.RenderTarget[0].BlendEnable = TRUE;
			blendDesc.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
			blendDesc.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
			blendDesc.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
			blendDesc.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
			blendDesc.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
			blendDesc.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
			blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
			psoDesc.BlendState = blendDesc;

			psoDesc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
			psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // 両面描画

			// 深度テスト有効・書き込み無効 (奥にあるものは隠れるが、パーティクル同士は重なり合う)
			psoDesc.DepthStencilState.DepthEnable = TRUE;
			psoDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
			psoDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;

			psoDesc.SampleMask = UINT_MAX;
			psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			psoDesc.NumRenderTargets = 1;
			psoDesc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT; // HDRシーン直接出力
			psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
			psoDesc.SampleDesc.Count = 1;

			device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_RenderPso));
		}
	}
}

void GpuParticleSystem::Emit(
	const float3& pos,
	const float3& vel,
	const float4& color,
	float size,
	float life,
	uint32_t count,
	uint32_t type)
{
	std::lock_guard<std::mutex> lock(m_EmitMutex);
	m_PendingEmits.push_back({ pos, vel, color, size, life, count, type });
}

void GpuParticleSystem::DispatchAsyncCompute(
	float dt,
	float totalTime,
	const DirectX::XMFLOAT4X4& viewProj,
	const DirectX::XMFLOAT3& camPos,
	const DirectX::XMFLOAT3& camRight,
	const DirectX::XMFLOAT3& camUp,
	UINT frameSlot)
{
	if (!m_ComputeQueue || !m_ComputePso) return;

	UINT slot = frameSlot % RTV_NUM;
	auto alloc = m_ComputeAlloc[slot];
	auto cmdList = m_ComputeCmdList[slot];

	alloc->Reset();
	cmdList->Reset(alloc.Get(), m_ComputePso.Get());

	// SimCB 更新
	SimCB sim{};
	sim.viewProj = viewProj;
	sim.camPos = camPos;
	sim.deltaTime = (std::min)(dt, 0.05f);
	sim.camRight = camRight;
	sim.totalTime = totalTime;
	sim.camUp = camUp;
	sim.maxParticles = kMaxParticles;

	{
		std::lock_guard<std::mutex> lock(m_EmitMutex);
		if (!m_PendingEmits.empty())
		{
			const auto& e = m_PendingEmits.back();
			sim.emitPos = { e.pos.x, e.pos.y, e.pos.z, 1.0f };
			sim.emitVelocity = { e.vel.x, e.vel.y, e.vel.z, 0.0f };
			sim.emitColor = { e.color.x, e.color.y, e.color.z, e.color.w };
			sim.emitSize = e.size;
			sim.emitCount = e.count;
			sim.emitType = e.type;
			sim.emitLife = e.life;
			m_PendingEmits.pop_back();
		}
		else
		{
			sim.emitCount = 0;
		}
	}

	void* pSimData = nullptr;
	if (SUCCEEDED(m_SimCbBuffer[slot]->Map(0, nullptr, &pSimData)))
	{
		memcpy(pSimData, &sim, sizeof(sim));
		m_SimCbBuffer[slot]->Unmap(0, nullptr);
	}

	// バリア: COMMON -> UAV
	CD3DX12_RESOURCE_BARRIER toUav = CD3DX12_RESOURCE_BARRIER::Transition(
		m_ParticleBuffer.Get(),
		D3D12_RESOURCE_STATE_COMMON,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS
	);
	cmdList->ResourceBarrier(1, &toUav);

	cmdList->SetComputeRootSignature(m_ComputeRootSig.Get());
	cmdList->SetComputeRootConstantBufferView(0, m_SimCbBuffer[slot]->GetGPUVirtualAddress());
	cmdList->SetComputeRootUnorderedAccessView(1, m_ParticleBuffer->GetGPUVirtualAddress());

	// ディスパッチ (256スレッド単位)
	UINT numGroups = (kMaxParticles + 255) / 256;
	cmdList->Dispatch(numGroups, 1, 1);

	// バリア: UAV -> COMMON
	CD3DX12_RESOURCE_BARRIER toCommon = CD3DX12_RESOURCE_BARRIER::Transition(
		m_ParticleBuffer.Get(),
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		D3D12_RESOURCE_STATE_COMMON
	);
	cmdList->ResourceBarrier(1, &toCommon);

	cmdList->Close();

	// Compute Queue で実行！
	ID3D12CommandList* ppLists[] = { cmdList.Get() };
	m_ComputeQueue->ExecuteCommandLists(1, ppLists);

	// 非同期シミュレーション完了をシグナル
	++m_ComputeFenceValue;
	m_ComputeQueue->Signal(m_AsyncFence.Get(), m_ComputeFenceValue);
}

void GpuParticleSystem::Render(ID3D12GraphicsCommandList* cmdList, const RenderContext& ctx)
{
	if (!cmdList || !m_RenderPso) return;

	// Graphics Queue が Compute Queue のシミュレーション完了を GPU 上で待機
	if (auto* app = DirectXApp::GetCurrent())
	{
		app->GetCommandQueue()->Wait(m_AsyncFence.Get(), m_ComputeFenceValue);
	}

	UINT slot = ctx.frameIndex % RTV_NUM;

	// RenderCB 更新
	DirectX::XMMATRIX v = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&ctx.view));
	DirectX::XMMATRIX p = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&ctx.projection));
	DirectX::XMMATRIX vp = DirectX::XMMatrixMultiply(v, p);

	// カメラの右・上ベクトル (ビュー行列の逆行列から抽出)
	DirectX::XMMATRIX invV = DirectX::XMMatrixInverse(nullptr, v);
	DirectX::XMFLOAT4X4 invVMat{};
	DirectX::XMStoreFloat4x4(&invVMat, invV);

	RenderCB rcb{};
	DirectX::XMStoreFloat4x4(&rcb.viewProj, vp);
	rcb.cameraPos = { invVMat._41, invVMat._42, invVMat._43, 1.0f };
	rcb.cameraRight = { invVMat._11, invVMat._12, invVMat._13, 0.0f };
	rcb.cameraUp = { invVMat._21, invVMat._22, invVMat._23, 0.0f };

	void* pRenderData = nullptr;
	if (SUCCEEDED(m_RenderCbBuffer[slot]->Map(0, nullptr, &pRenderData)))
	{
		memcpy(pRenderData, &rcb, sizeof(rcb));
		m_RenderCbBuffer[slot]->Unmap(0, nullptr);
	}

	// バリア: COMMON -> PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE
	CD3DX12_RESOURCE_BARRIER toSrv = CD3DX12_RESOURCE_BARRIER::Transition(
		m_ParticleBuffer.Get(),
		D3D12_RESOURCE_STATE_COMMON,
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
	);
	cmdList->ResourceBarrier(1, &toSrv);

	cmdList->SetPipelineState(m_RenderPso.Get());
	cmdList->SetGraphicsRootSignature(m_RenderRootSig.Get());

	cmdList->SetGraphicsRootConstantBufferView(0, m_RenderCbBuffer[slot]->GetGPUVirtualAddress());
	cmdList->SetGraphicsRootShaderResourceView(1, m_ParticleBuffer->GetGPUVirtualAddress());

	cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

	// 1 パーティクルにつき 4 頂点のビルボード四角形を描画 (頂点バッファ不要)
	cmdList->DrawInstanced(kMaxParticles * 4, 1, 0, 0);

	// バリア戻し
	CD3DX12_RESOURCE_BARRIER toCommon = CD3DX12_RESOURCE_BARRIER::Transition(
		m_ParticleBuffer.Get(),
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		D3D12_RESOURCE_STATE_COMMON
	);
	cmdList->ResourceBarrier(1, &toCommon);

	if (auto* app = DirectXApp::GetCurrent())
	{
		cmdList->SetGraphicsRootSignature(app->GetRootSignature().Get());
	}
}
