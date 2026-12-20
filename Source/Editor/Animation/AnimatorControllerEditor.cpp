#include "Pch.h"
#include "Editor\Animation\AnimatorControllerEditor.h"
#include "Assets\Animation\AnimationAssetManager.h"
#include "Assets\AssetRegistry.h"
#include "Assets\Model\ModelManager.h"
#include "Assets\Model\Serialization\ModelSerializer.h"
#include "Core\System\Dialog.h"
#include "Core\System\GameSession.h"
#include "Core\Logging\Logging.h"
#include "Core\Threading\MainThreadDispatcher.h"
#include <imgui.h>

namespace Engine
{
	namespace
	{
		template<class T>
		std::uint32_t nextId(const std::vector<T>& values)
		{
			std::uint32_t result = 1;
			for (const T& value : values)
			{
				if (value.id == (std::numeric_limits<std::uint32_t>::max)())
					return 0;
				result = std::max(result, value.id + 1);
			}
			return result;
		}

		bool editName(const char* label, std::string& value)
		{
			std::array<char, 256> buffer{};
			std::copy_n(value.data(), std::min(value.size(), buffer.size() - 1), buffer.data());
			if (!ImGui::InputText(label, buffer.data(), buffer.size()))
				return false;
			value = buffer.data();
			return true;
		}

		AnimatorConditionMode defaultMode(const AnimatorParameterType type)
		{
			switch (type)
			{
			case AnimatorParameterType::Float:
			case AnimatorParameterType::Int: return AnimatorConditionMode::Greater;
			case AnimatorParameterType::Bool: return AnimatorConditionMode::If;
			case AnimatorParameterType::Trigger: return AnimatorConditionMode::Triggered;
			}
			return AnimatorConditionMode::Greater;
		}

		ImVec2 statePosition(const AnimatorState& state, const std::size_t index,
			const ImVec2 origin, const float panX, const float panY, const float zoom)
		{
			const float x = state.editorX.value_or(80.0f + static_cast<float>(index % 3) * 240.0f);
			const float y = state.editorY.value_or(100.0f + static_cast<float>(index / 3) * 130.0f);
			return { origin.x + panX + x * zoom, origin.y + panY + y * zoom };
		}
	}

	void AnimatorControllerEditor::status(std::string message)
	{
		m_status = std::move(message);
		LOG_ERROR("[AnimatorControllerEditor] {}", m_status);
	}

	AnimatorState* AnimatorControllerEditor::findState(const AnimatorStateID id)
	{
		const auto found = std::ranges::find(m_draft.states, id, &AnimatorState::id);
		return found == m_draft.states.end() ? nullptr : &*found;
	}

	const AnimatorState* AnimatorControllerEditor::findState(const AnimatorStateID id) const
	{
		const auto found = std::ranges::find(m_draft.states, id, &AnimatorState::id);
		return found == m_draft.states.end() ? nullptr : &*found;
	}

	void AnimatorControllerEditor::newAsset(const HWND owner)
	{
		if (GameSession::instance().isPlaying())
		{
			status("Cannot create a Controller while playing.");
			return;
		}
		static constexpr std::array filters = {
			FileDialogFilter{ L"Skeleton or Model", L"*.skel;*.skeleton;*.model;*.mdl" } };
		std::vector<std::filesystem::path> paths;
		const DialogResult result = Dialog::openFile(paths, L"Select Controller Skeleton", L"Assets",
			filters, false, owner);
		if (result == DialogResult::Cancel)
			return;
		if (result != DialogResult::Ok || paths.size() != 1)
		{
			status("Skeleton selection failed.");
			return;
		}
		AnimationAssetManager& assets = AnimationAssetManager::instance();
		ModelHandle modelHandle;
		SkeletonHandle skeletonHandle;
		const auto extension = paths.front().extension().wstring();
		if (_wcsicmp(extension.c_str(), L".model") == 0 || _wcsicmp(extension.c_str(), L".mdl") == 0)
		{
			ModelResource saved;
			if (!Serialization::ModelSerializer{}.load(paths.front(), saved) || !saved.skeletonAssetGuid.isValid())
			{
				status("Save the Model with a persistent Skeleton before creating a Controller.");
				return;
			}
			modelHandle = ModelManager::instance().load(paths.front());
			const auto model = ModelManager::instance().get(modelHandle);
			if (!model || model->skeletonAssetGuid != saved.skeletonAssetGuid
				|| model->animationClipGuids != saved.animationClipGuids)
			{
				status("Save the Model with persistent Clip GUIDs before creating a Controller.");
				return;
			}
			skeletonHandle = assets.findSkeletonByGuid(model->skeletonAssetGuid);
		}
		else
			skeletonHandle = assets.loadSkeleton(paths.front());
		const auto skeleton = assets.getSkeleton(skeletonHandle);
		if (!skeleton || (!modelHandle.isValid()
			&& !AssetRegistry::instance().registerExistingGuid(paths.front(), skeleton->guid)))
		{
			status("Select a saved Skeleton or Model. See the engine log.");
			return;
		}
		m_draft = {};
		m_draft.guid = AssetGUID::generate();
		m_draft.name = "Animator Controller";
		m_draft.skeletonGuid = skeleton->guid;
		m_draft.skeletonSignature = skeleton->signature;
		m_draft.layerId = 1;
		m_draft.layerName = "Base Layer";
		m_handle = {};
		m_model = modelHandle;
		m_base.reset();
		m_selectedState = 0;
		m_linkSource = 0;
		m_linkAnyState = false;
		m_hasAsset = true;
		m_dirty = true;
		m_status = "Add a state and assign a compatible saved Clip.";
	}

