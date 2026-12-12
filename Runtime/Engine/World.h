#pragma once
#include "Sailor.h"
#include "Memory/ObjectPtr.hpp"
#include "Memory/SharedPtr.hpp"
#include "Memory/ObjectAllocator.hpp"
#include "Engine/Frame.h"
#include "Engine/Types.h"
#include "Engine/InstanceId.h"
#include "Engine/WorldPrefab.h"
#include "GlobalIllumination/GISettings.h"
#include "AssetRegistry/FileId.h"
#include "Containers/Map.h"
#include "Containers/List.h"
#include "RHI/DebugContext.h"
#include "ECS/ECS.h"

namespace Sailor
{
	using GameObjectsList = TList<GameObjectPtr, Memory::TInlineAllocator<16'000 *
		Memory::TInlineAllocator<>::GetAllocationSize(sizeof(TList<GameObjectPtr>::TNode), alignof(TList<GameObjectPtr>::TNode))>>;

	enum class EWorldBehaviourBit : uint8_t
	{
		Tickable = 1 << 0,
		CallBeginPlay = 1 << 1,
		EcsTickable = 1 << 2,
		EditorTick = 1 << 3
	};

	typedef uint8_t EWorldBehaviourMask;

	class World
	{
	public:

		SAILOR_API World(std::string name, EWorldBehaviourMask mask);

		SAILOR_API virtual ~World() = default;

		World(const World&) = delete;
		World& operator=(const World&) = delete;

		SAILOR_API World(World&&) = default;
		SAILOR_API World& operator=(World&&) = default;

		SAILOR_API GameObjectPtr Instantiate(
			PrefabPtr prefab,
			EPrefabInstanceIdPolicy idPolicy = EPrefabInstanceIdPolicy::PreserveAvailable);
		SAILOR_API GameObjectPtr Instantiate(
			PrefabPtr prefab,
			EPrefabInstanceIdPolicy idPolicy,
			bool bImmediateDependencies);
		SAILOR_API GameObjectPtr Instantiate(std::string_view name = "Untitled");
		SAILOR_API GameObjectPtr Instantiate(std::string_view name, const InstanceId& preferredInstanceId);
		SAILOR_API void Destroy(GameObjectPtr object);
		SAILOR_API void DestroyImmediate(GameObjectPtr object);

		SAILOR_API void Tick(class FrameState& frameState);

		SAILOR_API Memory::ObjectAllocatorPtr GetAllocator() { return m_allocator; }
		SAILOR_API const Memory::ObjectAllocatorPtr& GetAllocator() const { return m_allocator; }

		SAILOR_API const FrameInputState& GetInput() const { return m_frameInput; }
		SAILOR_API float GetTime() const { return m_time; }

		SAILOR_API RHI::RHICommandListPtr GetCommandList() const { return m_commandList; }
		SAILOR_API TUniquePtr<class RHI::DebugContext>& GetDebugContext() { return m_pDebugContext; }

		template<typename T>
		SAILOR_API __forceinline T* GetECS()
		{
			ECS::TBaseSystemPtr* system = nullptr;
			return m_ecs.Find(T::GetComponentStaticType(), system) ? system->StaticCast<T>() : nullptr;
		}

		SAILOR_API TVector<GameObjectPtr> GetGameObjects();
		SAILOR_API const GameObjectsList& GetGameObjects() const { return *m_objects; }

		SAILOR_API void Clear();
		SAILOR_API size_t GetCurrentFrame() const { return m_currentFrame; }
		SAILOR_API float GetSmoothDeltaTime() const { return m_smoothDeltaTime; }
		SAILOR_API void SetPhysicsSimulationEnabled(bool value) { m_bPhysicsSimulationEnabled = value; }
		SAILOR_API bool IsPhysicsSimulationEnabled() const { return m_bPhysicsSimulationEnabled; }
		SAILOR_API bool IsClearing() const { return m_bIsClearing; }

		SAILOR_API const std::string& GetName() const { return m_name; }
		SAILOR_API const GISettings& GetGISettings() const;
		SAILOR_API bool SetGISettings(
			GISettings settings,
			std::string& outDiagnostic);

		SAILOR_API void ResolveExternalDependencies();
		SAILOR_API void SetEditorSelection(const TVector<InstanceId>& selection);
		SAILOR_API bool IsEditorSelected(const InstanceId& instanceId) const;
		SAILOR_API GameObjectPtr GetPrimaryEditorSelection() const;

		SAILOR_API ObjectPtr GetObjectByInstanceId(const InstanceId& instanceId) const;

