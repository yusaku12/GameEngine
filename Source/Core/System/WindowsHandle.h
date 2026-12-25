#pragma once

#include <memory>
#include <windows.h>

namespace Engine
{
	/**
	 * @brief Win32 HANDLEをCloseHandleで解放するDeleter。
	 * @details nullptrとINVALID_HANDLE_VALUEは解放しない。
	 * @thread_safety Thread-safe.
	 */
	struct WindowsHandleDeleter
	{
		void operator()(void* handle) const noexcept
		{
			if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
				CloseHandle(handle);
		}
	};

	/**
	 * @brief Win32 HANDLEを単独所有するRAII型。
	 * @thread_safety Not thread-safe. Access must be synchronized externally.
	 */
	using UniqueWindowsHandle = std::unique_ptr<void, WindowsHandleDeleter>;
} // namespace Engine
