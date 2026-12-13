#include "TextureMipCache.h"
#include "Platform/AtomicFile.h"
#include "Platform/FileSystem.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <miniz/miniz.h>

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>

namespace Sailor::TextureStreaming
{
	namespace
	{
		// Mip zero remains in the source image. Derived levels are contiguous and
		// independently checksummed so reading a preview never scans the large mips.
		struct Header
		{
			uint64_t m_revision;
			uint32_t m_version = 1;
			uint32_t m_width;
			uint32_t m_height;
			uint32_t m_srgb;
			uint32_t m_crc[32]{};
		};

		uint32_t Edge(uint32_t dimension, uint32_t mip)
		{
			return (std::max)(1u, dimension >> mip);
		}

		size_t LevelSize(const Header& header, uint32_t mip)
		{
			return size_t(Edge(header.m_width, mip)) * Edge(header.m_height, mip) * 4u;
		}

		size_t Offset(const Header& header, uint32_t mip)
		{
			size_t offset = sizeof(Header);
			for (uint32_t level = 1; level < mip; ++level)
			{
				offset += LevelSize(header, level);
			}
			return offset;
		}

		uint32_t SelectMip(const Header& header, uint32_t requestedMip, uint32_t previewSize)
		{
			if (requestedMip != NoMip)
			{
				return requestedMip;
			}
			const uint32_t edge = (std::max)(header.m_width, header.m_height);
			return PreviewMip(edge, previewSize);
		}
	}

	bool MipCache::Read(uint32_t requestedMip, Image& out) const
	{
		if (requestedMip == 0u)
		{
			return false;
		}
		auto input = FileSystem::OpenRead(m_path);
		Header header{};
		if (!input || !input->read(reinterpret_cast<char*>(&header), sizeof(header)) ||
			header.m_version != 1u || header.m_revision != m_revision || header.m_srgb != uint32_t(m_srgb) ||
			!header.m_width || !header.m_height || header.m_width > 32768u || header.m_height > 32768u)
		{
			return false;
		}
		const uint32_t expected = header.m_crc[0];
		header.m_crc[0] = 0;
		if (mz_crc32(0, reinterpret_cast<const uint8_t*>(&header), sizeof(header)) != expected)
		{
			return false;
		}
		const uint32_t levels = std::bit_width((std::max)(header.m_width, header.m_height));
		const uint32_t mip = SelectMip(header, requestedMip, m_previewSize);
		if (!mip || mip >= levels || input->seekg(0, std::ios::end).tellg() != std::streamoff(Offset(header, levels)))
		{
			return false;
		}
		TVector<uint8_t> pixels;
		pixels.Resize(LevelSize(header, mip));
		if (!input->seekg(Offset(header, mip)).read(reinterpret_cast<char*>(pixels.GetData()), pixels.Num()) ||
			mz_crc32(0, pixels.GetData(), pixels.Num()) != header.m_crc[mip])
		{
			return false;
		}
		out = Image{ std::move(pixels), int32_t(header.m_width), int32_t(header.m_height), levels, mip };
		return true;
	}

	bool MipCache::Prepare(uint32_t requestedMip, Image& image) const
	{
		if (image.m_width <= 0 || image.m_height <= 0 || image.m_width > 32768 || image.m_height > 32768 || image.m_mip != 0)
		{
			return false;
		}
		Header header{ m_revision, 1u, uint32_t(image.m_width), uint32_t(image.m_height), uint32_t(m_srgb) };
		const uint32_t mip = SelectMip(header, requestedMip, m_previewSize);
		if (mip >= image.m_mipLevels || image.m_pixels.Num() != LevelSize(header, 0) ||
			image.m_mipLevels != std::bit_width((std::max)(header.m_width, header.m_height)))
		{
			return false;
		}
		if (!mip)
		{
			return true;
		}
		TVector<uint8_t> chain;
		chain.Resize(Offset(header, image.m_mipLevels));
		auto* src = image.m_pixels.GetData();
		auto* dst = chain.GetData() + sizeof(header);
		auto resize = m_srgb ? stbir_resize_uint8_srgb : stbir_resize_uint8_linear;
		for (uint32_t level = 1; level < image.m_mipLevels; ++level)
		{
			if (!resize(src, Edge(header.m_width, level - 1u), Edge(header.m_height, level - 1u), 0,
				dst, Edge(header.m_width, level), Edge(header.m_height, level), 0,
				m_srgb ? STBIR_RGBA_NO_AW : STBIR_4CHANNEL))
			{
				return false;
			}
			const size_t bytes = LevelSize(header, level);
			header.m_crc[level] = static_cast<uint32_t>(mz_crc32(0, dst, bytes));
			src = dst;
			dst += bytes;
		}
		header.m_crc[0] = static_cast<uint32_t>(mz_crc32(0, reinterpret_cast<const uint8_t*>(&header), sizeof(header)));
		std::memcpy(chain.GetData(), &header, sizeof(header));
		std::error_code error;
		std::filesystem::create_directories(m_path.parent_path(), error);
		if (!error)
		{
			std::string diagnostic;
			Platform::AtomicWriteFile(m_path, chain.GetData(), chain.Num(), diagnostic);
		}
		// A read-only or full cache must not prevent rendering the current frame.
		image.m_pixels = TVector<uint8_t>(chain.GetData() + Offset(header, mip), LevelSize(header, mip));
		image.m_mip = mip;
		return true;
	}
}
