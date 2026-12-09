#pragma once

#include <algorithm>
#include <cmath>
#include <vector>
#include <imgui.h>

namespace Engine::ParticleCurveEditor
{
	/** @brief Inserts a key into the largest available normalized interval. */
	template<typename Key, typename Value>
	void addCurveKey(std::vector<Key>& keys, const Value& value)
	{
		if (keys.empty())
		{
			keys.push_back({ 0.0f, value });
			return;
		}
		float left = 0.0f;
		float bestLeft = 0.0f;
		float bestRight = keys.front().time;
		for (const auto& key : keys)
		{
			if (key.time - left > bestRight - bestLeft)
			{
				bestLeft = left;
				bestRight = key.time;
			}
			left = key.time;
		}
		if (1.0f - left > bestRight - bestLeft)
		{
			bestLeft = left;
			bestRight = 1.0f;
		}
		const float time = (bestLeft + bestRight) * 0.5f;
		const auto position = std::lower_bound(keys.begin(), keys.end(), time,
			[](const Key& key, const float t) { return key.time < t; });
		keys.insert(position, Key{ time, value });
	}

	/** @brief Edits a key position without crossing its neighbors. */
	template<typename Key>
	bool editCurveTime(std::vector<Key>& keys, const std::size_t index)
	{
		const float lower = index == 0 ? 0.0f : std::nextafter(keys[index - 1].time, 1.0f);
		const float upper = index + 1 == keys.size() ? 1.0f : std::nextafter(keys[index + 1].time, 0.0f);
		return ImGui::SliderFloat("Time", &keys[index].time, lower, upper, "%.4f",
			ImGuiSliderFlags_NoRoundToFormat);
	}
}
