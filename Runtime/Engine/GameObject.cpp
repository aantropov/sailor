#include "Engine/World.h"
#include "Engine/GameObject.h"
#include "Components/Component.h"
#include "ECS/TransformECS.h"
#if !defined(SAILOR_WEBGPU)
#include "Components/LandscapeComponent.h"
#include "ECS/LandscapeECS.h"
#include "ECS/StaticMeshRendererECS.h"
#if !defined(SAILOR_IOS)
#include "Editor/EditorViewportController.h"
#endif
#endif
#include "Core/LogMacros.h"
#include <algorithm>

using namespace Sailor;
using namespace Sailor::Tasks;

GameObject::GameObject(WorldPtr world, std::string_view name) : m_name(name), m_pWorld(world)
{
	m_transformHandle = m_pWorld->GetECS<TransformECS>()->RegisterComponent();
}

void GameObject::Initialize()
{
	GetTransformComponent().SetOwner(m_self);
}

void GameObject::BeginPlay()
{

}

TransformComponent& GameObject::GetTransformComponent()
{
	return m_pWorld->GetECS<TransformECS>()->GetComponentData(m_transformHandle);
}

void GameObject::SetMobilityType(EMobilityType type)
{
	if (m_parent &&
		!IsMobilityHierarchyValid(m_parent->m_type, type))
	{
		type = m_parent->m_type;
	}

	if (m_type != type)
	{
		m_type = type;
#if !defined(SAILOR_WEBGPU)
		if (m_self && m_pWorld)
		{
			m_pWorld->GetECS<StaticMeshRendererECS>()->MarkDirty(m_self);
			if (m_self->GetComponent<LandscapeComponent>())
			{
				if (auto* landscapeEcs = m_pWorld->GetECS<LandscapeECS>())
				{
					landscapeEcs->MarkDirty(m_self);
				}
			}
		}
#endif
	}

	for (auto& child : m_children)
	{
		if (child &&
			!IsMobilityHierarchyValid(m_type, child->m_type))
		{
			child->SetMobilityType(m_type);
		}
	}
}

void GameObject::SetParent(GameObjectPtr parent)
{
	SetParentInternal(parent, false);
}

void GameObject::SetParentInternal(
	GameObjectPtr parent,
	bool bAllowLinkedParent)
{
	for (auto current = parent; current.IsValid(); current = current->m_parent)
	{
		if (current == m_self)
		{
			return;
		}
	}

	if (m_parent == parent)
	{
		return;
	}

	std::string diagnostic;
	if (!bAllowLinkedParent &&
		!m_pWorld->CanReparentPrefabObject(
			m_instanceId,
			parent ? parent->GetInstanceId() : InstanceId::Invalid,
			&diagnostic))
	{
		SAILOR_LOG_ERROR(
			"Cannot reparent game object '%s': %s.",
			m_instanceId.ToString().c_str(),
			diagnostic.c_str());
		return;
	}

	if (m_parent.IsValid())
	{
		m_parent->m_children.RemoveFirst(m_self);
	}

	m_parent = parent;

	if (m_parent.IsValid())
	{
		m_parent->m_children.Add(m_self);
		GetTransformComponent().SetNewParent(&parent->GetTransformComponent());
	}
	else
	{
		GetTransformComponent().SetNewParent(nullptr);
	}

	SetMobilityType(m_type);
}

bool GameObject::RemoveComponent(ComponentPtr component)
{
	check(component);
	if (!m_pWorld->CanModifyPrefabStructure(m_instanceId))
	{
		return false;
	}

	if (m_components.RemoveFirst(component) != TVector<ComponentPtr>::InvalidIndex)
	{
		m_pWorld->RemovePendingDependencyResolutions(component);
		component->EndPlay();
		component.DestroyObject(m_pWorld->GetAllocator());
		return true;
	}

	return false;
}

void GameObject::RemoveAllComponents()
{
	if (!m_pWorld->CanModifyPrefabStructure(m_instanceId))
	{
		return;
	}

	for (auto& el : m_components)
	{
		m_pWorld->RemovePendingDependencyResolutions(el);
		el->EndPlay();
		el.DestroyObject(m_pWorld->GetAllocator());
	}

	m_components.Clear(true);
}

void GameObject::EndPlay()
{
	m_pWorld->GetECS<TransformECS>()->UnregisterComponent(m_transformHandle);
}

void GameObject::EditorTick(float deltaTime)
{
	const GameObjectPtr self = m_self;
	const size_t currentFrame = m_pWorld->GetCurrentFrame();
	TVector<ComponentPtr, Memory::TInlineAllocator<>> components(m_components.GetData(), m_components.Num());
	for (auto& component : components)
	{
		if (!self || self->m_bPendingDestroy)
		{
			break;
		}
		if (component && component->m_frameAdded < currentFrame)
		{
			component->EditorTick(deltaTime);
		}
	}
}

void GameObject::DrawEditorSelectedGizmo()
{
#if !defined(SAILOR_WEBGPU) && !defined(SAILOR_IOS)
	auto& transform = GetTransformComponent();
	const glm::vec4 worldPosition = transform.GetWorldPosition();
	const glm::vec4 localScale = transform.GetScale();
	const float axisSize = std::max(25.0f,
		std::max(std::abs(localScale.x), std::max(std::abs(localScale.y), std::abs(localScale.z))) * 100.0f);

	Math::AABB selectionBounds{};
	bool bUsesSelectableGeometry = false;
	if (EditorViewport::ResolveGameObjectBounds(
			m_self,
			selectionBounds,
			bUsesSelectableGeometry))
	{
		const glm::vec4 selectionColor(1.0f, 0.62f, 0.05f, 1.0f);
		if (bUsesSelectableGeometry)
		{
			GetWorld()->GetDebugContext()->DrawAABB(selectionBounds, selectionColor);
		}
	}

	GetWorld()->GetDebugContext()->DrawOrigin(worldPosition, transform.GetCachedWorldMatrix(), axisSize);

	for (uint32_t i = 0; i < m_components.Num(); i++)
	{
		m_components[i]->OnGizmo();
	}
#endif
}

void GameObject::Tick(float deltaTime)
{
	const GameObjectPtr self = m_self;
	const size_t currentFrame = m_pWorld->GetCurrentFrame();
	const bool bShouldCallBeginPlay = (m_pWorld->m_mask & (uint8_t)EWorldBehaviourBit::CallBeginPlay) != 0;
	const bool bShouldTick = (m_pWorld->m_mask & (uint8_t)EWorldBehaviourBit::Tickable) != 0;
	// Callbacks may remove this object or its components.
	TVector<ComponentPtr, Memory::TInlineAllocator<>> components(m_components.GetData(), m_components.Num());
	for (auto& component : components)
	{
		if (!self || self->m_bPendingDestroy)
		{
			break;
		}
		// Components added anywhere in this world during the phase wait until the next frame.
		if (!component || component->m_frameAdded >= currentFrame)
		{
			continue;
		}
		if (!component->m_bBeginPlayCalled)
		{
			if (bShouldCallBeginPlay && component->m_bDependenciesResolved)
			{
				component->m_bBeginPlayCalled = true;
				component->BeginPlay();
			}
		}
		else if (bShouldTick)
		{
			component->Tick(deltaTime);
		}
	}
}
