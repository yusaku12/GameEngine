#pragma once

#include "Assets\Animation\AnimationClipAsset.h"
#include "Assets\Animation\AnimatorControllerAsset.h"
#include "Assets\Model\ModelTypes.h"

namespace Engine
{
	/**
	 * @brief Dockable editor for Animator Controller graphs and shared Clip events.
	 * @thread_safety Main thread only.
	 */
	class AnimatorControllerEditor
	{
	public:
		/** @brief Draws the editor while visible. */
		void draw(bool& visible);

	private:
		void newAsset(HWND owner);
		void openAsset(HWND owner);
		void saveAsset(HWND owner);
		void chooseClip(HWND owner, AnimatorStateID state);
		void chooseModel(HWND owner);
		void exportClip(HWND owner);
		void selectState(AnimatorStateID id);
		void drawCanvas(float width, float height);
		void drawInspector();
		void drawParameters();
		void drawEvents();
		void addState(float x, float y);
		void addTransition(AnimatorStateID source, AnimatorStateID destination, bool anyState);
		AnimatorState* findState(AnimatorStateID id);
		const AnimatorState* findState(AnimatorStateID id) const;
		void status(std::string message);

		AnimatorControllerHandle m_handle;
		ModelHandle m_model;
		AnimatorControllerAsset m_draft;
		std::shared_ptr<const AnimatorControllerAsset> m_base;
		AnimatorStateID m_selectedState = 0;
		AnimatorStateID m_linkSource = 0;
		bool m_linkAnyState = false;
		float m_panX = 32.0f;
		float m_panY = 32.0f;
		float m_zoom = 1.0f;
		bool m_hasAsset = false;
		bool m_dirty = false;
		std::string m_status;
		AnimationClipHandle m_eventHandle;
		std::shared_ptr<const AnimationClipAsset> m_eventBase;
		std::vector<AnimationEvent> m_events;
		bool m_eventsDirty = false;
	};
}
