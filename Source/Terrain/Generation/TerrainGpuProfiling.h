#pragma once

#include <optional>
#include "Graphics\DirectX12\Diagnostics\GpuProfiler.h"

namespace Engine
{
	/** @brief Tracks one optional compute timestamp pair until submission or cancellation. */
	class TerrainGpuTimestamp final
	{
	public:
		TerrainGpuTimestamp() = default;
		GE_DISABLE_COPY_AND_MOVE(TerrainGpuTimestamp);
		/** @brief Discards an unsubmitted measurement. Submitted queries remain owned by the profiler. */
		~TerrainGpuTimestamp()
		{
			if (m_profiler && !m_pending)
				m_profiler->cancelFrame(0);
		}

		/** @brief Starts a query pair; a null profiler disables this measurement. */
		bool begin(DX12GpuProfiler* profiler, DX12CommandList& commands)
		{
			if (!profiler)
				return true;
			if (!profiler->beginFrame(0, 1, commands))
				return false;
			m_profiler = profiler;
			return true;
		}

		/** @brief Records the ending query and resolve. */
		bool end(DX12CommandList& commands) const
		{
			return !m_profiler || m_profiler->endFrame(0, commands);
		}

		/** @brief Associates the submitted query with its queue fence. */
		bool submit(const std::uint64_t fenceValue)
		{
			if (!m_profiler)
				return true;
			if (!m_profiler->markSubmitted(0, fenceValue))
				return false;
			m_pending = true;
			return true;
		}

		/** @brief Accumulates a completed query into the supplied GPU time. */
		bool collect(std::optional<double>& milliseconds)
		{
			if (!m_profiler)
				return true;
			bool available = false;
			std::uint64_t frameId = 0;
			double value = 0;
			if (!m_profiler->collect(0, available, frameId, value) || !available || frameId != 1)
				return false;
			m_pending = false;
			m_profiler = nullptr;
			milliseconds = milliseconds.value_or(0.0) + value;
			return true;
		}

	private:
		DX12GpuProfiler* m_profiler = nullptr;
		bool m_pending = false;
	};
}
