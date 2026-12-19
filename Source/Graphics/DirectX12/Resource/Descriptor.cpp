#include "Pch.h"
#include "Graphics\DirectX12\Resource\Descriptor.h"
#include "Graphics\DirectX12\Command\Fence.h"
#include "Core\Logging\Logger.h"

namespace Engine
{
	bool DX12DescriptorHeap::initialize(ID3D12Device& device, const DX12DescriptorHeapConfig& config,
		const DX12Fence* const usageFence)
	{
		if (m_heap != nullptr && m_usageFence != nullptr)
		{
			const std::uint64_t fenceValue = m_usageFence->getLastSignaledValue();
			if (fenceValue != 0 && !m_usageFence->isComplete(fenceValue)
				&& !m_usageFence->waitOnCpu(fenceValue))
			{
				LOG_ERROR("[DX12] GPU完了を確認できないためDescriptor Heapを再初期化できません");
				return false;
			}
		}
		finalize();

		if (config.capacity == 0)
		{
			LOG_ERROR("[DX12] Descriptor Heap の容量は 1 以上である必要があります");
			return false;
		}

		switch (config.type)
		{
		case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
		case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
		case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
		case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
			break;
		default:
			LOG_ERROR("[DX12] Descriptor Heap の種別が不正です");
			return false;
		}

		const bool shaderVisibleType = config.type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
			|| config.type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
		if (config.shaderVisible && !shaderVisibleType)
		{
			LOG_ERROR("[DX12] RTV/DSV Descriptor Heap を Shader Visible にすることはできません");
			return false;
		}
		if (config.shaderVisible && usageFence == nullptr)
		{
			LOG_ERROR("[DX12] Shader Visible Descriptor HeapにはGPU使用Fenceが必要です");
			return false;
		}

		try
		{
			m_allocated.assign(config.capacity, 0);
			m_freeIndices.reserve(config.capacity);
			m_retiredDescriptors.reserve(config.capacity);
		}
		catch (const std::bad_alloc&)
		{
			LOG_ERROR("[DX12] Descriptor Heap の割り当て管理領域を確保できません");
			finalize();
			return false;
		}
		catch (const std::length_error&)
		{
			LOG_ERROR("[DX12] Descriptor Heap の割り当て管理容量が上限を超えています");
			finalize();
			return false;
		}

		D3D12_DESCRIPTOR_HEAP_DESC description{};
		description.Type = config.type;
		description.NumDescriptors = config.capacity;
		description.Flags = config.shaderVisible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		description.NodeMask = 0;

		const HRESULT result = device.CreateDescriptorHeap(&description, IID_PPV_ARGS(&m_heap));
		if (FAILED(result))
		{
			LOG_ERROR("[DX12] Descriptor Heap の作成に失敗しました (HRESULT: 0x{:08X})", static_cast<unsigned long>(result));
			finalize();
			return false;
		}

		m_cpuStart = m_heap->GetCPUDescriptorHandleForHeapStart();
		if (config.shaderVisible)
			m_gpuStart = m_heap->GetGPUDescriptorHandleForHeapStart();

		const std::uint32_t descriptorSize = device.GetDescriptorHandleIncrementSize(config.type);
		if (descriptorSize == 0)
		{
			LOG_ERROR("[DX12] Descriptor Heap のDescriptor幅を取得できません");
			finalize();
			return false;
		}

		m_descriptorSize = descriptorSize;
		m_capacity = config.capacity;
		m_shaderVisible = config.shaderVisible;
		m_usageFence = config.shaderVisible ? usageFence : nullptr;
		return true;
	}

	void DX12DescriptorHeap::finalize()
	{
		m_heap.Reset();
		m_cpuStart = {};
		m_gpuStart = {};
		m_descriptorSize = 0;
		m_usageFence = nullptr;
		m_capacity = 0;
		m_nextIndex = 0;
		m_allocatedCount = 0;
		m_freeIndices.clear();
		m_retiredDescriptors.clear();
		m_allocated.clear();
		m_shaderVisible = false;
	}

	std::optional<DX12GpuDescriptorHandle> DX12DescriptorHeap::gpuHandle(const std::uint32_t index) const noexcept
	{
		if (m_heap == nullptr || !m_shaderVisible || index >= m_capacity
			|| index >= m_allocated.size() || m_allocated[index] != 1 || m_descriptorSize == 0)
			return std::nullopt;
		const SIZE_T offset = static_cast<SIZE_T>(index) * m_descriptorSize;
		return DX12GpuDescriptorHandle{
			.native = { m_gpuStart.ptr + offset },
			.index = index,
		};
	}

