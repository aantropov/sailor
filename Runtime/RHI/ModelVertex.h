#pragma once

#include "RHI/VertexDescription.h"
#include <array>
#include <cstddef>
#include <glm/gtc/packing.hpp>
#include <glm/gtc/type_precision.hpp>

namespace Sailor::RHI
{
	// GPU layout only. Imported geometry, collision data and LOD caches retain full precision.
	struct MobileModelVertex
	{
		glm::vec3 m_position;
		glm::vec2 m_texcoord;
		uint32_t m_normal;
		uint32_t m_tangent;
		uint32_t m_bitangent;
		glm::uvec2 m_color;
		glm::u16vec4 m_boneIds;
		glm::uvec2 m_boneWeights;

		explicit MobileModelVertex(const VertexP3N3T3B3UV2C4I4W4& source) :
			m_position(source.m_position),
			m_texcoord(source.m_texcoord),
			m_normal(PackDirection(source.m_normal)),
			m_tangent(PackDirection(source.m_tangent)),
			m_bitangent(PackDirection(source.m_bitangent)),
			m_color(glm::packHalf2x16(glm::vec2(source.m_color)),
				glm::packHalf2x16(glm::vec2(source.m_color.z, source.m_color.w))),
			m_boneIds(source.m_boneIds),
			m_boneWeights(glm::packUnorm2x16(glm::vec2(source.m_boneWeights)),
				glm::packUnorm2x16(glm::vec2(source.m_boneWeights.z, source.m_boneWeights.w)))
		{
		}

		static constexpr auto Attributes()
		{
			using V = RHIVertexDescription;
			return std::array<V::AttributeDescription, 8>{{
				{ V::DefaultPositionBinding, 0, EFormat::R32G32B32_SFLOAT, offsetof(MobileModelVertex, m_position) },
				{ V::DefaultTexcoordBinding, 0, EFormat::R32G32_SFLOAT, offsetof(MobileModelVertex, m_texcoord) },
				{ V::DefaultNormalBinding, 0, EFormat::R8G8B8A8_SNORM, offsetof(MobileModelVertex, m_normal) },
				{ V::DefaultTangentBinding, 0, EFormat::R8G8B8A8_SNORM, offsetof(MobileModelVertex, m_tangent) },
				{ V::DefaultBitangentBinding, 0, EFormat::R8G8B8A8_SNORM, offsetof(MobileModelVertex, m_bitangent) },
				{ V::DefaultColorBinding, 0, EFormat::R16G16B16A16_SFLOAT, offsetof(MobileModelVertex, m_color) },
				{ V::DefaultBoneIdsBinding, 0, EFormat::R16G16B16A16_UINT, offsetof(MobileModelVertex, m_boneIds) },
				{ V::DefaultBoneWeightsBinding, 0, EFormat::R16G16B16A16_UNORM, offsetof(MobileModelVertex, m_boneWeights) }
			}};
		}

		static VertexAttributeBits GetVertexAttributeBits()
		{
			VertexAttributeBits bits = 0;
			for (const auto& attribute : Attributes())
			{
				SetAttributeFormat(bits, attribute.m_location, attribute.m_format);
			}
			return bits;
		}

	private:
		static uint32_t PackDirection(const glm::vec3& direction)
		{
			// A baked transform can scale each axis differently.
			return glm::packSnorm4x8(glm::vec4(Math::SafeNormalize(direction), 0.0f));
		}
	};

#if defined(SAILOR_IOS)
	using ModelUploadVertex = MobileModelVertex;
#else
	using ModelUploadVertex = VertexP3N3T3B3UV2C4I4W4;
#endif
}