	void AnimatorControllerEditor::openAsset(const HWND owner)
	{
		if (GameSession::instance().isPlaying())
		{
			status("Cannot open a Controller while playing.");
			return;
		}
		static constexpr std::array filters = { FileDialogFilter{ L"Animator Controller", L"*.animcontroller" } };
		std::vector<std::filesystem::path> paths;
		const DialogResult result = Dialog::openFile(paths, L"Open Animator Controller", L"Assets",
			filters, false, owner);
		if (result == DialogResult::Cancel)
			return;
		if (result != DialogResult::Ok || paths.size() != 1)
		{
			status("Controller selection failed.");
			return;
		}
		AnimationAssetManager& assets = AnimationAssetManager::instance();
		const AnimatorControllerHandle handle = assets.loadController(paths.front());
		const auto asset = assets.getController(handle);
		if (!asset)
		{
			status("Could not load Controller.");
			return;
		}
		m_handle = handle;
		m_model = {};
		m_base = asset;
		m_draft = *asset;
		m_selectedState = 0;
		m_linkSource = 0;
		m_linkAnyState = false;
		m_hasAsset = true;
		m_dirty = false;
		m_status.clear();
	}

	void AnimatorControllerEditor::saveAsset(const HWND owner)
	{
		if (GameSession::instance().isPlaying())
		{
			status("Cannot save a Controller while playing.");
			return;
		}
		AnimationAssetManager& assets = AnimationAssetManager::instance();
		for (const AnimatorState& state : m_draft.states)
		{
			AnimationClipHandle clipHandle = assets.findClipByGuid(state.clipGuid);
			std::filesystem::path path;
			if (!clipHandle.isValid() && AssetRegistry::instance().find(state.clipGuid, path))
				clipHandle = assets.loadClip(state.clipGuid, path);
			const auto clip = assets.getClip(clipHandle);
			const auto model = ModelManager::instance().get(m_model);
			const bool embedded = model && std::ranges::find(model->animationClipGuids, state.clipGuid)
				!= model->animationClipGuids.end();
			if (!clip || clip->skeletonGuid != m_draft.skeletonGuid
				|| clip->skeletonSignature != m_draft.skeletonSignature
				|| (assets.getClipPath(clipHandle).empty() && !embedded))
			{
				status("Every state needs a saved Clip compatible with the Controller Skeleton.");
				return;
			}
		}
		if (m_handle.isValid())
		{
			if (assets.getController(m_handle) != m_base)
			{
				status("Controller was modified elsewhere. Discard this draft and reopen it.");
				return;
			}
			if (!assets.updateController(m_handle, m_draft))
			{
				status("Controller validation or save failed. Check states, parameters and transitions.");
				return;
			}
		}
		else
		{
			std::filesystem::path path;
			static constexpr std::array filters = { FileDialogFilter{ L"Animator Controller", L"*.animcontroller" } };
			const DialogResult result = Dialog::saveFile(path, L"Save Animator Controller",
				L"Assets", L"animcontroller", filters, owner);
			if (result == DialogResult::Cancel)
				return;
			std::error_code error;
			if (result != DialogResult::Ok || path.empty() || std::filesystem::exists(path, error) || error)
			{
				status("Choose a new Controller file; existing files are not overwritten.");
				return;
			}
			m_handle = assets.createController(m_draft);
			if (!m_handle.isValid() || !assets.saveController(m_handle, path))
			{
				if (m_handle.isValid())
					assets.unloadController(m_handle);
				m_handle = {};
				status("Controller validation or save failed. Check states, parameters and transitions.");
				return;
			}
		}
		m_base = assets.getController(m_handle);
		m_draft = *m_base;
		m_dirty = false;
		m_status = "Controller saved.";
	}

