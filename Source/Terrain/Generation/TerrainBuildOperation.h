#pragma once

#include <coroutine>
#include <exception>
#include <limits>
#include <utility>
#include "Core\Logging\Logger.h"
#include "Graphics\DirectX12\Command\Fence.h"

namespace Engine
{
	/**
	 * @brief Lazy terrain continuation; retain until completion, including after cancellation.
	 * @thread_safety Start, resume, inspect and destroy on the same terrain worker thread.
	 */
	class TerrainBuildOperation final
	{
	public:
		struct promise_type;
		using Handle = std::coroutine_handle<promise_type>;

		struct promise_type
		{
			bool value = false;
			std::exception_ptr error;
			std::coroutine_handle<> continuation;

			TerrainBuildOperation get_return_object() noexcept { return TerrainBuildOperation(Handle::from_promise(*this)); }
			std::suspend_always initial_suspend() const noexcept { return {}; }
			struct FinalAwaiter
			{
				bool await_ready() const noexcept { return false; }
				std::coroutine_handle<> await_suspend(Handle handle) const noexcept
				{
					return handle.promise().continuation ? handle.promise().continuation : std::noop_coroutine();
				}
				void await_resume() const noexcept {}
			};
			FinalAwaiter final_suspend() const noexcept { return {}; }
			void return_value(bool result) noexcept { value = result; }
			void unhandled_exception() noexcept { error = std::current_exception(); }
		};

		TerrainBuildOperation(const TerrainBuildOperation&) = delete;
		TerrainBuildOperation& operator=(const TerrainBuildOperation&) = delete;
		TerrainBuildOperation(TerrainBuildOperation&& other) noexcept : m_handle(std::exchange(other.m_handle, {})) {}
		TerrainBuildOperation& operator=(TerrainBuildOperation&&) = delete;
		~TerrainBuildOperation() { if (m_handle) m_handle.destroy(); }

		/** @brief Starts a lazy operation once. Nested operations transfer their continuations. */
		void start() { m_handle.resume(); }
		/** @brief Reports completion; a cancelled GPU submission must still retire before destruction. */
		bool done() const noexcept { return m_handle.done(); }
		/** @brief Gets the completed result, propagating errors to the existing terrain worker error handler. */
		bool result() const
		{
			if (!done())
			{
				LOG_ERROR("[TerrainGeneration] Cannot inspect an unfinished terrain operation.");
				return false;
			}
			if (m_handle.promise().error)
				std::rethrow_exception(m_handle.promise().error);
			return m_handle.promise().value;
		}
		/** @brief Runs an operation without an asynchronous execution context, preserving synchronous APIs. */
		bool finishSynchronously()
		{
			start();
			return result();
		}
		struct Awaiter
		{
			Handle handle;
			bool await_ready() const noexcept { return handle.done(); }
			Handle await_suspend(std::coroutine_handle<> parent) const noexcept
			{
				handle.promise().continuation = parent;
				return handle;
			}
			bool await_resume() const
			{
				if (handle.promise().error)
					std::rethrow_exception(handle.promise().error);
				return handle.promise().value;
			}
		};
		/** @brief Transfers execution to a nested operation without allocating another thread. */
		Awaiter operator co_await() const noexcept { return { m_handle }; }
	private:
		explicit TerrainBuildOperation(Handle handle) noexcept : m_handle(handle) {}
		Handle m_handle;
	};

	/**
	 * @brief Nonblocking GPU fence continuation, polled by the dedicated terrain worker.
	 * @details Does not wait on a GPU event. Backend ownership/locks stay in the suspended operation;
	 * only that worker may resume it, and submitted work must retire even after cancellation.
	 * @thread_safety Worker thread only.
	 */
	class TerrainBuildExecution final
	{
	public:
		struct Awaiter
		{
			TerrainBuildExecution& execution;
			DX12Fence& fence;
			std::uint64_t value;
			bool await_ready() const noexcept { return execution.ready(fence, value); }
			void await_suspend(std::coroutine_handle<> handle) const noexcept
			{
				execution.m_fence = &fence;
				execution.m_value = value;
				execution.m_continuation = handle;
			}
			bool await_resume() const noexcept
			{
				execution.m_fence = nullptr;
				execution.m_continuation = {};
				return !execution.m_failed;
			}
		};
		/** @brief Suspends until a signaled GPU fence completes, or reports device removal. */
		Awaiter completion(DX12Fence& fence, std::uint64_t value) noexcept
		{
			m_failed = false;
			return { *this, fence, value };
		}
		/** @brief Resumes only a completed GPU continuation; false means it remains pending. */
		bool resumeIfReady()
		{
			if (!m_continuation || !ready(*m_fence, m_value))
				return false;
			const auto continuation = m_continuation;
			continuation.resume();
			return true;
		}
	private:
		bool ready(const DX12Fence& fence, std::uint64_t value) noexcept
		{
			if (value == 0 || !fence.get())
			{
				LOG_ERROR("[TerrainGeneration] GPU completion requires an initialized fence and nonzero signal.");
				m_failed = true;
				return true;
			}
			const auto completed = fence.getCompletedValue();
			if (completed == (std::numeric_limits<std::uint64_t>::max)())
			{
				LOG_ERROR("[TerrainGeneration] GPU device removed while awaiting terrain completion.");
				m_failed = true;
				return true;
			}
			return completed >= value;
		}
		DX12Fence* m_fence = nullptr;
		std::uint64_t m_value = 0;
		std::coroutine_handle<> m_continuation;
		bool m_failed = false;
	};
}
