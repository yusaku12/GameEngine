#include "Pch.h"
#include "Editor\Effects\ParticleCompositeEditor.h"
#include "Assets\Effects\ParticleEffectAssetManager.h"
#include <imgui.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace Engine
{
	namespace
	{
		constexpr std::size_t MAX_TRACKS = 128;
		constexpr float MAX_TIME = 3600.0f;
		constexpr float MAX_POSITION = 1000000.0f;

		bool validInterval(const float start, const float end) noexcept
		{
			return std::isfinite(start) && std::isfinite(end)
				&& start >= 0.0f && end > start && end <= MAX_TIME;
		}
	}

	void ParticleCompositeEditor::draw(const ParticleEffectAssetHandle handle)
	{
		ImGui::PushID(this);
		if (!(handle == m_handle))
		{
			m_handle = handle;
			m_selected.reset();
			m_dragIndex.reset();
			m_drag = Drag::None;
			m_panX = m_panY = 32.0f;
			m_zoom = 1.0f;
			m_status.clear();
		}

		ParticleEffectAssetManager& manager = ParticleEffectAssetManager::instance();
		const auto asset = manager.get(handle);
		if (!asset)
		{
			m_selected.reset();
			m_dragIndex.reset();
			m_drag = Drag::None;
			m_status = "Particle asset is unavailable or its handle is stale.";
			ImGui::TextWrapped("%s", m_status.c_str());
			ImGui::PopID();
			return;
		}
		if (m_selected && *m_selected >= asset->emitters.size())
			m_selected.reset();
		if (m_dragIndex && *m_dragIndex >= asset->emitters.size())
		{
			m_dragIndex.reset();
			m_drag = Drag::None;
		}

		std::vector<ParticleEmitterTrack> tracks = asset->emitters;
		const auto previousSelection = m_selected;
		bool changed = false;
		bool invalidInput = false;
		ImGui::BeginDisabled(tracks.size() >= MAX_TRACKS);
		if (ImGui::Button("Add emitter"))
		{
			ParticleEmitterTrack track;
			track.name = "Emitter " + std::to_string(tracks.size() + 1);
			track.settings = tracks.empty() ? asset->settings : ParticleEffectSettings{};
			track.nodePosition = Vector2(32.0f + static_cast<float>(tracks.size() % 4) * 210.0f,
				32.0f + static_cast<float>(tracks.size() / 4) * 90.0f);
			tracks.push_back(std::move(track));
			m_selected = tracks.size() - 1;
			changed = true;
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(!m_selected);
		if (ImGui::Button("Remove selected") && m_selected)
		{
			tracks.erase(tracks.begin() + static_cast<std::ptrdiff_t>(*m_selected));
			m_selected.reset();
			m_dragIndex.reset();
			m_drag = Drag::None;
			changed = true;
		}
		ImGui::EndDisabled();
		if (tracks.empty())
			ImGui::TextDisabled("Legacy single emitter. Add an emitter to create a composite.");
		ImGui::TextDisabled("Tracks run in parallel; the end time stops emission, not live particles.");
		ImGui::TextDisabled("Limits: 128 tracks, 1-128 name bytes, 0 <= start < end <= 3600 seconds.");
		ImGui::TextDisabled("Node coordinates: -1000000 to 1000000 on each axis.");

		changed |= drawNodes(tracks);
		changed |= drawTimeline(tracks);

		if (m_selected && *m_selected < tracks.size())
		{
			ParticleEmitterTrack& track = tracks[*m_selected];
			std::array<char, 129> name{};
			std::copy_n(track.name.data(), (std::min)(track.name.size(), name.size() - 1), name.data());
			if (ImGui::InputText("Name", name.data(), name.size()))
			{
				if (name[0] == '\0')
				{
					m_status = "Emitter name must not be empty.";
					invalidInput = true;
				}
				else
				{
					track.name = name.data();
					changed = true;
				}
			}
			float start = track.startTime;
			float end = track.endTime;
			const bool startChanged = ImGui::InputFloat("Start (seconds)", &start);
			const bool endChanged = ImGui::InputFloat("End (seconds)", &end);
			if (startChanged || endChanged)
			{
				if (validInterval(start, end))
				{
					track.startTime = start;
					track.endTime = end;
					changed = true;
				}
				else
				{
					m_status = "Times must be finite and satisfy 0 <= start < end <= 3600.";
					invalidInput = true;
				}
			}
		}
		else
			ImGui::TextDisabled("Select a node or timeline row to edit it.");

		if (changed)
		{
			if (manager.updateEmitters(handle, tracks))
			{
				if (!invalidInput)
					m_status.clear();
			}
			else
			{
				m_selected = previousSelection;
				m_dragIndex.reset();
				m_drag = Drag::None;
				m_status = "Could not publish emitter tracks. See the engine log.";
			}
		}
		if (!m_status.empty())
			ImGui::TextWrapped("%s", m_status.c_str());
		ImGui::PopID();
	}

	bool ParticleCompositeEditor::drawNodes(std::vector<ParticleEmitterTrack>& tracks)
	{
		bool changed = false;
		ImGui::TextUnformatted("Emitter nodes");
		ImGui::BeginChild("Nodes", ImVec2(0.0f, 230.0f), true, ImGuiWindowFlags_NoScrollWithMouse);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const ImVec2 size = ImGui::GetContentRegionAvail();
		ImDrawList* const list = ImGui::GetWindowDrawList();
		const float cell = 64.0f * m_zoom;
		float gridX = std::fmod(m_panX, cell);
		float gridY = std::fmod(m_panY, cell);
		if (gridX < 0.0f) gridX += cell;
		if (gridY < 0.0f) gridY += cell;
		for (float x = gridX; x < size.x; x += cell)
			list->AddLine(ImVec2(origin.x + x, origin.y), ImVec2(origin.x + x, origin.y + size.y),
				IM_COL32(55, 60, 68, 100));
		for (float y = gridY; y < size.y; y += cell)
			list->AddLine(ImVec2(origin.x, origin.y + y), ImVec2(origin.x + size.x, origin.y + y),
				IM_COL32(55, 60, 68, 100));

		const bool hovered = ImGui::IsWindowHovered();
		const ImVec2 mouse = ImGui::GetIO().MousePos;
		if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			for (std::size_t index = tracks.size(); index > 0; --index)
			{
				const auto& position = tracks[index - 1].nodePosition;
				const ImVec2 min(origin.x + m_panX + position.x * m_zoom,
					origin.y + m_panY + position.y * m_zoom);
				const ImVec2 max(min.x + 185.0f * m_zoom, min.y + 65.0f * m_zoom);
				if (ImGui::IsMouseHoveringRect(min, max))
				{
					m_selected = index - 1;
					m_dragIndex = index - 1;
					m_drag = Drag::Node;
					break;
				}
			}
		}
		if (m_drag == Drag::Node && m_dragIndex && *m_dragIndex < tracks.size()
			&& ImGui::IsMouseDragging(ImGuiMouseButton_Left))
		{
			auto& position = tracks[*m_dragIndex].nodePosition;
			const ImVec2 delta = ImGui::GetIO().MouseDelta;
			const float x = std::clamp(position.x + delta.x / m_zoom, -MAX_POSITION, MAX_POSITION);
			const float y = std::clamp(position.y + delta.y / m_zoom, -MAX_POSITION, MAX_POSITION);
			changed = x != position.x || y != position.y;
			position.x = x;
			position.y = y;
		}
		if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle))
		{
			m_panX += ImGui::GetIO().MouseDelta.x;
			m_panY += ImGui::GetIO().MouseDelta.y;
		}
		if (hovered && ImGui::GetIO().MouseWheel != 0.0f)
		{
			const float oldZoom = m_zoom;
			m_zoom = std::clamp(m_zoom * (ImGui::GetIO().MouseWheel > 0.0f ? 1.1f : 0.9f), 0.4f, 2.0f);
			const float scale = m_zoom / oldZoom;
			m_panX = mouse.x - origin.x - (mouse.x - origin.x - m_panX) * scale;
			m_panY = mouse.y - origin.y - (mouse.y - origin.y - m_panY) * scale;
		}
		for (std::size_t index = 0; index < tracks.size(); ++index)
		{
			const auto& track = tracks[index];
			const ImVec2 min(origin.x + m_panX + track.nodePosition.x * m_zoom,
				origin.y + m_panY + track.nodePosition.y * m_zoom);
			const ImVec2 max(min.x + 185.0f * m_zoom, min.y + 65.0f * m_zoom);
			const bool selected = m_selected && *m_selected == index;
			list->AddRectFilled(min, max, selected ? IM_COL32(61, 93, 138, 255) : IM_COL32(47, 53, 62, 255), 7.0f);
			list->AddRect(min, max, selected ? IM_COL32(125, 185, 255, 255) : IM_COL32(105, 115, 128, 255), 7.0f);
			list->PushClipRect(min, max, true);
			list->AddText(ImVec2(min.x + 8.0f, min.y + 8.0f), IM_COL32(245, 245, 245, 255), track.name.c_str());
			list->AddText(ImVec2(min.x + 8.0f, min.y + 28.0f), IM_COL32(185, 195, 208, 255), "Parallel emitter");
			list->PopClipRect();
		}
		if (m_drag == Drag::Node && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			m_drag = Drag::None;
			m_dragIndex.reset();
		}
		ImGui::EndChild();
		ImGui::TextDisabled("Drag nodes; middle-drag to pan, wheel to zoom.");
		return changed;
	}

	bool ParticleCompositeEditor::drawTimeline(std::vector<ParticleEmitterTrack>& tracks)
	{
		bool changed = false;
		ImGui::TextUnformatted("Timeline (seconds)");
		ImGui::BeginChild("Timeline", ImVec2(0.0f, 190.0f), true);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float width = (std::max)(100.0f, ImGui::GetContentRegionAvail().x - 140.0f);
		const float left = origin.x + 140.0f;
		float duration = 5.0f;
		for (const auto& track : tracks)
			duration = (std::max)(duration, track.endTime);
		const float scale = width / duration;
		ImDrawList* const list = ImGui::GetWindowDrawList();
		const bool hovered = ImGui::IsWindowHovered();
		const ImVec2 mouse = ImGui::GetIO().MousePos;
		for (int tick = 0; tick <= 5; ++tick)
		{
			const float x = left + width * static_cast<float>(tick) / 5.0f;
			char label[32]{};
			std::snprintf(label, sizeof(label), "%.2f", duration * static_cast<float>(tick) / 5.0f);
			list->AddText(ImVec2(x, origin.y), IM_COL32(180, 190, 205, 255), label);
		}
		for (std::size_t index = 0; index < tracks.size(); ++index)
		{
			auto& track = tracks[index];
			const float y = origin.y + 24.0f + static_cast<float>(index) * 27.0f;
			const float x1 = left + track.startTime * scale;
			const float x2 = left + track.endTime * scale;
			const bool selected = m_selected && *m_selected == index;
			list->PushClipRect(ImVec2(origin.x, y), ImVec2(left - 5.0f, y + 22.0f), true);
			list->AddText(ImVec2(origin.x, y + 3.0f), IM_COL32(230, 230, 230, 255), track.name.c_str());
			list->PopClipRect();
			list->AddRectFilled(ImVec2(left, y), ImVec2(left + width, y + 20.0f), IM_COL32(45, 50, 58, 255));
			list->AddRectFilled(ImVec2(x1, y + 2.0f), ImVec2((std::max)(x1 + 2.0f, x2), y + 18.0f),
				selected ? IM_COL32(100, 170, 245, 255) : IM_COL32(80, 120, 165, 255));
			if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && mouse.y >= y && mouse.y < y + 20.0f
				&& mouse.x >= origin.x && mouse.x <= left + width)
			{
				m_selected = index;
				if (mouse.x >= x1 - 4.0f && mouse.x <= x2 + 4.0f)
				{
					m_dragIndex = index;
					if (std::abs(mouse.x - x1) <= 5.0f)
						m_drag = Drag::TimelineStart;
					else if (std::abs(mouse.x - x2) <= 5.0f)
						m_drag = Drag::TimelineEnd;
					else
						m_drag = Drag::TimelineBody;
				}
			}
		}
		if (m_dragIndex && *m_dragIndex < tracks.size() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)
			&& (m_drag == Drag::TimelineStart || m_drag == Drag::TimelineEnd || m_drag == Drag::TimelineBody))
		{
			auto& track = tracks[*m_dragIndex];
			const float delta = ImGui::GetIO().MouseDelta.x / scale;
			float start = track.startTime;
			float end = track.endTime;
			if (m_drag == Drag::TimelineStart)
				start = std::clamp(start + delta, 0.0f, std::nextafter(end, 0.0f));
			else if (m_drag == Drag::TimelineEnd)
				end = std::clamp(end + delta, std::nextafter(start, MAX_TIME), MAX_TIME);
			else
			{
				const float offset = std::clamp(delta, -start, MAX_TIME - end);
				start += offset;
				end += offset;
			}
			if (validInterval(start, end) && (start != track.startTime || end != track.endTime))
			{
				track.startTime = start;
				track.endTime = end;
				changed = true;
			}
		}
		if (m_drag != Drag::Node && m_drag != Drag::None && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			m_drag = Drag::None;
			m_dragIndex.reset();
		}
		ImGui::Dummy(ImVec2(140.0f + width, 24.0f + static_cast<float>(tracks.size()) * 27.0f));
		ImGui::EndChild();
		ImGui::TextDisabled("Drag a bar or its edges to move or trim the emission interval.");
		return changed;
	}
}