	void AnimatorControllerEditor::chooseClip(const HWND owner, const AnimatorStateID stateId)
	{
		if (GameSession::instance().isPlaying())
		{
			status("Cannot change a Clip while playing.");
			return;
		}
		static constexpr std::array filters = { FileDialogFilter{ L"Animation Clip", L"*.anim" } };
		std::vector<std::filesystem::path> paths;
		const DialogResult result = Dialog::openFile(paths, L"Select Animation Clip", L"Assets",
			filters, false, owner);
		if (result == DialogResult::Cancel)
			return;
		AnimatorState* const state = findState(stateId);
		if (result != DialogResult::Ok || paths.size() != 1 || state == nullptr)
		{
			status("Clip selection failed.");
			return;
		}

		AnimationAssetManager& assets = AnimationAssetManager::instance();
		const AnimationClipHandle handle = assets.loadClip(paths.front());
		const auto clip = assets.getClip(handle);
		if (!clip || clip->skeletonGuid != m_draft.skeletonGuid
			|| clip->skeletonSignature != m_draft.skeletonSignature
			|| !AssetRegistry::instance().registerExistingGuid(paths.front(), clip->guid))
		{
			status("Select a compatible saved Clip inside Assets.");
			return;
		}
		state->clipGuid = clip->guid;
		m_dirty = true;
		if (m_selectedState == stateId)
		{
			m_eventHandle = handle;
			m_eventBase = clip;
			m_events = clip->events;
		}
	}

	void AnimatorControllerEditor::chooseModel(const HWND owner)
	{
		if (GameSession::instance().isPlaying())
		{
			status("Cannot change the Model while playing.");
			return;
		}
		static constexpr std::array filters = { FileDialogFilter{ L"Model", L"*.model;*.mdl" } };
		std::vector<std::filesystem::path> paths;
		const DialogResult result = Dialog::openFile(paths, L"Select Model", L"Assets", filters, false, owner);
		if (result == DialogResult::Cancel)
			return;
		ModelResource saved;
		if (result != DialogResult::Ok || paths.size() != 1
			|| !Serialization::ModelSerializer{}.load(paths.front(), saved))
		{
			status("Could not load Model.");
			return;
		}
		const ModelHandle handle = ModelManager::instance().load(paths.front());
		const auto model = ModelManager::instance().get(handle);
		if (!model || saved.skeletonAssetGuid != m_draft.skeletonGuid
			|| model->skeletonAssetGuid != m_draft.skeletonGuid
			|| model->animationClipGuids != saved.animationClipGuids)
		{
			status("Model Skeleton must match and its Clip GUIDs must already be saved.");
			return;
		}
		m_model = handle;
		selectState(m_selectedState);
	}

	void AnimatorControllerEditor::exportClip(const HWND owner)
	{
		if (GameSession::instance().isPlaying())
		{
			status("Cannot export a Clip while playing.");
			return;
		}
		if (!m_eventBase || m_eventsDirty)
			return;
		std::filesystem::path path;
		static constexpr std::array filters = { FileDialogFilter{ L"Animation Clip", L"*.anim" } };
		const DialogResult result = Dialog::saveFile(path, L"Export Shared Animation Clip",
			L"Assets", L"anim", filters, owner);
		if (result == DialogResult::Cancel)
			return;
		std::error_code error;
		if (result != DialogResult::Ok || path.empty() || std::filesystem::exists(path, error) || error)
		{
			status("Choose a new Clip file; existing files are not overwritten.");
			return;
		}
		AnimationAssetManager& assets = AnimationAssetManager::instance();
		if (assets.getClip(m_eventHandle) != m_eventBase || !assets.saveClip(m_eventHandle, path)
			|| !AssetRegistry::instance().registerExistingGuid(path, m_eventBase->guid))
		{
			status("Clip export or registration failed. Inspect the selected file and engine log.");
			return;
		}
		m_status = "Clip exported and registered. Event edits can now be saved.";
	}

	void AnimatorControllerEditor::selectState(const AnimatorStateID id)
	{
		if (m_eventsDirty)
		{
			m_status = "Save or discard Clip event edits before changing selection.";
			return;
		}
		m_selectedState = id;
		m_eventHandle = {};
		m_eventBase.reset();
		m_events.clear();
		const AnimatorState* const state = findState(id);
		if (!state || !state->clipGuid.isValid())
			return;
		AnimationAssetManager& assets = AnimationAssetManager::instance();
		m_eventHandle = assets.findClipByGuid(state->clipGuid);
		std::filesystem::path path;
		if (!m_eventHandle.isValid() && AssetRegistry::instance().find(state->clipGuid, path))
			m_eventHandle = assets.loadClip(state->clipGuid, path);
		m_eventBase = assets.getClip(m_eventHandle);
		if (m_eventBase)
			m_events = m_eventBase->events;
	}

	void AnimatorControllerEditor::addState(const float x, const float y)
	{
		const AnimatorStateID id = nextId(m_draft.states);
		if (id == 0)
		{
			status("State ID space exhausted.");
			return;
		}
		AnimatorState state;
		state.id = id;
		state.name = "State " + std::to_string(id);
		state.editorX = x;
		state.editorY = y;
		m_draft.states.push_back(std::move(state));
		if (m_draft.defaultState == 0)
			m_draft.defaultState = id;
		m_dirty = true;
		selectState(id);
	}

