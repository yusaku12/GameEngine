#pragma once

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>
#include <DirectXTex.h>
#include "Graphics\Texture\TextureTypes.h"

namespace Engine::TextureImageUtils
{
	/**
	 * @brief テクスチャ画像をロード設定に従って準備する
	 * @param image テクスチャ画像
	 * @param desc テクスチャロード設定
	 * @return S_OK: そのまま使用可能、S_FALSE: ミップマップ生成が必要、E_INVALIDARG: 引数不正、その他: DirectXTex のエラーコード
	 */
	inline HRESULT prepare(DirectX::ScratchImage& image, const TextureLoadDesc& desc) noexcept
	{
		switch (desc.colorSpace)
		{
		case TextureColorSpace::Auto:
		case TextureColorSpace::Linear:
		case TextureColorSpace::SRGB:
			break;
		default:
			return E_INVALIDARG;
		}

		const auto metadata = image.GetMetadata();
		if (image.GetImageCount() == 0 || metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D
			|| metadata.arraySize != (metadata.IsCubemap() ? 6u : 1u)
			|| DirectX::IsTypeless(metadata.format) || DirectX::IsPlanar(metadata.format))
			return E_INVALIDARG;

		const bool compressed = DirectX::IsCompressed(metadata.format);
		const bool needsMips = desc.generateMips && metadata.mipLevels == 1
			&& (metadata.width > 1 || metadata.height > 1);
		if (desc.allowCompression || !compressed)
		{
			if (!needsMips || compressed)
			{
				DXGI_FORMAT format = metadata.format;
				if (desc.colorSpace == TextureColorSpace::SRGB)
					format = DirectX::MakeSRGB(format);
				else if (desc.colorSpace == TextureColorSpace::Linear)
					format = DirectX::MakeLinear(format);
				if (!image.OverrideFormat(format))
					return E_INVALIDARG;
				return needsMips ? S_FALSE : S_OK;
			}
		}

		DirectX::ScratchImage processed;
		HRESULT result = processed.Initialize(metadata);
		if (FAILED(result))
			return result;
		if (processed.GetImageCount() != image.GetImageCount())
			return E_INVALIDARG;
		for (size_t index = 0; index < image.GetImageCount(); ++index)
		{
			const auto& source = image.GetImages()[index];
			const auto& destination = processed.GetImages()[index];
			if (source.rowPitch != destination.rowPitch || source.slicePitch != destination.slicePitch)
				return E_INVALIDARG;
			std::memcpy(destination.pixels, source.pixels, source.slicePitch);
		}

		if (!desc.allowCompression && DirectX::IsCompressed(metadata.format))
		{
			DirectX::ScratchImage decompressed;
			result = DirectX::Decompress(processed.GetImages(), processed.GetImageCount(),
				processed.GetMetadata(), DXGI_FORMAT_UNKNOWN, decompressed);
			if (FAILED(result))
				return result;
			processed = std::move(decompressed);
		}

		DXGI_FORMAT format = processed.GetMetadata().format;
		if (desc.colorSpace == TextureColorSpace::SRGB)
			format = DirectX::MakeSRGB(format);
		else if (desc.colorSpace == TextureColorSpace::Linear)
			format = DirectX::MakeLinear(format);
		if (!processed.OverrideFormat(format))
			return E_INVALIDARG;

		const auto preparedMetadata = processed.GetMetadata();
		result = S_OK;
		if (desc.generateMips && preparedMetadata.mipLevels == 1
			&& (preparedMetadata.width > 1 || preparedMetadata.height > 1))
		{
			if (DirectX::IsCompressed(format))
				result = S_FALSE;
			else
			{
				DirectX::ScratchImage mips;
				result = DirectX::GenerateMipMaps(processed.GetImages(), processed.GetImageCount(),
					preparedMetadata, DirectX::TEX_FILTER_DEFAULT, 0, mips);
				if (FAILED(result))
					return result;
				processed = std::move(mips);
			}
		}
		image = std::move(processed);
		return result;
	}
}
