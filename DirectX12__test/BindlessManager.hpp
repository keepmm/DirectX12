#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <vector>
#include "Defines.hpp"
#include "d3dx12.h"

/// @brief DirectX 12 Bindless Texture (Descriptor Indexing) 管理クラス
///        シェーダー側に 2048 枚以上のテクスチャ配列 (Texture2D g_BindlessTextures[2048] : register(t0, space1))
///        を一度だけバインドし、マテリアルやUIは整数インデックスだけで任意のテクスチャをサンプリング可能にする。
class BindlessManager
{
public:
	static constexpr uint32_t kMaxBindlessTextures = 2048;
	static constexpr uint32_t kInvalidIndex = 0xFFFFFFFF;

	static BindlessManager& Get()
	{
		static BindlessManager s_Instance;
		return s_Instance;
	}

	void Init(ID3D12Device* device);

	/// @brief テクスチャリソースを Bindless ヒープへ登録し、固有のインデックスを返す
	uint32_t RegisterTexture(ID3D12Device* device, ID3D12Resource* resource, DXGI_FORMAT format, UINT mipLevels = 1);

	ID3D12DescriptorHeap* GetHeap() const noexcept { return m_Heap.Get(); }
	CD3DX12_GPU_DESCRIPTOR_HANDLE GetGpuHandle(uint32_t index) const noexcept;
	CD3DX12_CPU_DESCRIPTOR_HANDLE GetCpuHandle(uint32_t index) const noexcept;
	CD3DX12_GPU_DESCRIPTOR_HANDLE GetGpuHeapStart() const noexcept;

	uint32_t GetRegisteredCount() const noexcept { return m_NextIndex; }
	UINT GetDescriptorSize() const noexcept { return m_DescriptorSize; }

private:
	BindlessManager() = default;

	ComPtr<ID3D12DescriptorHeap> m_Heap;
	UINT m_DescriptorSize = 0;
	uint32_t m_NextIndex = 0;
	std::mutex m_Mutex;
};