	void AnimatorControllerEditor::addTransition(const AnimatorStateID source,
		const AnimatorStateID destination, const bool anyState)
	{
		const AnimatorTransitionID id = nextId(m_draft.transitions);
		if (id == 0 || !findState(destination) || (!anyState && (!findState(source) || source == destination)))
		{
			status("Transition requires a different destination state.");
			return;
		}
		AnimatorTransition transition;
		transition.id = id;
		transition.sourceState = source;
		transition.destinationState = destination;
		transition.anyState = anyState;
		m_draft.transitions.push_back(std::move(transition));
		m_dirty = true;
	}

	void AnimatorControllerEditor::draw(bool& visible)
	{
		if (!visible)
			return;
		ImGui::SetNextWindowSize(ImVec2(1100.0f, 700.0f), ImGuiCond_FirstUseEver);
		if (!ImGui::Begin("Animator Controller", &visible))
		{
			ImGui::End();
			return;
		}
		ImGui::BeginDisabled(m_dirty || m_eventsDirty);
		if (ImGui::Button("New..."))
		{
			const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([this, owner] { newAsset(owner); });
		}
		ImGui::SameLine();
		if (ImGui::Button("Open..."))
		{
			const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([this, owner] { openAsset(owner); });
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(!m_hasAsset);
		if (ImGui::Button("Save Controller"))
		{
			const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
			MainThreadDispatcher::instance().post([this, owner] { saveAsset(owner); });
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(m_eventsDirty);
		if (ImGui::Button("Discard Controller Edits"))
		{
			if (m_base)
			{
				m_draft = *m_base;
				m_dirty = false;
				m_selectedState = 0;
				m_linkSource = 0;
				m_linkAnyState = false;
			}
			else
			{
				m_hasAsset = false;
				m_dirty = false;
			}
		}
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		if (m_dirty || m_eventsDirty)
			ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "Unsaved: %s%s",
				m_dirty ? "Controller " : "", m_eventsDirty ? "Clip events" : "");
		if (!m_status.empty())
			ImGui::TextWrapped("%s", m_status.c_str());
		if (m_hasAsset)
		{
			if (editName("Controller Name", m_draft.name))
				m_dirty = true;
			ImGui::BeginDisabled(m_eventsDirty);
			if (ImGui::Button("Select Model Clips..."))
			{
				const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
				MainThreadDispatcher::instance().post([this, owner] { chooseModel(owner); });
			}
			ImGui::EndDisabled();
			if (m_model.isValid())
			{
				ImGui::SameLine();
				ImGui::TextDisabled("Model clips available");
			}
			const ImVec2 available = ImGui::GetContentRegionAvail();
			drawCanvas(available.x * 0.6f, available.y);
			ImGui::SameLine();
			ImGui::BeginChild("AnimatorInspector", ImVec2(0, available.y), true);
			drawInspector();
			ImGui::EndChild();
		}
		else
			ImGui::TextDisabled("Create or open a Controller to edit its graph.");
		ImGui::End();
	}

	void AnimatorControllerEditor::drawCanvas(const float width, const float height)
	{
		ImGui::BeginChild("AnimatorCanvas", ImVec2(width, height), true, ImGuiWindowFlags_NoScrollWithMouse);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const ImVec2 size = ImGui::GetContentRegionAvail();
		const bool interactive = !GameSession::instance().isPlaying();
		ImDrawList* const list = ImGui::GetWindowDrawList();
		constexpr float nodeWidth = 175.0f;
		constexpr float nodeHeight = 65.0f;
		const ImVec2 anyPosition(origin.x + m_panX, origin.y + m_panY);
		for (const AnimatorTransition& transition : m_draft.transitions)
		{
			const auto destination = std::ranges::find(m_draft.states, transition.destinationState, &AnimatorState::id);
			const auto source = std::ranges::find(m_draft.states, transition.sourceState, &AnimatorState::id);
			if (destination == m_draft.states.end() || (!transition.anyState && source == m_draft.states.end()))
				continue;
			ImVec2 from = transition.anyState ? anyPosition
				: statePosition(*source, static_cast<std::size_t>(source - m_draft.states.begin()),
					origin, m_panX, m_panY, m_zoom);
			ImVec2 to = statePosition(*destination, static_cast<std::size_t>(destination - m_draft.states.begin()),
				origin, m_panX, m_panY, m_zoom);
			from.x += nodeWidth * m_zoom;
			from.y += nodeHeight * 0.5f * m_zoom;
			to.y += nodeHeight * 0.5f * m_zoom;
			const float curve = std::max(45.0f * m_zoom, std::abs(to.x - from.x) * 0.45f);
			list->AddBezierCubic(from, ImVec2(from.x + curve, from.y),
				ImVec2(to.x - curve, to.y), to, IM_COL32(160, 185, 210, 230), 2.0f);
			list->AddTriangleFilled(to, ImVec2(to.x - 12.0f * m_zoom, to.y - 5.0f * m_zoom),
				ImVec2(to.x - 12.0f * m_zoom, to.y + 5.0f * m_zoom), IM_COL32(200, 215, 230, 255));
		}
		list->AddRectFilled(anyPosition, ImVec2(anyPosition.x + nodeWidth * m_zoom,
			anyPosition.y + nodeHeight * m_zoom), IM_COL32(75, 58, 90, 255), 6.0f);
		list->AddText(ImVec2(anyPosition.x + 8.0f, anyPosition.y + 8.0f), IM_COL32_WHITE, "Any State");
		AnimatorStateID clicked = 0;
		for (std::size_t index = 0; index < m_draft.states.size(); ++index)
		{
			AnimatorState& state = m_draft.states[index];
			const ImVec2 position = statePosition(state, index, origin, m_panX, m_panY, m_zoom);
			const ImVec2 maximum(position.x + nodeWidth * m_zoom, position.y + nodeHeight * m_zoom);
			const bool hovered = interactive && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(position, maximum);
			list->AddRectFilled(position, maximum, state.id == m_selectedState
				? IM_COL32(61, 93, 138, 255) : IM_COL32(47, 53, 62, 255), 6.0f);
			list->AddRect(position, maximum, state.id == m_draft.defaultState
				? IM_COL32(240, 185, 70, 255) : IM_COL32(120, 140, 160, 255), 6.0f);
			list->AddText(ImVec2(position.x + 8.0f, position.y + 8.0f), IM_COL32_WHITE, state.name.c_str());
			if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				clicked = state.id;
			if (hovered && state.id == m_selectedState && m_linkSource == 0 && !m_linkAnyState
				&& ImGui::IsMouseDragging(ImGuiMouseButton_Left))
			{
				state.editorX = state.editorX.value_or(80.0f + static_cast<float>(index % 3) * 240.0f)
					+ ImGui::GetIO().MouseDelta.x / m_zoom;
				state.editorY = state.editorY.value_or(100.0f + static_cast<float>(index / 3) * 130.0f)
					+ ImGui::GetIO().MouseDelta.y / m_zoom;
				m_dirty = true;
			}
		}
		if (clicked != 0)
		{
			if (m_linkSource != 0 || m_linkAnyState)
			{
				addTransition(m_linkSource, clicked, m_linkAnyState);
				m_linkSource = 0;
				m_linkAnyState = false;
			}
			else
				selectState(clicked);
		}
		if (interactive && ImGui::IsWindowHovered())
		{
			if (ImGui::IsMouseDragging(ImGuiMouseButton_Middle))
			{
				m_panX += ImGui::GetIO().MouseDelta.x;
				m_panY += ImGui::GetIO().MouseDelta.y;
			}
			const float wheel = ImGui::GetIO().MouseWheel;
			if (wheel != 0.0f)
			{
				const ImVec2 mouse = ImGui::GetIO().MousePos;
				const float oldZoom = m_zoom;
				m_zoom = std::clamp(m_zoom * (wheel > 0.0f ? 1.1f : 0.9f), 0.4f, 2.0f);
				const float scale = m_zoom / oldZoom;
				m_panX = mouse.x - origin.x - (mouse.x - origin.x - m_panX) * scale;
				m_panY = mouse.y - origin.y - (mouse.y - origin.y - m_panY) * scale;
			}
			if (ImGui::IsMouseClicked(ImGuiMouseButton_Right))
				ImGui::OpenPopup("AnimatorCanvasMenu");
		}
		if (ImGui::BeginPopup("AnimatorCanvasMenu"))
		{
			if (ImGui::MenuItem("Add State", nullptr, false, !m_eventsDirty))
			{
				const ImVec2 mouse = ImGui::GetMousePosOnOpeningCurrentPopup();
				addState((mouse.x - origin.x - m_panX) / m_zoom, (mouse.y - origin.y - m_panY) / m_zoom);
			}
			if (ImGui::MenuItem("Link from Any State"))
			{
				m_linkSource = 0;
				m_linkAnyState = true;
			}
			if (ImGui::MenuItem("Cancel Link"))
			{
				m_linkSource = 0;
				m_linkAnyState = false;
			}
			ImGui::EndPopup();
		}
		ImGui::SetCursorScreenPos(ImVec2(origin.x + 8.0f, origin.y + size.y - 22.0f));
		ImGui::TextDisabled(m_linkSource != 0 || m_linkAnyState
			? "Click destination. Right-click to cancel." : "Right-click to add. Middle-drag to pan; wheel to zoom.");
		ImGui::EndChild();
	}

	void AnimatorControllerEditor::drawInspector()
	{
		AnimatorState* state = findState(m_selectedState);
		if (state)
		{
			ImGui::Text("State %u", state->id);
			m_dirty |= editName("State Name", state->name);
			if (ImGui::InputFloat("State Speed", &state->speed))
				m_dirty = true;
			int wrap = static_cast<int>(state->wrapOverride);
			if (ImGui::Combo("Wrap", &wrap, "Use Clip\0Once\0Loop\0Ping Pong\0"))
			{
				state->wrapOverride = static_cast<AnimatorWrapOverride>(wrap);
				m_dirty = true;
			}
			if (m_eventBase)
				ImGui::TextWrapped("Clip: %s", m_eventBase->name.c_str());
			else
				ImGui::TextDisabled("Clip not selected or not registered.");
			ImGui::BeginDisabled(m_eventsDirty);
			if (ImGui::Button("Choose Clip..."))
			{
				const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
				const AnimatorStateID id = state->id;
				MainThreadDispatcher::instance().post([this, owner, id] { chooseClip(owner, id); });
			}
			const auto model = ModelManager::instance().get(m_model);
			if (model && ImGui::BeginCombo("Model Clip", m_eventBase ? m_eventBase->name.c_str() : "<select>"))
			{
				AnimationAssetManager& assets = AnimationAssetManager::instance();
				for (const AssetGUID& guid : model->animationClipGuids)
				{
					const auto clip = assets.getClip(assets.findClipByGuid(guid));
					if (!clip)
						continue;
					ImGui::PushID(static_cast<int>(&guid - model->animationClipGuids.data()));
					if (ImGui::Selectable(clip->name.c_str(), state->clipGuid == guid))
					{
						state->clipGuid = guid;
						m_dirty = true;
						selectState(state->id);
					}
					ImGui::PopID();
				}
				ImGui::EndCombo();
			}
			ImGui::EndDisabled();
			if (state->id != m_draft.defaultState && ImGui::Button("Set Default"))
			{
				m_draft.defaultState = state->id;
				m_dirty = true;
			}
			ImGui::SameLine();
			if (ImGui::Button("Create Transition"))
			{
				m_linkSource = state->id;
				m_linkAnyState = false;
				m_status = "Click a destination state.";
			}
			ImGui::BeginDisabled(m_eventsDirty);
			if (ImGui::Button("Delete State"))
			{
				const AnimatorStateID id = state->id;
				std::erase_if(m_draft.transitions, [id](const AnimatorTransition& transition)
					{ return transition.destinationState == id || (!transition.anyState && transition.sourceState == id); });
				std::erase_if(m_draft.states, [id](const AnimatorState& value) { return value.id == id; });
				if (m_draft.defaultState == id)
					m_draft.defaultState = m_draft.states.empty() ? 0 : m_draft.states.front().id;
				if (m_linkSource == id)
					m_linkSource = 0;
				selectState(0);
				m_dirty = true;
				state = nullptr;
			}
			ImGui::EndDisabled();
			if (state)
				drawEvents();
		}
		else
			ImGui::TextDisabled("Select a state to edit it.");

		ImGui::Separator();
		if (ImGui::CollapsingHeader("Transitions", ImGuiTreeNodeFlags_DefaultOpen))
		{
			ImGui::TextDisabled("Transitions are evaluated in the order shown.");
			for (std::size_t index = 0; index < m_draft.transitions.size();)
			{
				AnimatorTransition& transition = m_draft.transitions[index];
				const AnimatorState* const source = findState(transition.sourceState);
				const AnimatorState* const destination = findState(transition.destinationState);
				ImGui::PushID(static_cast<int>(transition.id));
				const std::string label = std::string(transition.anyState ? "Any State" : source ? source->name : "<missing>")
					+ " -> " + (destination ? destination->name : "<missing>") + "##transition";
				if (ImGui::TreeNode(label.c_str()))
				{
					if (ImGui::BeginCombo("From", transition.anyState ? "Any State"
						: source ? source->name.c_str() : "<missing>"))
					{
						if (ImGui::Selectable("Any State", transition.anyState))
						{
							transition.anyState = true;
							transition.sourceState = 0;
							m_dirty = true;
						}
						for (const AnimatorState& candidate : m_draft.states)
						{
							ImGui::PushID(static_cast<int>(candidate.id));
							ImGui::BeginDisabled(candidate.id == transition.destinationState);
							if (ImGui::Selectable(candidate.name.c_str(),
								!transition.anyState && candidate.id == transition.sourceState))
							{
								transition.anyState = false;
								transition.sourceState = candidate.id;
								m_dirty = true;
							}
							ImGui::EndDisabled();
							ImGui::PopID();
						}
						ImGui::EndCombo();
					}
					if (ImGui::BeginCombo("To", destination ? destination->name.c_str() : "<missing>"))
					{
						for (const AnimatorState& candidate : m_draft.states)
						{
							ImGui::PushID(static_cast<int>(candidate.id));
							ImGui::BeginDisabled(!transition.anyState && candidate.id == transition.sourceState);
							if (ImGui::Selectable(candidate.name.c_str(), candidate.id == transition.destinationState))
							{
								transition.destinationState = candidate.id;
								m_dirty = true;
							}
							ImGui::EndDisabled();
							ImGui::PopID();
						}
						ImGui::EndCombo();
					}
					if (ImGui::InputFloat("Duration (seconds)", &transition.duration))
						m_dirty = true;
					if (ImGui::Checkbox("Has Exit Time", &transition.hasExitTime))
						m_dirty = true;
					if (transition.hasExitTime && ImGui::SliderFloat("Exit Time", &transition.exitTime, 0.0f, 1.0f))
						m_dirty = true;
					for (std::size_t conditionIndex = 0; conditionIndex < transition.conditions.size();)
					{
						AnimatorCondition& condition = transition.conditions[conditionIndex];
						ImGui::PushID(static_cast<int>(conditionIndex));
						const auto current = std::ranges::find(m_draft.parameters, condition.parameterId, &AnimatorParameter::id);
						if (ImGui::BeginCombo("Parameter", current == m_draft.parameters.end()
							? "<missing>" : current->name.c_str()))
						{
							for (const AnimatorParameter& parameter : m_draft.parameters)
							{
								ImGui::PushID(static_cast<int>(parameter.id));
								if (ImGui::Selectable(parameter.name.c_str(), parameter.id == condition.parameterId))
								{
									condition.parameterId = parameter.id;
									condition.mode = defaultMode(parameter.type);
									m_dirty = true;
								}
								ImGui::PopID();
							}
							ImGui::EndCombo();
						}
						const auto parameter = std::ranges::find(m_draft.parameters, condition.parameterId, &AnimatorParameter::id);
						if (parameter != m_draft.parameters.end())
						{
							if (parameter->type == AnimatorParameterType::Float || parameter->type == AnimatorParameterType::Int)
							{
								int mode = std::clamp(static_cast<int>(condition.mode), 0, 3);
								if (ImGui::Combo("Condition", &mode, "Greater\0Less\0Equals\0Not Equal\0"))
								{
									condition.mode = static_cast<AnimatorConditionMode>(mode);
									m_dirty = true;
								}
								if (parameter->type == AnimatorParameterType::Float)
									m_dirty |= ImGui::InputFloat("Threshold", &condition.floatThreshold);
								else
									m_dirty |= ImGui::InputInt("Threshold", &condition.intThreshold);
							}
							else if (parameter->type == AnimatorParameterType::Bool)
							{
								int mode = condition.mode == AnimatorConditionMode::IfNot ? 1 : 0;
								if (ImGui::Combo("Condition", &mode, "If\0If Not\0"))
								{
									condition.mode = mode == 0 ? AnimatorConditionMode::If : AnimatorConditionMode::IfNot;
									m_dirty = true;
								}
							}
							else
								ImGui::TextDisabled("Triggered");
						}
						if (ImGui::SmallButton("Remove Condition"))
						{
							transition.conditions.erase(transition.conditions.begin() + static_cast<std::ptrdiff_t>(conditionIndex));
							m_dirty = true;
							ImGui::PopID();
							continue;
						}
						ImGui::Separator();
						ImGui::PopID();
						++conditionIndex;
					}
					ImGui::BeginDisabled(m_draft.parameters.empty());
					if (ImGui::SmallButton("Add Condition") && !m_draft.parameters.empty())
					{
						AnimatorCondition condition;
						condition.parameterId = m_draft.parameters.front().id;
						condition.mode = defaultMode(m_draft.parameters.front().type);
						transition.conditions.push_back(condition);
						m_dirty = true;
					}
					ImGui::EndDisabled();
					ImGui::TreePop();
				}
				bool removed = false;
				if (ImGui::SmallButton("Remove"))
				{
					m_draft.transitions.erase(m_draft.transitions.begin() + static_cast<std::ptrdiff_t>(index));
					m_dirty = true;
					removed = true;
				}
				ImGui::SameLine();
				ImGui::BeginDisabled(removed || index == 0);
				if (ImGui::SmallButton("Move Up"))
				{
					std::swap(m_draft.transitions[index], m_draft.transitions[index - 1]);
					m_dirty = true;
				}
				ImGui::EndDisabled();
				ImGui::PopID();
				if (!removed)
					++index;
			}
		}
		drawParameters();
	}

	void AnimatorControllerEditor::drawParameters()
	{
		if (!ImGui::CollapsingHeader("Parameters", ImGuiTreeNodeFlags_DefaultOpen))
			return;
		for (std::size_t index = 0; index < m_draft.parameters.size();)
		{
			AnimatorParameter& parameter = m_draft.parameters[index];
			ImGui::PushID(static_cast<int>(parameter.id));
			ImGui::Text("Parameter %u", parameter.id);
			m_dirty |= editName("Name", parameter.name);
			int type = static_cast<int>(parameter.type);
			if (ImGui::Combo("Type", &type, "Float\0Int\0Bool\0Trigger\0"))
			{
				parameter.type = static_cast<AnimatorParameterType>(type);
				for (AnimatorTransition& transition : m_draft.transitions)
					for (AnimatorCondition& condition : transition.conditions)
						if (condition.parameterId == parameter.id)
							condition.mode = defaultMode(parameter.type);
				m_dirty = true;
			}
			switch (parameter.type)
			{
			case AnimatorParameterType::Float: m_dirty |= ImGui::InputFloat("Default", &parameter.defaultFloat); break;
			case AnimatorParameterType::Int: m_dirty |= ImGui::InputInt("Default", &parameter.defaultInt); break;
			case AnimatorParameterType::Bool: m_dirty |= ImGui::Checkbox("Default", &parameter.defaultBool); break;
			case AnimatorParameterType::Trigger: break;
			}
			const bool referenced = std::ranges::any_of(m_draft.transitions,
				[&parameter](const AnimatorTransition& transition)
				{
					return std::ranges::any_of(transition.conditions,
						[&parameter](const AnimatorCondition& condition) { return condition.parameterId == parameter.id; });
				});
			ImGui::BeginDisabled(referenced);
			if (ImGui::SmallButton("Remove Parameter"))
			{
				m_draft.parameters.erase(m_draft.parameters.begin() + static_cast<std::ptrdiff_t>(index));
				m_dirty = true;
				ImGui::EndDisabled();
				ImGui::PopID();
				continue;
			}
			ImGui::EndDisabled();
			if (referenced && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
				ImGui::SetTooltip("Remove this parameter from transition conditions first.");
			ImGui::Separator();
			ImGui::PopID();
			++index;
		}
		if (ImGui::Button("Add Parameter"))
		{
			const AnimatorParameterID id = nextId(m_draft.parameters);
			if (id == 0)
				status("Parameter ID space exhausted.");
			else
			{
				m_draft.parameters.push_back({ id, "Parameter " + std::to_string(id) });
				m_dirty = true;
			}
		}
	}

	void AnimatorControllerEditor::drawEvents()
	{
		if (!ImGui::CollapsingHeader("Shared Clip Events"))
			return;
		ImGui::TextWrapped("Events belong to the Clip and affect every Controller using it.");
		if (!m_eventBase)
		{
			ImGui::TextDisabled("Select a saved Clip to edit events.");
			return;
		}
		if (AnimationAssetManager::instance().getClipPath(m_eventHandle).empty())
		{
			ImGui::TextWrapped("Export this embedded Clip before editing its shared events.");
			ImGui::BeginDisabled(m_eventsDirty);
			if (ImGui::Button("Export Clip..."))
			{
				const HWND owner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
				MainThreadDispatcher::instance().post([this, owner] { exportClip(owner); });
			}
			ImGui::EndDisabled();
			return;
		}
		for (std::size_t index = 0; index < m_events.size();)
		{
			ImGui::PushID(static_cast<int>(index));
			m_eventsDirty |= ImGui::SliderFloat("Normalized Time", &m_events[index].normalizedTime, 0.0f, 1.0f);
			m_eventsDirty |= ImGui::InputScalar("Event ID", ImGuiDataType_U32, &m_events[index].eventId);
			if (ImGui::SmallButton("Remove Event"))
			{
				m_events.erase(m_events.begin() + static_cast<std::ptrdiff_t>(index));
				m_eventsDirty = true;
				ImGui::PopID();
				continue;
			}
			ImGui::PopID();
			++index;
		}
		if (ImGui::Button("Add Event"))
		{
			m_events.push_back({});
			m_eventsDirty = true;
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(!m_eventsDirty);
		if (ImGui::Button("Save Clip Events"))
		{
			AnimationAssetManager& assets = AnimationAssetManager::instance();
			if (assets.updateClipEvents(m_eventHandle, m_eventBase, m_events))
			{
				m_eventBase = assets.getClip(m_eventHandle);
				m_events = m_eventBase->events;
				m_eventsDirty = false;
				m_status = "Shared Clip events saved.";
			}
			else
				status("Clip events could not be saved; the Clip may have changed or have no standalone file.");
		}
		ImGui::SameLine();
		if (ImGui::Button("Discard Event Edits"))
		{
			m_events = m_eventBase->events;
			m_eventsDirty = false;
		}
		ImGui::EndDisabled();
	}
}
