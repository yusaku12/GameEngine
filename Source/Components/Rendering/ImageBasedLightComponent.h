#pragma once

#include <span>

#include "Core\GameObject\Component.h"
#include "Core\Serialization\SerializationVersions.h"

namespace Engine
{
	/** @brief Settings for the bundled, prefiltered HDR environment. */
	struct ImageBasedLightSettings
	{
		bool enabled = true; //!< Enables image-based lighting.
		float intensity = 1.0f; //!< Linear radiance multiplier.
		float rotationDegrees = 0.0f; //!< Rotation around world Y in degrees.
		bool showBackground = false; //!< Show the HDR environment in Skybox camera mode.
	};

	/**
	 * @brief Scene-wide fixed HDR image-based light.
	 * @details Multiple active components use the first component in scene traversal order.
	 * @thread_safety Main thread only. LightingFrame captures an immutable copy.
	 */
	class ImageBasedLightComponent final : public Component
	{
	public:
		/** @brief Returns the authored IBL settings. */
		const ImageBasedLightSettings& settings() const noexcept { return m_settings; }
		/** @brief Validates and replaces the IBL settings. */
		bool setSettings(const ImageBasedLightSettings& settings) noexcept;
		/** @brief Returns the serialized payload version. */
		std::uint32_t getPayloadVersion() const noexcept override
		{
			return Serialization::CURRENT_IMAGE_BASED_LIGHT_COMPONENT_VERSION;
		}
		/** @brief Serializes the authored settings. */
		bool serializePayload(std::vector<std::uint8_t>& payload) const override;
		/** @brief Restores and validates an IBL payload. */
		bool deserializePayload(std::uint32_t version, std::span<const std::uint8_t> payload) override;

	protected:
		void onImGui() override;

	private:
		ImageBasedLightSettings m_settings;
	};
}
