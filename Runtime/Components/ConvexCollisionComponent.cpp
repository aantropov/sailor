#include "Components/ConvexCollisionComponent.h"
#include "AssetRegistry/World/WorldDependencies.h"
#include "AssetRegistry/AssetRegistry.h"
#include "ECS/TransformECS.h"
#include "Engine/GameObject.h"
#include "RHI/DebugContext.h"

using namespace Sailor;

void ConvexCollisionComponent::SetCollisionMesh(const ModelPtr& mesh)
{
	if (m_collisionMesh != mesh)
	{
		m_collisionMesh = mesh;
		NotifyRigidBody();
	}
}

void ConvexCollisionComponent::SetConvex(bool value)
{
	if (m_bConvex != value)
	{
		m_bConvex = value;
		NotifyRigidBody();
	}
}

namespace
{
	void AppendMesh(Physics::CollisionShapeDesc& shape, const glm::mat4& transform,
		const TVector<RHI::VertexP3N3T3B3UV2C4I4W4>& vertices, const TVector<uint32_t>& indices)
	{
		const auto offset = static_cast<uint32_t>(shape.m_vertices.Num());
		shape.m_vertices.Reserve(offset + vertices.Num());
		for (const auto& vertex : vertices)
		{
			shape.m_vertices.Add(glm::vec3(transform * glm::vec4(vertex.m_position, 1.0f)));
		}
		if (shape.m_type == Physics::ECollisionShapeType::TriangleMesh)
		{
			const bool mirrored = glm::determinant(glm::mat3(transform)) < 0.0f;
			shape.m_indices.Reserve(shape.m_indices.Num() + indices.Num());
			for (size_t i = 0; i + 2 < indices.Num(); i += 3)
			{
				shape.m_indices.Add(offset + indices[i]);
				shape.m_indices.Add(offset + indices[i + (mirrored ? 2 : 1)]);
				shape.m_indices.Add(offset + indices[i + (mirrored ? 1 : 2)]);
			}
		}
	}
}

Physics::CollisionShapeDesc ConvexCollisionComponent::BuildDesc() const
{
	Physics::CollisionShapeDesc shape;
	shape.m_type = m_bConvex ? Physics::ECollisionShapeType::ConvexHull : Physics::ECollisionShapeType::TriangleMesh;
	if (!m_collisionMesh || !m_collisionMesh->IsStructurallyReady())
	{
		return shape;
	}

	const auto& cpu = m_collisionMesh->GetCpuMeshes();
	if (!cpu.IsEmpty())
	{
		for (const auto& instance : m_collisionMesh->GetRenderInstances())
		{
			if (instance.m_renderMeshIndex >= cpu.Num())
			{
				shape.m_vertices.Clear();
				shape.m_indices.Clear();
				return shape;
			}
			const auto& mesh = cpu[instance.m_renderMeshIndex];
			AppendMesh(shape, instance.m_modelMatrix, mesh.m_vertices, mesh.m_indices);
		}
	}
	else if (m_collisionMesh->IsReady())
	{
		// A renderer may already have released its CPU buffers. Decode without
		// changing the live model, its hierarchy or its texture bindings.
		const auto id = m_collisionMesh->GetFileId();
		auto* registry = App::GetSubmodule<AssetRegistry>();
		const auto* info = registry ? registry->GetAssetInfoPtr<ModelAssetInfoPtr>(id) : nullptr;
		if (!info)
		{
			return shape;
		}
		Model source(id);
		TVector<ModelImporter::MeshContext> meshes;
		if (ModelImporter::ImportGeometry(info->GetAssetFilepath(), info->GetUnitScale(),
			info->ShouldBatchByMaterial(), info->ShouldFlipTexcoordY(), source, meshes))
		{
			for (const auto& instance : source.GetRenderInstances())
			{
				const auto& mesh = meshes[instance.m_renderMeshIndex];
				AppendMesh(shape, instance.m_modelMatrix, mesh.outVertices, mesh.outIndices);
			}
		}
	}
	return shape;
}

bool ConvexCollisionComponent::TryGetWorldBounds(const glm::mat4& world, Math::AABB& bounds) const
{
	if (!m_collisionMesh || !m_collisionMesh->IsStructurallyReady())
	{
		return false;
	}
	bounds = m_collisionMesh->GetBoundsAABB();
	bounds.Apply(world);
	return bounds.IsValid();
}

void ConvexCollisionComponent::OnGizmo()
{
	auto owner = GetOwner();
	Math::AABB bounds;
	if (owner && owner->GetWorld() && TryGetWorldBounds(owner->GetTransformComponent().GetCachedWorldMatrix(), bounds))
	{
		owner->GetWorld()->GetDebugContext()->DrawAABB(bounds, glm::vec4(0.2f, 1.0f, 0.35f, 1.0f));
	}
}

void Sailor::ConvexCollisionComponent::CollectDependencies(const YAML::Node& props, WorldDependencies& out)
{
	out.Add("cpuModels", FileId::FromReference(props["collisionMesh"]));
}
