#pragma once
#include "Core/Defines.h"
#include <atomic>
#include <string>
#include <string_view>
#include "Containers/Pair.h"
#include "Containers/Map.h"
#include "Containers/Vector.h"
#include "Containers/ConcurrentMap.h"
#include "Core/Submodule.h"
#include "Core/YamlSerializable.h"
#include "Memory/SharedPtr.hpp"
#include "Memory/WeakPtr.hpp"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/AssetInfo.h"
#include "AssetRegistry/AssetFactory.h"
#include "ShaderAssetInfo.h"
#include "RHI/Types.h"
#include "ShaderCache.h"
#include "Tasks/Tasks.h"
#include "Engine/Object.h"
#include "Memory/ObjectPtr.hpp"
#include "Memory/ObjectAllocator.hpp"

namespace Sailor
{
	class ShaderSet : public Object
	{
	public:

		// We aren't able to create shader without asset
		SAILOR_API ShaderSet(FileId uid, const TVector<std::string>& defines) : Object(std::move(uid)), m_defines(defines) {}

		SAILOR_API virtual bool IsReady() const override;

		SAILOR_API const RHI::RHIShaderPtr& GetComputeShaderRHI() const { return m_rhiComputeShader; }
		SAILOR_API RHI::RHIShaderPtr& GetComputeShaderRHI() { return m_rhiComputeShader; }

		SAILOR_API const RHI::RHIShaderPtr& GetVertexShaderRHI() const { return m_rhiVertexShader; }
		SAILOR_API RHI::RHIShaderPtr& GetVertexShaderRHI() { return m_rhiVertexShader; }

		SAILOR_API const RHI::RHIShaderPtr& GetFragmentShaderRHI() const { return m_rhiFragmentShader; }
		SAILOR_API RHI::RHIShaderPtr& GetFragmentShaderRHI() { return m_rhiFragmentShader; }

		SAILOR_API const RHI::RHIShaderPtr& GetDebugVertexShaderRHI() const { return m_rhiVertexShaderDebug; }
		SAILOR_API const RHI::RHIShaderPtr& GetDebugFragmentShaderRHI() const { return m_rhiFragmentShaderDebug; }
		SAILOR_API const RHI::RHIShaderPtr& GetDebugComputeShaderRHI() const { return m_rhiComputeShaderDebug; }

		SAILOR_API const TVector<RHI::EFormat>& GetColorAttachments() const { return m_colorAttachments; }
		SAILOR_API RHI::EFormat GetDepthStencilAttachment() const { return m_depthStencilAttachment; }

		SAILOR_API const TVector<std::string>& GetDefines() const { return m_defines; }

	protected:

		RHI::RHIShaderPtr m_rhiVertexShader{};
		RHI::RHIShaderPtr m_rhiFragmentShader{};

		RHI::RHIShaderPtr m_rhiVertexShaderDebug{};
		RHI::RHIShaderPtr m_rhiFragmentShaderDebug{};

		RHI::RHIShaderPtr m_rhiComputeShader;
		RHI::RHIShaderPtr m_rhiComputeShaderDebug;

		TVector<RHI::EFormat> m_colorAttachments{};
		RHI::EFormat m_depthStencilAttachment = RHI::EFormat::UNDEFINED;

		TVector<std::string> m_defines{};
		std::atomic<bool> m_ready{ false };

		friend class ShaderCompiler;
	};

	using ShaderSetPtr = TObjectPtr<class ShaderSet>;

	class ShaderAsset final : IYamlSerializable
	{
	public:

		SAILOR_API __forceinline const std::string& GetGlslVertexCode() const { return m_glslVertex; }
		SAILOR_API __forceinline const std::string& GetGlslFragmentCode() const { return m_glslFragment; }
		SAILOR_API __forceinline const std::string& GetGlslComputeCode() const { return m_glslCompute; }
		SAILOR_API __forceinline const std::string& GetGlslCommonCode() const { return m_glslCommon; }

		SAILOR_API __forceinline const TVector<std::string>& GetIncludes() const { return m_includes; }
		SAILOR_API __forceinline const TVector<std::string>& GetSupportedDefines() const { return m_defines; }
		SAILOR_API const TMap<std::string, glm::vec4>& GetDefaultUniformsVec4() const { return m_defaultUniformsVec4; }
		SAILOR_API const TMap<std::string, float>& GetDefaultUniformsFloat() const { return m_defaultUniformsFloat; }

		SAILOR_API const TVector<RHI::EFormat>& GetColorAttachments() const { return m_colorAttachments; }
		SAILOR_API RHI::EFormat GetDepthStencilAttachment() const { return m_depthStencilAttachment; }

