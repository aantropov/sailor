#pragma once
#include <algorithm>
#include <limits>

#include "Memory/RefPtr.hpp"
#include "Types.h"
#include "Math/Math.h"
#include "Math/Bounds.h"

namespace Sailor::RHI
{
	struct MeshIndexRange
	{
		uint32_t m_first = 0u;
		uint32_t m_count = 0u; // Zero selects the complete mesh.

		bool operator==(const MeshIndexRange&) const = default;
	};

	class RHIMesh : public RHIResource, public IDelayedInitialization
	{
	public:

		SAILOR_API uint32_t GetIndexCount() const;
		SAILOR_API uint32_t GetFirstIndex() const;
		SAILOR_API uint32_t GetVertexOffset() const;
		SAILOR_API uint32_t GetNumLods() const;
		SAILOR_API RHIMeshPtr GetLod(uint32_t lod) const;
		SAILOR_API size_t ResolveMaterialIndex(
			size_t meshIndex,
			size_t numMaterials) const;

		RHIBufferPtr m_vertexBuffer{};
		RHIBufferPtr m_indexBuffer{};
		RHIVertexDescriptionPtr m_vertexDescription{};
		Math::AABB m_bounds{};
		uint32_t m_materialIndex = (std::numeric_limits<uint32_t>::max)();
		glm::vec3 m_bakedVolumeScale{ 1.0f };
		uint32_t m_indexCount = (std::numeric_limits<uint32_t>::max)();
		uint32_t m_firstIndex = (std::numeric_limits<uint32_t>::max)();
		uint32_t m_vertexOffset = (std::numeric_limits<uint32_t>::max)();
		TVector<RHIMeshPtr> m_lods{};

		// Consecutive triangle lists allow partial draws without copying indices
		// or reordering coplanar geometry. Small meshes keep no range data.
		static constexpr uint32_t IndicesPerBlock = 512u * 3u;
		TVector<Math::AABB> m_indexBounds{};

		template<typename TVertex>
		static TVector<Math::AABB> BuildIndexBounds(const TVector<TVertex>& vertices,
			const TVector<uint32_t>& indices)
		{
			TVector<Math::AABB> result;
			if (indices.Num() < 2u * IndicesPerBlock || indices.Num() % 3u != 0u)
			{
				return result;
			}
			result.Reserve((indices.Num() + IndicesPerBlock - 1u) / IndicesPerBlock);
			for (size_t first = 0; first < indices.Num(); first += IndicesPerBlock)
			{
				Math::AABB bounds;
				const size_t end = (std::min)(indices.Num(), first + IndicesPerBlock);
				for (size_t i = first; i < end; ++i)
				{
					if (indices[i] >= vertices.Num())
					{
						return {};
					}
					bounds.Extend(vertices[indices[i]].m_position);
				}
				result.Add(bounds);
			}
			return result;
		}

		template<typename TEmit>
		void ForEachVisibleRange(const Math::Frustum& frustum, const glm::mat4& model, TEmit&& emit) const
		{
			const uint32_t count = GetIndexCount();
			uint32_t first = 0u;
			for (uint32_t i = 0u; i < m_indexBounds.Num(); ++i)
			{
				auto bounds = m_indexBounds[i];
				bounds.Apply(model);
				if (!bounds.IsValid() || frustum.OverlapsAABB(bounds))
				{
					continue;
				}
				const uint32_t end = i * IndicesPerBlock;
				if (first < end)
				{
					emit(MeshIndexRange{ first, end - first });
				}
				first = end + (std::min)(IndicesPerBlock, count - end);
			}
			if (first < count)
			{
				emit(MeshIndexRange{ first, count - first });
			}
		}

		SAILOR_API virtual bool IsReady() const override;

		// An upload can also fail before a GPU fence exists.
		void SetUploadFailed(bool bFailed) { m_bHasInitializationFailed.store(bFailed, std::memory_order_release); }
	};
};