	std::optional<DX12DescriptorAllocation> DX12DescriptorHeap::allocate()
	{
		collectRetiredDescriptors();
		if (m_heap == nullptr)
		{
			LOG_ERROR("[DX12] 未初期化の Descriptor Heap から割り当てようとしました");
			return std::nullopt;
		}

		if (m_freeIndices.empty() && m_nextIndex == m_capacity)
		{
			LOG_ERROR("[DX12] Descriptor Heap の容量が不足しています (容量: {})", m_capacity);
			return std::nullopt;
		}

		const std::uint32_t index = m_freeIndices.empty() ? m_nextIndex++ : m_freeIndices.back();
		if (!m_freeIndices.empty())
			m_freeIndices.pop_back();

		const SIZE_T offset = static_cast<SIZE_T>(index) * m_descriptorSize;
		DX12DescriptorAllocation allocation{};
		allocation.cpu.native.ptr = m_cpuStart.ptr + offset;
		allocation.cpu.index = index;
		if (m_shaderVisible)
		{
			allocation.gpu = DX12GpuDescriptorHandle{
				.native = { m_gpuStart.ptr + offset },
				.index = index,
			};
		}

		m_allocated[index] = 1;
		++m_allocatedCount;
		return allocation;
	}

	bool DX12DescriptorHeap::release(const std::uint32_t index)
	{
		if (m_heap == nullptr || index >= m_nextIndex || m_allocated[index] != 1)
		{
			LOG_ERROR("[DX12] 未割り当てまたは解放済みの Descriptor slot を解放しようとしました (Index: {})",
				index);
			return false;
		}

		--m_allocatedCount;
		const std::uint64_t fenceValue = m_usageFence != nullptr ? m_usageFence->getLastSignaledValue() : 0;
		if (fenceValue != 0 && !m_usageFence->isComplete(fenceValue))
		{
			m_allocated[index] = 2;
			m_retiredDescriptors.push_back({ index, fenceValue });
		}
		else
		{
			m_allocated[index] = 0;
			m_freeIndices.push_back(index);
		}
		return true;
	}

	void DX12DescriptorHeap::collectRetiredDescriptors()
	{
		for (auto entry = m_retiredDescriptors.begin(); entry != m_retiredDescriptors.end();)
		{
			if (m_usageFence == nullptr || m_usageFence->isComplete(entry->fenceValue))
			{
				m_allocated[entry->index] = 0;
				m_freeIndices.push_back(entry->index);
				entry = m_retiredDescriptors.erase(entry);
			}
			else
			{
				++entry;
			}
		}
	}

	bool DX12ShaderVisibleDescriptorHeaps::initialize(ID3D12Device& device, const DX12Fence& usageFence)
	{
		if (!finalize())
			return false;

		m_usageFence = &usageFence;
		if (!m_resourceHeap.initialize(device, {
				.type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
				.capacity = RESOURCE_CAPACITY,
				.shaderVisible = true,
			}, &usageFence)
			|| !m_samplerHeap.initialize(device, {
				.type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
				.capacity = SAMPLER_CAPACITY,
				.shaderVisible = true,
			}, &usageFence))
		{
			LOG_ERROR("[DX12] Shared shader-visible descriptor heaps could not be initialized.");
			m_resourceHeap.finalize();
			m_samplerHeap.finalize();
			m_usageFence = nullptr;
			return false;
		}
		return true;
	}

	bool DX12ShaderVisibleDescriptorHeaps::finalize()
	{
		if (m_usageFence != nullptr)
		{
			const std::uint64_t fenceValue = m_usageFence->getLastSignaledValue();
			if (fenceValue != 0 && !m_usageFence->isComplete(fenceValue)
				&& !m_usageFence->waitOnCpu(fenceValue))
			{
				LOG_ERROR("[DX12] GPU完了を確認できないため共有Descriptor Heapを解放できません");
				return false;
			}
		}
		m_resourceHeap.finalize();
		m_samplerHeap.finalize();
		m_usageFence = nullptr;
		return true;
	}

	bool DX12ShaderVisibleDescriptorHeaps::bind(ID3D12GraphicsCommandList& commandList) const
	{
		ID3D12DescriptorHeap* const heaps[]{
			m_resourceHeap.get(),
			m_samplerHeap.get(),
		};
		if (heaps[0] == nullptr || heaps[1] == nullptr)
		{
			LOG_ERROR("[DX12] Shared shader-visible descriptor heaps are not initialized.");
			return false;
		}
		commandList.SetDescriptorHeaps(2, heaps);
		return true;
	}
} // namespace Engine