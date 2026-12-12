#pragma once
#include "Sailor.h"
#include "Memory/SharedPtr.hpp"
#include "Memory/ObjectPtr.hpp"
#include "Tasks/Scheduler.h"
#include "Engine/Object.h"
#include "Engine/Types.h"
#include "ECS/ECS.h"
#include "Components/Component.h"
#include "Engine/World.h"

namespace Sailor
{
	class GameObject final : public Object
	{
	public:

		SAILOR_API void Initialize();
		SAILOR_API void BeginPlay();
		SAILOR_API void EndPlay();
		SAILOR_API void Tick(float deltaTime);
		SAILOR_API void EditorTick(float deltaTime);
		SAILOR_API void DrawEditorSelectedGizmo();

		SAILOR_API void SetName(std::string name) { m_name = std::move(name); }
		SAILOR_API const std::string& GetName() const { return m_name; }

		// Streamed roots belong to the chunk, never to the editable world document.
		bool IsStreamed() const { return m_bStreamed; }
		void MarkStreamed() { m_bStreamed = true; }

		SAILOR_API WorldPtr GetWorld() const { return m_pWorld; }

		SAILOR_API explicit operator bool() const { return !m_bPendingDestroy; }

		template<typename TComponent, typename... TArgs >
		SAILOR_API TObjectPtr<TComponent> AddComponent(TArgs&& ... args) requires IsBaseOf<Component, TComponent>
		{
			check(m_pWorld);
			if (!m_pWorld->CanModifyPrefabStructure(m_instanceId))
			{
				return {};
			}

			auto newObject = TObjectPtr<TComponent>::Make(m_pWorld->GetAllocator(), std::forward<TArgs>(args) ...);

			newObject->m_instanceId = InstanceId::GenerateNewComponentId(m_instanceId);
			newObject->m_owner = m_self;
			newObject->m_frameAdded = m_pWorld->GetCurrentFrame();
			m_components.Add(newObject);
			newObject->Initialize();

			return newObject;
		}

		SAILOR_API ComponentPtr AddComponentRaw(ComponentPtr component, const InstanceId& preferredInstanceId = InstanceId::Invalid)
		{
			check(m_pWorld);
			check(!component->m_bBeginPlayCalled);
			check(!component->GetOwner().IsValid());
			if (!m_pWorld->CanModifyPrefabStructure(m_instanceId))
			{
				return {};
			}

			if (preferredInstanceId)
			{
				if (preferredInstanceId.ComponentId() == InstanceId::Invalid ||
					preferredInstanceId.GameObjectId() != m_instanceId)
				{
					return {};
				}

				for (const auto& existingComponent : m_components)
				{
					if (existingComponent->GetInstanceId() == preferredInstanceId)
					{
						return {};
					}
				}
			}

			component->m_instanceId = preferredInstanceId
				? preferredInstanceId
				: InstanceId::GenerateNewComponentId(m_instanceId);
			component->m_owner = m_self;
			component->m_frameAdded = m_pWorld->GetCurrentFrame();
			m_components.Add(component);
			component->Initialize();

			return component;
		}

		template<typename TComponent>
		SAILOR_API TObjectPtr<TComponent> GetComponent()
		{
			for (auto& el : m_components)
			{
				if (auto res = el.DynamicCast<TComponent>())
				{
					return res;
				}
			}

			return TObjectPtr<TComponent>();
		}

		template<typename TComponent>
		SAILOR_API TObjectPtr<const TComponent> GetComponent() const
		{
			for (const auto& el : m_components)
			{
				if (TObjectPtr<const TComponent> res = el.DynamicCast<TComponent>())
				{
					return res;
				}
			}

			return TObjectPtr<const TComponent>();
		}

		SAILOR_API bool RemoveComponent(ComponentPtr component);
		SAILOR_API void RemoveAllComponents();

		SAILOR_API const TVector<GameObjectPtr>& GetChildren() const { return m_children; }
		SAILOR_API const GameObjectPtr& GetParent() const { return m_parent; }
		SAILOR_API void SetParent(GameObjectPtr parent);

		SAILOR_API __forceinline class TransformComponent& GetTransformComponent();

		SAILOR_API __forceinline EMobilityType GetMobilityType() const { return m_type; }
		SAILOR_API void SetMobilityType(EMobilityType type);

		SAILOR_API size_t GetFrameLastChange() const { return m_frameLastChange; }

		SAILOR_API const TVector<ComponentPtr>& GetComponents() const { return m_components; }
		SAILOR_API ComponentPtr GetComponent(uint32_t index) { return m_components[index]; }

	protected:

		void SetParentInternal(
			GameObjectPtr parent,
			bool bAllowLinkedParent);

		size_t m_transformHandle = (size_t)(-1);

		EMobilityType m_type = EMobilityType::Stationary;

		// Only world can create GameObject
		GameObject(WorldPtr world, std::string_view name);

		std::string m_name;

		bool m_bBeginPlayCalled = false;
		bool m_bPendingDestroy = false;
		bool m_bStreamed = false;
		WorldPtr m_pWorld;
		GameObjectPtr m_self;

		// Synced with TransformComponent
		TVector<GameObjectPtr> m_children;
		GameObjectPtr m_parent;

		TVector<ComponentPtr> m_components;

		size_t m_frameLastChange = 0;
		uint64_t m_worldOrder = 0;
		GameObjectsList::TIterator m_worldIterator;

		friend GameObjectPtr;
		friend class World;
		friend class ECS::TBaseSystem;
	};
}
