#pragma once

#include "Assets\Effects\ParticleEffectAsset.h"
#include <optional>
#include <string>
#include <string_view>

namespace Engine
{
	/**
	 * @brief Reusable immediate-mode editor for parallel particle emitter tracks.
	 * @details Call draw inside an ImGui window. Changes are published to the asset
	 * manager, but are not saved to disk. After draw, callers may use selectedIndex()
	 * to edit that track's settings using a fresh manager snapshot and updateEmitters().
	 * Do not update the same asset concurrently with draw: updates replace all tracks.
	 * Track indices are not stable across external insertions or removals.
	 * @thread_safety Main thread only.
	 */
	class ParticleCompositeEditor
	{
	public:
		/** @brief Draws the editor for an existing registered asset. */
		void draw(ParticleEffectAssetHandle handle);

		/** @brief Returns the selected track index, or nullopt when none is selected. */
		std::optional<std::size_t> selectedIndex() const noexcept { return m_selected; }

		/** @brief Returns the asset associated with the current selection. */
		ParticleEffectAssetHandle asset() const noexcept { return m_handle; }

		/** @brief Returns the most recent validation or publication message. */
		std::string_view status() const noexcept { return m_status; }

	private:
		enum class Drag { None, Node, TimelineStart, TimelineEnd, TimelineBody };

		bool drawNodes(std::vector<ParticleEmitterTrack>& tracks);
		bool drawTimeline(std::vector<ParticleEmitterTrack>& tracks);

		ParticleEffectAssetHandle m_handle;
		std::optional<std::size_t> m_selected;
		std::optional<std::size_t> m_dragIndex;
		Drag m_drag = Drag::None;
		float m_panX = 32.0f;
		float m_panY = 32.0f;
		float m_zoom = 1.0f;
		std::string m_status;
	};
}
