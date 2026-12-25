#pragma once

#include <objbase.h>
#include "Core\CoreDefines.h"

namespace Engine
{
	/**
	 * @brief 現在のスレッドで成功した COM 初期化と終了を対にする。
	 * @thread_safety 生成したスレッドで破棄すること。
	 */
	class ComApartment final
	{
	public:
		/** @brief 指定した COINIT フラグで COM を初期化する。 */
		explicit ComApartment(const DWORD flags = COINIT_MULTITHREADED) noexcept
			: result(CoInitializeEx(nullptr, flags))
		{
		}

		~ComApartment()
		{
			if (SUCCEEDED(result))
				CoUninitialize();
		}

		GE_DISABLE_COPY_AND_MOVE(ComApartment);

		const HRESULT result; //!< RPC_E_CHANGED_MODE の許否は使用する API に従う。
	};
}
