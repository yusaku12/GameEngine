#pragma once

namespace Game
{
	/**
	 * @brief ゲーム固有のComponentをSceneの読み込み前に登録する。
	 * @return すべての登録に成功した場合はtrue。
	 * @thread_safety メインスレッドからのみ使用可能。
	 */
	bool registerComponents();
}
