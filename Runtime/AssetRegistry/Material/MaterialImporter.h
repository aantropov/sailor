#pragma once
#include "Core/Defines.h"
#include <string>
#include "Containers/Pair.h"
#include "Containers/Vector.h"
#include "Containers/Map.h"
#include "Containers/ConcurrentMap.h"

#include "Core/YamlSerializable.h"
#include "Core/Submodule.h"
#include "Memory/SharedPtr.hpp"
#include "Memory/WeakPtr.hpp"
#include "AssetRegistry/FileId.h"
#include "AssetRegistry/AssetInfo.h"
#include "AssetRegistry/Material/MaterialAssetInfo.h"
#include "AssetRegistry/AssetFactory.h"
#include "Engine/Types.h"
#include "RHI/Types.h"
#include "RHI/MaterialMetadata.h"
#include "Engine/Object.h"
#include "Memory/ObjectPtr.hpp"
#include "Memory/ObjectAllocator.hpp"
#include "Tasks/Tasks.h"

namespace Sailor
{
	class MaterialAsset;

	class Material : public Object
	{
	public:

		static SAILOR_API MaterialPtr CreateInstance(WorldPtr world, const MaterialPtr& material);

		SAILOR_API Material(FileId uid) : Object(uid) {}

		SAILOR_API virtual bool IsReady() const override;
		// Imported material dependency inspection is Render-only; publication mutates
		// binding maps there. Texture images are retained through importer snapshots.
		SAILOR_API bool HasGpuInitializationFailed() const;
		SAILOR_API bool AreGpuDependenciesReady() const;
		SAILOR_API bool IsDirty() const { return m_bIsDirty.load(); }
		SAILOR_API uint64_t GetContentRevision() const { return m_contentRevision.load(std::memory_order_acquire); }
		SAILOR_API uint64_t GetSurfaceRevision() const { return m_surfaceRevision.load(std::memory_order_acquire); }
		SAILOR_API uint64_t GetRenderMetadataRevision() const { return m_renderMetadataRevision.load(std::memory_order_acquire); }
		SAILOR_API const RHI::RHIMaterialMetadata& GetRenderMetadata() const { return m_renderMetadata; }
		SAILOR_API static uint64_t GetGlobalContentRevision();

		SAILOR_API virtual Tasks::ITaskPtr OnHotReload() override;

		SAILOR_API ShaderSetPtr GetShader() { return m_shader; }
		SAILOR_API RHI::RHIShaderBindingSetPtr GetShaderBindings() { return m_commonShaderBindings; }
		SAILOR_API RHI::RHIShaderBindingSetPtr GetShaderBindings() const { return m_commonShaderBindings; }

		SAILOR_API const TConcurrentMap<StringHash, TexturePtr>& GetSamplers() const { return m_samplers; }
		SAILOR_API const TConcurrentMap<StringHash, glm::vec4>& GetUniformsVec4() const { return m_uniformsVec4; }
		SAILOR_API const TConcurrentMap<StringHash, float>& GetUniformsFloat() const { return m_uniformsFloat; }

		// World-owned values are edited on Main after loading. Private instances
		// can be initialized by their creating task before publication.
		SAILOR_API void ClearSamplers();
		SAILOR_API void ClearUniforms();

		SAILOR_API const RHI::RenderState& GetRenderState() const { return m_renderState; }

		SAILOR_API void UpdateRHIResource();
		SAILOR_API void UpdateRHIResourceAndUniforms();
		SAILOR_API void SynchronizeUniformValues(const Material& source);

		static RHI::RHIMaterialPtr CreateRHI(RHI::RHIVertexDescriptionPtr description, const RHI::RenderState& state,
			const ShaderSetPtr& shader, const RHI::RHIShaderBindingSetPtr& bindings);
		SAILOR_API RHI::RHIMaterialPtr GetOrAddRHI(RHI::RHIVertexDescriptionPtr vertexDescription);

		const auto& GetRHIMaterials() const { return m_rhiMaterials; }

		SAILOR_API void SetSampler(StringHash name, TexturePtr value);
		SAILOR_API void SetUniform(StringHash name, glm::vec4 value);
		SAILOR_API void SetUniform(StringHash name, float value);
		SAILOR_API void SetShader(ShaderSetPtr shader);
		SAILOR_API void SetRenderState(const RHI::RenderState& renderState);

		SAILOR_API ShaderSetPtr GetShader() const { return m_shader; }

	protected:

		void ApplyProperties(const MaterialAsset& asset);
		void AdvanceContentRevision(bool bSurfaceChanged = true);
		void AdvanceRenderMetadataRevision();
		void UpdateRenderMetadata();
		void CommitUniforms();
		void UpdateUniforms(RHI::RHICommandListPtr cmdList);

		// Publishes initial CPU state; GPU readiness is checked separately.
		std::atomic<bool> m_bIsInitialized{ false };
		mutable std::atomic<bool> m_bGpuInitializationFailed{ false };
		std::atomic<bool> m_bIsDirty{};
		std::atomic<uint64_t> m_contentRevision{};
		// Emission RGB changes lighting, but leaves the transport surface intact.
		std::atomic<uint64_t> m_surfaceRevision{};
		std::atomic<uint64_t> m_renderMetadataRevision{};

