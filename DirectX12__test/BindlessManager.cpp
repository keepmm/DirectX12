#include "BindlessManager.hpp"
#include <stdexcept>

void BindlessManager::Init(ID3D12Device* device)
{
	std::lock_guard<std::mutex> lock(m_Mutex);
	if (m_Heap) return;

	D3D12_DESCRIPTOR_HEAP_DESC desc{};
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	desc.NumDescriptors = kMaxBindlessTextures;
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	desc.NodeMask = 0;

	if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&m_Heap))))
	{
		return;
	}

	m_DescriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	m_NextIndex = 0;

	// インデックス 0 はダミー/フォールバック用として白い1x1または未割り当てSRVを作成
	D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
	nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	nullSrv.Texture2D.MipLevels = 1;
	nullSrv.Texture2D.MostDetailedMip = 0;

	device->CreateShaderResourceView(nullptr, &nullSrv, m_Heap->GetCPUDescriptorHandleForHeapStart());
	m_NextIndex = 1; // 0 はフォールバック用
}

uint32_t BindlessManager::RegisterTexture(ID3D12Device* device, ID3D12Resource* resource, DXGI_FORMAT format, UINT mipLevels)
{
	if (!device || !resource || !m_Heap) return kInvalidIndex;

	std::lock_guard<std::mutex> lock(m_Mutex);
	if (m_NextIndex >= kMaxBindlessTextures)
	{
		return kInvalidIndex; // 容量超過
	}

	uint32_t assignedIndex = m_NextIndex++;

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = format;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = mipLevels > 0 ? mipLevels : 1;
	srvDesc.Texture2D.MostDetailedMip = 0;

	CD3DX12_CPU_DESCRIPTOR_HANDLE cpuHandle(m_Heap->GetCPUDescriptorHandleForHeapStart(), assignedIndex, m_DescriptorSize);
	device->CreateShaderResourceView(resource, &srvDesc, cpuHandle);

	return assignedIndex;
}

CD3DX12_GPU_DESCRIPTOR_HANDLE BindlessManager::GetGpuHandle(uint32_t index) const noexcept
{
	if (!m_Heap || index >= kMaxBindlessTextures) return CD3DX12_GPU_DESCRIPTOR_HANDLE{};
	return CD3DX12_GPU_DESCRIPTOR_HANDLE(m_Heap->GetGPUDescriptorHandleForHeapStart(), index, m_DescriptorSize);
}

CD3DX12_CPU_DESCRIPTOR_HANDLE BindlessManager::GetCpuHandle(uint32_t index) const noexcept
{
	if (!m_Heap || index >= kMaxBindlessTextures) return CD3DX12_CPU_DESCRIPTOR_HANDLE{};
	return CD3DX12_CPU_DESCRIPTOR_HANDLE(m_Heap->GetCPUDescriptorHandleForHeapStart(), index, m_DescriptorSize);
}

CD3DX12_GPU_DESCRIPTOR_HANDLE BindlessManager::GetGpuHeapStart() const noexcept
{
	if (!m_Heap) return CD3DX12_GPU_DESCRIPTOR_HANDLE{};
	return CD3DX12_GPU_DESCRIPTOR_HANDLE(m_Heap->GetGPUDescriptorHandleForHeapStart());
}
