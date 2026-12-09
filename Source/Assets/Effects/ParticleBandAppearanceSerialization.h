#pragma once

#include "Assets\Effects\ParticleEffectAsset.h"
#include "Core\Containers\String.h"
#include "Core\Logging\Logger.h"
#include "Generated\FlatBuffers\ParticleBandAppearance_generated.h"
#include <cmath>
#include <string_view>
#include <utility>

namespace Engine::ParticleBandAppearanceData
{
	inline constexpr std::size_t MAX_KEYS = 32;

	inline bool isDefault(const ParticleBandAppearance& value) noexcept
	{
		return value.texturePath.empty() && value.uvScroll.x == 0.0f && value.uvScroll.y == 0.0f
			&& value.width.empty() && value.color.empty();
	}

	inline bool isValid(const ParticleBandAppearance& value) noexcept
	{
		if (value.texturePath.native().find(L'\0') != std::wstring::npos
			|| !std::isfinite(value.uvScroll.x) || !std::isfinite(value.uvScroll.y)
			|| std::abs(value.uvScroll.x) > 10000.0f || std::abs(value.uvScroll.y) > 10000.0f
			|| value.width.size() > MAX_KEYS || value.color.size() > MAX_KEYS)
			return false;
		const auto validTimes = [](const auto& keys)
			{
				float previous = -1.0f;
				for (const auto& key : keys)
				{
					if (!std::isfinite(key.time) || key.time < 0.0f || key.time > 1.0f
						|| key.time <= previous)
						return false;
					previous = key.time;
				}
				return true;
			};
		if (!validTimes(value.width) || !validTimes(value.color))
			return false;
		for (const auto& key : value.width)
			if (!std::isfinite(key.value) || key.value < 0.0f || key.value > 100.0f)
				return false;
		for (const auto& key : value.color)
			if (!std::isfinite(key.value.x) || !std::isfinite(key.value.y)
				|| !std::isfinite(key.value.z) || !std::isfinite(key.value.w)
				|| key.value.x < 0.0f || key.value.x > 100.0f
				|| key.value.y < 0.0f || key.value.y > 100.0f
				|| key.value.z < 0.0f || key.value.z > 100.0f
				|| key.value.w < 0.0f || key.value.w > 1.0f)
				return false;
		return true;
	}

	inline bool write(flatbuffers::FlatBufferBuilder& builder, const ParticleBandAppearance& value,
		flatbuffers::Offset<Serialization::ParticleBandAppearance>& output)
	{
		output = {};
		if (!isValid(value))
		{
			LOG_ERROR("[ParticleEffect] Invalid band appearance.");
			return false;
		}
		if (isDefault(value))
			return true;
		flatbuffers::Offset<flatbuffers::String> texture;
		if (!value.texturePath.empty())
		{
			const auto utf8 = String::fromWide(value.texturePath.c_str());
			if (utf8.size() == 0)
			{
				LOG_ERROR("[ParticleEffect] Cannot encode band texture path as UTF-8.");
				return false;
			}
			texture = builder.CreateString(utf8.view());
		}
		std::vector<Serialization::ParticleBandScalarKey> width;
		std::vector<Serialization::ParticleBandColorKey> color;
		width.reserve(value.width.size());
		color.reserve(value.color.size());
		for (const auto& key : value.width)
			width.emplace_back(key.time, key.value);
		for (const auto& key : value.color)
			color.emplace_back(key.time, Serialization::Vec4(key.value.x, key.value.y, key.value.z, key.value.w));
		const auto widthKeys = builder.CreateVectorOfStructs(width);
		const auto colorKeys = builder.CreateVectorOfStructs(color);
		const Serialization::Vec2 scroll(value.uvScroll.x, value.uvScroll.y);
		output = Serialization::CreateParticleBandAppearance(builder, texture, &scroll, widthKeys, colorKeys);
		return true;
	}

	inline bool read(const Serialization::ParticleBandAppearance* source, ParticleBandAppearance& destination)
	{
		ParticleBandAppearance value;
		if (source)
		{
			if (const auto* texture = source->texture_path())
			{
				const auto path = texture->string_view();
				if (path.empty() || path.find('\0') != std::string_view::npos)
				{
					LOG_ERROR("[ParticleEffect] Invalid band texture path.");
					return false;
				}
				const auto wide = String(path).toWide();
				if (wide.empty())
				{
					LOG_ERROR("[ParticleEffect] Band texture path is not valid UTF-8.");
					return false;
				}
				value.texturePath = wide;
			}
			if (const auto* scroll = source->uv_scroll())
				value.uvScroll = Vector2(scroll->x(), scroll->y());
			const auto* width = source->width_keys();
			const auto* color = source->color_keys();
			if ((width && width->size() > MAX_KEYS) || (color && color->size() > MAX_KEYS))
			{
				LOG_ERROR("[ParticleEffect] Band appearance exceeds the curve key limit.");
				return false;
			}
			if (width)
				for (const auto* key : *width)
					value.width.push_back({ key->position(), key->value() });
			if (color)
				for (const auto* key : *color)
					value.color.push_back({ key->position(),
						Vector4(key->value().x(), key->value().y(), key->value().z(), key->value().w()) });
		}
		if (!isValid(value))
		{
			LOG_ERROR("[ParticleEffect] Invalid band appearance payload.");
			return false;
		}
		destination = std::move(value);
		return true;
	}
}
