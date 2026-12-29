#include "TextureMipCache.h"
#include "Platform/AtomicFile.h"
#include "Platform/FileSystem.h"
#include "RHI/Types.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <miniz/miniz.h>

#include "TextureResize.h"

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

	bool ReadAstc4x4(const std::filesystem::path& path, bool srgb, uint32_t requestedMip,
		uint32_t previewSize, Image& out)
	{
		// Only the tightly packed, non-supercompressed 2D KTX2 files produced
		// by the iOS cooker are accepted. Small mips come first, so previews
		// only read the beginning of a stored archive entry.
		struct KtxHeader
		{
			uint8_t m_id[12];
			uint32_t m_format, m_unit, m_width, m_height, m_depth, m_layers, m_faces, m_levels, m_compression;
			uint32_t m_dfdOffset, m_dfdSize, m_keyOffset, m_keySize;
			uint64_t m_globalOffset, m_globalSize;
		};
		struct KtxLevel
		{
			uint64_t m_offset, m_bytes, m_raw;
		};
		static_assert(sizeof(KtxHeader) == 80 && sizeof(KtxLevel) == 24);
		constexpr uint8_t id[] = { 0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb, 13, 10, 26, 10 };
		const auto format = srgb ? RHI::ETextureFormat::ASTC_4x4_SRGB_BLOCK : RHI::ETextureFormat::ASTC_4x4_UNORM_BLOCK;
		KtxHeader h{};
		auto file = FileSystem::OpenRead(path);
		if (!file)
		{
			return false;
		}
		// Query the entry length before reading, so a preview stays in the
		// archive reader's first buffer across header and data reads.
		const auto length = file->seekg(0, std::ios::end).tellg();
		if (!file->seekg(0).read(reinterpret_cast<char*>(&h), sizeof(h)) || std::memcmp(id, h.m_id, sizeof(id)) ||
			h.m_format != static_cast<uint32_t>(format) || h.m_unit != 1 || !h.m_width || !h.m_height ||
			h.m_width > 16384 || h.m_height > 16384 || h.m_depth || h.m_layers || h.m_faces != 1 || h.m_compression)
		{
			return false;
		}
		const uint32_t mip = requestedMip == NoMip ? PreviewMip((std::max)(h.m_width, h.m_height), previewSize) : requestedMip;
		KtxLevel levels[15];
		if (h.m_levels != std::bit_width((std::max)(h.m_width, h.m_height)) || mip >= h.m_levels ||
			!file->read(reinterpret_cast<char*>(levels), sizeof(KtxLevel) * h.m_levels))
		{
			return false;
		}
		const uint64_t start = levels[h.m_levels - 1u].m_offset;
		if (start < sizeof(h) + sizeof(KtxLevel) * h.m_levels || start > UINT32_MAX || start % 16u)
		{
			return false;
		}
		uint64_t end = start;
		for (uint32_t i = h.m_levels; i-- > 0;)
		{
			const auto& level = levels[i];
			const auto bytes = RHI::Astc4x4MipBytes((std::max)(1u, h.m_width >> i), (std::max)(1u, h.m_height >> i));
			if (level.m_offset != end || level.m_bytes != bytes ||
				level.m_raw != level.m_bytes)
			{
				return false;
			}
			end += bytes;
		}
		if (length != std::streamoff(end))
		{
			return false;
		}
		TVector<uint8_t> blocks;
		blocks.Resize(levels[mip].m_offset + levels[mip].m_bytes - start);
		if (!file->seekg(start).read(reinterpret_cast<char*>(blocks.GetData()), blocks.Num()))
		{
			return false;
		}
		out = Image{ std::move(blocks), int32_t(h.m_width), int32_t(h.m_height), h.m_levels, mip, format };
		return true;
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
		for (uint32_t level = 1; level < image.m_mipLevels; ++level)
		{
			if (!ResizeMip(src, Edge(header.m_width, level - 1u), Edge(header.m_height, level - 1u), dst, m_srgb))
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