		SAILOR_API bool ContainsFragment() const { return !m_glslFragment.empty(); }
		SAILOR_API bool ContainsVertex() const { return !m_glslVertex.empty(); }
		SAILOR_API bool ContainsCommon() const { return !m_glslCommon.empty(); }
		SAILOR_API bool ContainsCompute() const { return !m_glslCompute.empty(); }

		SAILOR_API virtual void Deserialize(const YAML::Node& inData);

	protected:

		// Shader's code
		std::string m_glslVertex;
		std::string m_glslFragment;
		std::string m_glslCompute;

		// Library code
		std::string m_glslCommon;

		TVector<RHI::EFormat> m_colorAttachments;
		RHI::EFormat m_depthStencilAttachment = RHI::EFormat::UNDEFINED;

		TVector<std::string> m_includes;
		TVector<std::string> m_defines;
		TMap<std::string, glm::vec4> m_defaultUniformsVec4;
		TMap<std::string, float> m_defaultUniformsFloat;
	};

#if defined(SAILOR_WEBGPU)
	// The browser consumes offline permutations and the same ShaderSet API as native nodes.
	class ShaderCompiler final : public TSubmodule<ShaderCompiler>
	{
	public:
		void LoadPackage(const nlohmann::json& programs, const Memory::ObjectAllocatorPtr& allocator);
		ShaderSetPtr GetProgram(StringHash id) const;
		TSharedPtr<ShaderAsset> LoadShaderAsset(const FileId& uid);
		Tasks::TaskPtr<ShaderSetPtr> LoadShader(FileId uid, ShaderSetPtr& outShader, const TVector<std::string>& defines = {});
		bool LoadShader_Immediate(FileId uid, ShaderSetPtr& shader, const TVector<std::string>& defines = {})
		{
			LoadShader(uid, shader, defines);
			return shader && shader->IsReady();
		}