		ShaderSetPtr m_shader{};
		RHI::RHIShaderBindingSetPtr m_commonShaderBindings{};

		RHI::RenderState m_renderState{};
		RHI::RHIMaterialMetadata m_renderMetadata{};

		TConcurrentMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr, 24, ERehashPolicy::Never> m_rhiMaterials{};
		TVector<ObjectPtr> m_reloadSources;
		TConcurrentMap<StringHash, TexturePtr> m_samplers{};
		TConcurrentMap<StringHash, glm::vec4> m_uniformsVec4{};
		TConcurrentMap<StringHash, float> m_uniformsFloat{};

		friend class MaterialImporter;
	};

	class MaterialAsset : public IYamlSerializable
	{
	public:

		struct Data
		{
			std::string m_name = "Untitled";
			RHI::RenderState m_renderState;

			std::string m_renderQueue = "Opaque";
			TVector<std::string> m_shaderDefines;
			TMap<std::string, FileId> m_samplers;
			TMap<std::string, glm::vec4> m_uniformsVec4;
			TMap<std::string, float> m_uniformsFloat;

			FileId m_shader;
		};

		SAILOR_API virtual ~MaterialAsset() = default;

		SAILOR_API static YAML::Node Serialize(const Data& data);
		SAILOR_API virtual YAML::Node Serialize() const override;
		SAILOR_API virtual void Deserialize(const YAML::Node& inData) override;

		SAILOR_API const RHI::RenderState& GetRenderState() const { return m_pData->m_renderState; }
		SAILOR_API const std::string& GetRenderQueue() const { return m_pData->m_renderQueue; }
		SAILOR_API const FileId& GetShader() const { return m_pData->m_shader; }
		SAILOR_API const auto& GetShaderDefines() const { return  m_pData->m_shaderDefines; }
		SAILOR_API const auto& GetSamplers() const { return m_pData->m_samplers; }
		SAILOR_API const auto& GetUniformsVec4() const { return m_pData->m_uniformsVec4; }
		SAILOR_API const auto& GetUniformsFloat() const { return m_pData->m_uniformsFloat; }

	protected:

		TUniquePtr<Data> m_pData;
		friend class MaterialImporter;
	};

	class MaterialImporter final : public TSubmodule<MaterialImporter>, public IUnloadableAssetFactory
	{
	public:

		SAILOR_API MaterialImporter(MaterialAssetInfoHandler* infoHandler);
		SAILOR_API virtual ~MaterialImporter() override;

		SAILOR_API void OnImportAsset(AssetInfoPtr assetInfo);
		SAILOR_API void OnUpdateAssetInfo(AssetInfoPtr assetInfo, bool bWasExpired);

		SAILOR_API TSharedPtr<MaterialAsset> LoadMaterialAsset(FileId uid);

		SAILOR_API bool LoadAsset(FileId uid, TObjectPtr<Object>& out, bool bImmediate = true) override;
		SAILOR_API bool LoadMaterial_Immediate(FileId uid, MaterialPtr& outMaterial);
		SAILOR_API Tasks::TaskPtr<MaterialPtr> LoadMaterial(FileId uid, MaterialPtr& outMaterial);
		// Private, caller-owned material; no registry entry or hot-reload subscriptions.
		SAILOR_API Tasks::TaskPtr<MaterialPtr> CreateTransientMaterial(TSharedPtr<MaterialAsset> asset,
			const Memory::ObjectAllocatorPtr& allocator, MaterialPtr& outMaterial);

		SAILOR_API const FileId& CreateMaterialAsset(const std::string& assetpath, MaterialAsset::Data data);

		SAILOR_API MaterialPtr GetLoadedMaterial(FileId uid);
		SAILOR_API Tasks::TaskPtr<MaterialPtr> GetLoadPromise(FileId uid);

		SAILOR_API virtual void CollectGarbage() override;

		SAILOR_API Memory::ObjectAllocatorPtr& GetAllocator() { return m_allocator; }

	protected:

		friend class Material;
		static bool PrepareBindings(Material& material);
		static bool BeginUniformUpdate(Material& material, RHI::RHICommandListPtr& commands);
		static void SubmitUniformUpdate(Material& material, RHI::RHICommandListPtr commands);

		bool TryUnloadAsset(FileId uid, bool bForce) override;

		SAILOR_API bool IsMaterialLoaded(FileId uid) const;
		Tasks::TaskPtr<MaterialPtr> CreateMaterialTask(MaterialPtr material,
			TSharedPtr<MaterialAsset> asset, bool bHotReload, const Tasks::ITaskPtr& previous,
			bool bTransient = false);

		using SamplerLoads = TVector<TPair<std::string, Tasks::TaskPtr<TexturePtr>>>;
		static SamplerLoads LoadSamplers(const MaterialAsset& asset, bool bTransient = false);

		struct Source final : TAssetSource<MaterialImporter>
		{
			using TAssetSource<MaterialImporter>::TAssetSource;
			TConcurrentMap<FileId, Tasks::TaskPtr<MaterialPtr>> m_promises;
			TConcurrentMap<FileId, MaterialPtr> m_loadedMaterials;
		};

		TUniquePtr<Source> m_source;

		Memory::ObjectAllocatorPtr m_allocator;
	};

	using MaterialPtr = TObjectPtr<Material>;
}
