#include "RHI/SceneView.h"

#include <algorithm>
#include <array>

float Sailor::RHI::CalculateScreenCoverage(
	const Math::AABB& worldBounds,
	const glm::mat4& viewMatrix,
	const glm::mat4& projectionMatrix)
{
	if (!worldBounds.IsValid() ||
		!Math::AllFinite(viewMatrix) ||
		!Math::AllFinite(projectionMatrix))
	{
		return 0.0f;
	}

	const glm::vec3 min = worldBounds.m_min;
	const glm::vec3 max = worldBounds.m_max;
	const std::array<glm::vec3, 8u> corners = {
		glm::vec3(min.x, min.y, min.z),
		glm::vec3(max.x, min.y, min.z),
		glm::vec3(min.x, max.y, min.z),
		glm::vec3(max.x, max.y, min.z),
		glm::vec3(min.x, min.y, max.z),
		glm::vec3(max.x, min.y, max.z),
		glm::vec3(min.x, max.y, max.z),
		glm::vec3(max.x, max.y, max.z)
	};

	const glm::mat4 viewProjection = projectionMatrix * viewMatrix;
	std::array<glm::vec4, 8u> clipCorners{};
	uint32_t numCornersInFront = 0u;
	for (size_t cornerIndex = 0u;
		cornerIndex < corners.size();
		++cornerIndex)
	{
		glm::vec4& clip = clipCorners[cornerIndex];
		clip = viewProjection * glm::vec4(corners[cornerIndex], 1.0f);
		if (!Math::AllFinite(clip))
		{
			return 0.0f;
		}
		numCornersInFront += clip.w > 1e-5f ? 1u : 0u;
	}
	if (numCornersInFront == 0u)
	{
		return 0.0f;
	}
	if (numCornersInFront < corners.size())
	{
		return 1.0f;
	}

	glm::vec2 minNdc((std::numeric_limits<float>::max)());
	glm::vec2 maxNdc((std::numeric_limits<float>::lowest)());
	for (const glm::vec4& clip : clipCorners)
	{
		const glm::vec2 ndc = glm::vec2(clip) / clip.w;
		minNdc = glm::min(minNdc, ndc);
		maxNdc = glm::max(maxNdc, ndc);
	}

	minNdc = glm::max(minNdc, glm::vec2(-1.0f));
	maxNdc = glm::min(maxNdc, glm::vec2(1.0f));
	const glm::vec2 coveredNdc = glm::max(
		maxNdc - minNdc,
		glm::vec2(0.0f));
	return (std::clamp)(
		coveredNdc.x * coveredNdc.y * 0.25f,
		0.0f,
		1.0f);
}

Sailor::RHI::RHILodPolicy::Metrics Sailor::RHI::RHILodPolicy::Measure(
	const Math::AABB& bounds, const glm::vec3& position,
	const glm::mat4& view, const glm::mat4& projection) const
{
	if (!bounds.IsValid() || !Math::AllFinite(position) || !Math::AllFinite(projection))
	{
		return { 0.0f, (std::numeric_limits<float>::infinity)() };
	}
	const glm::vec3 offset = position - glm::clamp(position, bounds.m_min, bounds.m_max);
	if (!m_cameraDistanceThresholds.IsEmpty())
	{
		return { 1.0f, glm::length(offset) };
	}
	if (projection[2].w == 0.0f)
	{
		return { CalculateScreenCoverage(bounds, view, projection), 0.0f };
	}

	// Clipping to the viewport causes detail changes on a pure camera pan.
	// Project the box's three visible faces along the eye-to-center direction.
	// Half extents give the area as a fraction of the full NDC rectangle.
	const float distanceSquared = glm::dot(offset, offset);
	if (distanceSquared <= 1e-8f)
	{
		return { 1.0f, 0.0f };
	}
	const glm::vec3 e = bounds.GetExtents();
	const glm::vec3 faces(e.y * e.z, e.x * e.z, e.x * e.y);
	const glm::vec3 direction = glm::normalize(glm::abs(position - bounds.GetCenter()));
	const float area = glm::dot(direction, faces) * std::abs(projection[0].x * projection[1].y);
	return { (std::min)(area / distanceSquared, 1.0f), 0.0f };
}