	private:
		TMap<StringHash, ShaderSetPtr> m_programs;
		TMap<FileId, TSharedPtr<ShaderAsset>> m_assets;
		TMap<FileId, TVector<ShaderSetPtr>> m_variants;
	};
#else
	class ShaderCompiler final : public TSubmodule<ShaderCompiler>, public IAssetInfoHandlerListener,
		public IAssetRegistryContentListener, public IAssetFactory
	{
		const bool bShouldAutoCompileAllPermutations = false;

	public:
		// Keep pre-release generated shader artifacts at version 1.
		static constexpr uint32_t CacheProducerVersion = 1;

		SAILOR_API ShaderCompiler(ShaderAssetInfoHandler* infoHandler);

		SAILOR_API Tasks::TaskPtr<bool> CompileAllPermutations(const FileId& uid);
		SAILOR_API TSharedPtr<ShaderAsset> LoadShaderAsset(const FileId& uid);

		SAILOR_API virtual ~ShaderCompiler() override;

		SAILOR_API virtual void OnImportAsset(AssetInfoPtr assetInfo) override;
		SAILOR_API virtual void OnRegisterAsset(AssetInfoPtr assetInfo, bool bWasExpired) override;
		SAILOR_API virtual void OnUpdateAssetInfo(AssetInfoPtr assetInfo, bool bWasExpired) override;
		SAILOR_API void OnAssetScanStarted() override;
		SAILOR_API Tasks::TaskPtr<bool> OnAssetScanFinished() override;
		SAILOR_API virtual Tasks::TaskPtr<bool> OnEffectiveContentChanged(
			const std::string& virtualPath) override;
		SAILOR_API bool RecoverMissingShaderCacheStorage();

		SAILOR_API bool LoadAsset(FileId uid, TObjectPtr<Object>& out, bool bImmediate = true) override;
		SAILOR_API bool LoadShader_Immediate(FileId uid, ShaderSetPtr& outShader, const TVector<string>& defines = {});
		SAILOR_API Tasks::TaskPtr<ShaderSetPtr> LoadShader(FileId uid, ShaderSetPtr& outShader, const TVector<string>& defines = {});

		SAILOR_API virtual void CollectGarbage() override;

	protected:

		ShaderCache m_shaderCache;
		Memory::ObjectAllocatorPtr m_allocator;

		TConcurrentMap<FileId, TVector<TPair<uint32_t, Tasks::TaskPtr<ShaderSetPtr>>>> m_promises;
		TConcurrentMap<FileId, TSharedPtr<ShaderAsset>> m_shaderAssetsCache;
		TConcurrentMap<FileId, TVector<TPair<uint32_t, ShaderSetPtr>>> m_loadedShaders;

		using ShaderReloadResults = TVector<TPair<FileId, bool>>;
		struct ShaderResources
		{
			// Worker prepares bytecode; RHI consumes it before publication.
			ShaderCache::PermutationSpirv m_spirv;
			std::string m_assetFilename;
			RHI::RHIShaderPtr m_vertex, m_fragment, m_compute;
			RHI::RHIShaderPtr m_debugVertex, m_debugFragment, m_debugCompute;
			TVector<RHI::EFormat> m_colorAttachments;
			RHI::EFormat m_depthStencilAttachment = RHI::EFormat::UNDEFINED;
		};
		struct PreparedShaderReload
		{
			ShaderReloadResults m_results;
			TVector<TPair<ShaderSetPtr, ShaderResources>> m_resources;
		};
		// Registration uses the existing promise-map locks. Preparation never waits for Render.
		Tasks::ITaskPtr m_lastShaderPreparation;
		Tasks::ITaskPtr m_lastShaderPublication;
		struct PendingShaderChange
		{
			AssetRegistry::AssetProcessingToken m_token;
			std::string m_includePath;
			TVector<size_t> m_shaderIndices;
		};
		// Scan notifications are collected on the engine main thread only.
		TMap<FileId, PendingShaderChange> m_scanChanges;
		TSet<std::string> m_scanChangedIncludes;
		Tasks::TaskPtr<ShaderReloadResults> m_lastScanReload;
		bool m_bCollectScanChanges = false;
		bool m_bInitialScan = true;
		bool IsCollectingScanChanges() const;
		void ProcessRegisteredAsset(AssetInfoPtr assetInfo);
		void ProcessAssetUpdate(AssetInfoPtr assetInfo);

		SAILOR_API void UpdateConstantsLibrary();

		// ShaderAsset related functions
		SAILOR_API static bool GeneratePrecompiledGlsl(
			ShaderAsset* shader,
			std::string& outGLSLCode,
			const TVector<std::string>& includes,
			const TVector<std::string>& defines,
			std::string& outDiagnostic);

		// Compile related functions
		SAILOR_API bool ForceCompilePermutation(ShaderAssetInfoPtr assetInfo, uint32_t permutation);
		bool GetSpirvPermutation(const FileId& assetFileId, uint32_t permutation, ShaderCache::PermutationSpirv& outSpirv);
		SAILOR_API bool GetSpirvCode(const FileId& assetFileId, const TVector<std::string>& defines, RHI::ShaderByteCode& outVertexByteCode, RHI::ShaderByteCode& outFragmentByteCode, RHI::ShaderByteCode& outComputeByteCode, bool bIsDebug);
		SAILOR_API bool GetSpirvCode(const FileId& assetFileId, uint32_t permutation, RHI::ShaderByteCode& outVertexByteCode, RHI::ShaderByteCode& outFragmentByteCode, RHI::ShaderByteCode& outComputeByteCode, bool bIsDebug);
		SAILOR_API static bool CompileGlslToSpirv(const std::string& filename, std::string_view source, RHI::EShaderStage shaderKind, RHI::ShaderByteCode& outByteCode, bool bIsDebug);

		SAILOR_API static uint32_t GetPermutation(const TVector<std::string>& defines, const TVector<std::string>& actualDefines);
		SAILOR_API static TVector<std::string> GetDefines(const TVector<std::string>& defines, uint32_t permutation);

		bool PrepareShaderResources(const FileId& uid, uint32_t permutation, ShaderResources& resources);
		static bool CreateShaderResources(ShaderResources& resources);
		static void PublishShaderResources(ShaderSetPtr shader, const ShaderResources& resources);

		static bool SaveShaderCacheAndCombineResult(
			ShaderCache& cache,
			bool bCompiledSuccessfully);
		static TVector<FileId> MergeShaderDependencyCandidates(
			const TVector<FileId>& parsedShaderIds,
			const TVector<FileId>& loadedShaderIds);
		static std::string NormalizeShaderExtension(std::string_view filepath);
		static bool DoesShaderIncludePath(
			const TVector<std::string>& includes,
			std::string_view relativePath);

		template<typename TValue>
		static size_t FindPermutationIndex(
			const TVector<TPair<uint32_t, TValue>>& entries,
			uint32_t permutation)
		{
			return entries.FindIf([permutation](const auto& entry)
				{
					return entry.m_first == permutation;
				});
		}

		template<typename TValue>
		static bool RemovePermutationEntry(
			TVector<TPair<uint32_t, TValue>>& entries,
			uint32_t permutation)
		{
			const size_t index = FindPermutationIndex(entries, permutation);
			if (index == static_cast<size_t>(-1))
			{
				return false;
			}
			entries.RemoveAt(index);
			return true;
		}

		static void RemoveFinishedPromiseEntries(
			TVector<TPair<uint32_t, Tasks::TaskPtr<ShaderSetPtr>>>& entries);

		template<typename TValue, typename TPredicate>
		static void RemoveMatchingEntries(
			TVector<TPair<uint32_t, TValue>>& entries,
			TPredicate&& predicate)
		{
			for (size_t index = entries.Num(); index > 0; --index)
			{
				if (predicate(entries[index - 1].m_second))
				{
					entries.RemoveAt(index - 1);
				}
			}
		}

		SAILOR_API void ReplaceTabsWithSpaces(AssetInfoPtr assetInfo) const;
		Tasks::TaskPtr<bool> ReloadShader(ShaderAssetInfoPtr assetInfo);
		Tasks::TaskPtr<bool> ReloadShaders(const TVector<ShaderAssetInfoPtr>& assetInfos, bool invalidate = true);
		Tasks::TaskPtr<ShaderReloadResults> ReloadShaderBatch(const TVector<ShaderAssetInfoPtr>& assetInfos, bool invalidate = true);
		PreparedShaderReload PrepareShaderReload(const TVector<ShaderAssetInfoPtr>& assetInfos, bool invalidate);
		Tasks::TaskPtr<bool> ReloadShadersDependingOn(AssetInfoPtr includeAssetInfo);
		Tasks::TaskPtr<bool> ReloadShadersDependingOn(const std::string& includeVirtualPath);
		Tasks::TaskPtr<bool> CompilePermutations(ShaderAssetInfoPtr assetInfo, const TVector<uint32_t>& permutations);
		bool CompileLoadedShaderPermutations(ShaderAssetInfoPtr assetInfo);
		static Tasks::TaskPtr<bool> AggregateShaderReloadTasks(
			const TVector<Tasks::TaskPtr<bool>>& reloadTasks);
		static bool ReadShaderSourceBinary(
			const std::string& filepath,
			std::string& outSource,
			std::string& outDiagnostic);
		static bool RewriteShaderSourceInPlace(
			const std::string& filepath,
			std::string_view expectedSource,
			std::string_view replacement,
			std::string& outDiagnostic);
		static bool NormalizeShaderTabs(
			std::string_view extension,
			std::string& shaderText,
			std::string& outDiagnostic);

		SAILOR_API Tasks::TaskPtr<bool> CompileAllPermutations(ShaderAssetInfoPtr shaderAssetInfo);
		SAILOR_API TSharedPtr<ShaderAsset> LoadShaderAsset(ShaderAssetInfoPtr shaderAssetInfo);

#if defined(SAILOR_SHADER_CACHE_TEST_HOOKS)
		friend class ShaderCompilerTestAccess;
#endif
	};

#if defined(SAILOR_SHADER_CACHE_TEST_HOOKS)
	class ShaderCompilerTestAccess final
	{
	public:
		SAILOR_API static ShaderCache& GetShaderCache(ShaderCompiler& compiler);
		SAILOR_API static Tasks::TaskPtr<bool> ReloadShaderResources(ShaderCompiler& compiler, const FileId& uid);
		SAILOR_API static Tasks::ITaskPtr GetLastPreparation(ShaderCompiler& compiler);
		SAILOR_API static bool AggregateCompileResults(const bool* results, size_t count);
		SAILOR_API static bool SaveCacheAndCombineResult(
			ShaderCache& cache,
			bool bCompiledSuccessfully);
		SAILOR_API static TVector<FileId> MergeShaderDependencyCandidates(
			const TVector<FileId>& parsedShaderIds,
			const TVector<FileId>& loadedShaderIds);
		SAILOR_API static std::string NormalizeShaderExtension(std::string_view filepath);
		SAILOR_API static bool DoesShaderIncludePath(
			const TVector<std::string>& includes,
			std::string_view relativePath);
		SAILOR_API static bool NormalizeShaderTabs(
			std::string_view extension,
			std::string& shaderText,
			std::string& outDiagnostic);
		SAILOR_API static bool RewriteShaderSourceInPlace(
			const std::string& filepath,
			std::string_view expectedSource,
			std::string_view replacement,
			std::string& outDiagnostic);
		SAILOR_API static bool ReadShaderSourceBinary(
			const std::string& filepath,
			std::string& outSource,
			std::string& outDiagnostic);
		SAILOR_API static bool CompileGlslToSpirv(
			const std::string& filename,
			std::string_view source,
			RHI::EShaderStage shaderStage,
			RHI::ShaderByteCode& outByteCode,
			bool bIsDebug);
	};
#endif
#endif
}
