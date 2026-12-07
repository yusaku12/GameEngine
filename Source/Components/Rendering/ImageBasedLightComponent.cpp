#include "Pch.h"
#include "Components\Rendering\ImageBasedLightComponent.h"
#include "Core\GameObject\ComponentRegistry.h"
#include "Core\Logging\Logger.h"
#include "Generated\FlatBuffers\ImageBasedLightComponent_generated.h"
#include <imgui.h>

namespace Engine
{
	namespace
	{
		const auto imageBasedLightType =
			ComponentRegistry::instance().registerType<ImageBasedLightComponent>("Image Based Light", false, false, false);
	}

	bool ImageBasedLightComponent::setSettings(const ImageBasedLightSettings& value) noexcept
	{
		if (!std::isfinite(value.intensity) || value.intensity < 0.0f || value.intensity > 10000.0f
			|| !std::isfinite(value.rotationDegrees) || value.rotationDegrees < -360.0f
			|| value.rotationDegrees > 360.0f)
		{
			LOG_ERROR("[Image Based Light] Invalid settings.");
			return false;
		}
		m_settings = value;
		return true;
	}

	bool ImageBasedLightComponent::serializePayload(std::vector<std::uint8_t>& payload) const
	{
		flatbuffers::FlatBufferBuilder builder;
		const auto root = Serialization::CreateImageBasedLightComponentPayload(builder, m_settings.enabled,
			m_settings.intensity, m_settings.rotationDegrees, m_settings.showBackground);
		Serialization::FinishImageBasedLightComponentPayloadBuffer(builder, root);
		payload.assign(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
		return true;
	}

	bool ImageBasedLightComponent::deserializePayload(const std::uint32_t version,
		const std::span<const std::uint8_t> payload)
	{
		flatbuffers::Verifier verifier(payload.data(), payload.size());
		if (version != Serialization::CURRENT_IMAGE_BASED_LIGHT_COMPONENT_VERSION || payload.size() < 8
			|| !Serialization::VerifyImageBasedLightComponentPayloadBuffer(verifier))
		{
			LOG_ERROR("[Image Based Light] Invalid payload.");
			return false;
		}
		const auto* const source = Serialization::GetImageBasedLightComponentPayload(payload.data());
		return setSettings({ source->enabled(), source->intensity(), source->rotation_degrees(),
			source->show_background() });
	}

	void ImageBasedLightComponent::onImGui()
	{
		ImageBasedLightSettings value = m_settings;
		bool changed = ImGui::Checkbox("Enabled", &value.enabled);
		changed |= ImGui::DragFloat("Intensity", &value.intensity, 0.01f, 0.0f, 10000.0f);
		changed |= ImGui::SliderFloat("Rotation (degrees)", &value.rotationDegrees, -360.0f, 360.0f);
		changed |= ImGui::Checkbox("Show Background", &value.showBackground);
		if (changed)
			setSettings(value);
	}
}
