#pragma once
#include "Components/CollisionShapeComponent.h"
#include "AssetRegistry/Model/ModelImporter.h"

namespace Sailor
{
	class ConvexCollisionComponent final : public CollisionComponent
	{
		SAILOR_REFLECTABLE(ConvexCollisionComponent)

	public:
		SAILOR_API static void CollectDependencies(const YAML::Node& props, WorldDependencies& out);

		SAILOR_API const ModelPtr& GetCollisionMesh() const { return m_collisionMesh; }
		SAILOR_API void SetCollisionMesh(const ModelPtr& mesh);
		SAILOR_API bool IsConvex() const { return m_bConvex; }
		SAILOR_API void SetConvex(bool value);

		SAILOR_API Physics::CollisionShapeDesc BuildDesc() const override;
		SAILOR_API bool TryGetWorldBounds(const glm::mat4& world, Math::AABB& bounds) const override;
		SAILOR_API void OnGizmo() override;

	private:
		ModelPtr m_collisionMesh;
		bool m_bConvex = true;
	};
}

using namespace Sailor::Attributes;

REFL_AUTO(
	type(Sailor::ConvexCollisionComponent, bases<Sailor::Component>),
	func(GetCollisionMesh, property("collisionMesh"), SkipCDO()),
	func(SetCollisionMesh, property("collisionMesh"), SkipCDO()),
	func(IsConvex, property("convex")),
	func(SetConvex, property("convex"))
)