		SAILOR_API const TMap<InstanceId, ObjectPtr>& GetObjects() const { return m_objectsMap; }
		SAILOR_API const TMap<InstanceId, PrefabInstanceLink>& GetPrefabInstances() const { return m_prefabLinks.m_instances; }
		SAILOR_API bool TryGetPrefabInstance(
			const InstanceId& objectInstanceId,
			const PrefabInstanceLink*& outLink) const;
		SAILOR_API bool IsPrefabLinked(const InstanceId& objectInstanceId) const;
		SAILOR_API bool IsPrefabInstanceRoot(const InstanceId& objectInstanceId) const;
		SAILOR_API bool LinkPrefabInstance(
			GameObjectPtr root,
			const PrefabPtr& sourcePrefab,
			std::string& outDiagnostic);
		SAILOR_API bool LinkPrefabInstance(
			GameObjectPtr root,
			const PrefabPtr& sourcePrefab,
			const TMap<InstanceId, InstanceId>& sourceToInstanceIds,
			std::string& outDiagnostic);
		SAILOR_API bool BreakPrefabLink(
			const InstanceId& objectInstanceId,
			PrefabInstanceLink* outPreviousLink = nullptr);
		SAILOR_API bool CanModifyPrefabStructure(
			const InstanceId& objectInstanceId,
			std::string* outDiagnostic = nullptr) const;
		SAILOR_API bool CanReparentPrefabObject(
			const InstanceId& objectInstanceId,
			const InstanceId& parentInstanceId,
			std::string* outDiagnostic = nullptr) const;

	protected:

		class PrefabInstantiationTransaction;

		SAILOR_API World(
			std::string name,
			EWorldBehaviourMask mask,
			TVector<ECS::TBaseSystemPtr>&& ecsArray);

		SAILOR_API void BeginPlayEcs();
		SAILOR_API void TickGameObjects(float deltaTime);
		SAILOR_API void TickEcs(float deltaTime);
		SAILOR_API void DestroyPendingGameObjects();

		size_t GetNumPendingDependencyResolutions() const { return m_pendingDependencies.Num(); }
		void QueuePendingDependencyResolution(ComponentPtr component, const ReflectedData& reflection);
		void RemovePendingDependencyResolutions(ComponentPtr component);
		SAILOR_API void ApplyComponentReflection(ComponentPtr component, const ReflectedData& reflection, bool bImmediate);

		SAILOR_API GameObjectPtr NewGameObject(std::string_view name, const InstanceId& instanceId);
		void DestroyGameObjectHierarchy(GameObjectPtr root);
		bool ValidatePrefabInstanceIds(const PrefabPtr& prefab, EPrefabInstanceIdPolicy idPolicy) const;
		bool RegisterPrefabInstance(
			GameObjectPtr root,
			const FileId& sourcePrefabId,
			const TMap<InstanceId, InstanceId>& sourceToInstanceIds,
			const PrefabPtr& effectiveBaseline,
			std::string& outDiagnostic);
		void RemovePrefabLinksInHierarchy(GameObjectPtr root);

		float m_time{};
		float m_smoothDeltaTime = 0.016f;

		EWorldBehaviourMask m_mask;

		size_t m_currentFrame;
		std::string m_name;

		TUniquePtr<GameObjectsList> m_objects = TUniquePtr<GameObjectsList>::Make();
		TMap<InstanceId, ObjectPtr> m_objectsMap;
		WorldPrefabLinks m_prefabLinks;
		TSet<InstanceId> m_editorSelection;
		uint64_t m_nextObjectOrder = 0;

		TVector<size_t> m_sortedEcs;
		TMap<size_t, Sailor::ECS::TBaseSystemPtr> m_ecs;

		FrameInputState m_frameInput;

		RHI::RHICommandListPtr m_commandList;
		TUniquePtr<RHI::DebugContext> m_pDebugContext;

		Memory::ObjectAllocatorPtr m_allocator;
		bool m_bEcsBeginPlayCalled;
		bool m_bPhysicsSimulationEnabled = false;
		bool m_bIsClearing = false;

		TList<GameObjectPtr, Memory::TInlineAllocator<sizeof(GameObjectPtr) * 32>> m_pendingDestroyObjects;

		TList<TPair<ComponentPtr, ReflectedData>> m_pendingDependencies;
#if defined(SAILOR_ECS_TEST_HOOKS)
		size_t m_numRemovalVisits = 0;
#endif

		friend class GameObject;
		friend class Editor;
		friend class WorldPrefab;
	};
}
