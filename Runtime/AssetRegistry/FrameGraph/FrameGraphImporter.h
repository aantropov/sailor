#pragma once
#include "Core/Defines.h"
#include "Engine/Types.h"
#include "Settings/GraphicsSettings.h"
#include "RHI/Types.h"
#include <string>
#include <optional>
#include "Containers/Vector.h"
#include "AssetRegistry/AssetFactory.h"
#include "Core/Submodule.h"
#include "Memory/SharedPtr.hpp"
#include "Memory/WeakPtr.hpp"
#include "AssetRegistry/FrameGraph/FrameGraphAssetInfo.h"
#include "FrameGraph/RHIFrameGraph.h"
#include "FrameGraph/BaseFrameGraphNode.h"
#include "AssetRegistry/FrameGraph/FrameGraphParser.h"

namespace Sailor
{
	class FrameGraph : public Object
	{
	public:

		SAILOR_API FrameGraph(const FileId& uid) : Object(uid) {}
		SAILOR_API virtual bool IsReady() const override { return true; }

		SAILOR_API RHI::RHIFrameGraphPtr GetRHI() { return m_frameGraph; }

	protected:

		RHI::RHIFrameGraphPtr m_frameGraph;

		friend class FrameGraphImporter;
	};

	using FrameGraphPtr = TObjectPtr<FrameGraph>;

	class FrameGraphImporter final : public TSubmodule<FrameGraphImporter>, public IAssetInfoHandlerListener, public IAssetFactory
	{
	public:

		using PrepareSamplers = void (*)(const FileId&, RHI::RHIFrameGraph&);

		SAILOR_API FrameGraphImporter(FrameGraphAssetInfoHandler* infoHandler, PrepareSamplers prepare = nullptr);
		SAILOR_API virtual ~FrameGraphImporter() override;

		SAILOR_API virtual void OnImportAsset(AssetInfoPtr assetInfo) override;
		SAILOR_API virtual void OnUpdateAssetInfo(AssetInfoPtr assetInfo, bool bWasExpired) override;

		SAILOR_API FrameGraphAssetPtr LoadFrameGraphAsset(FileId uid, const Settings::GraphicsExtent* outputExtent = nullptr,
			float resolutionFactor = 1.0f, std::optional<Settings::EGraphicsQuality> quality = {});
		SAILOR_API bool LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate = true) override;
		SAILOR_API bool LoadFrameGraph(FileId uid, FrameGraphPtr& outFrameGraph);
		SAILOR_API bool Instantiate(FileId uid, FrameGraphPtr& outFrameGraph);
		SAILOR_API bool Instantiate(FileId uid, FrameGraphPtr& outFrameGraph, const Settings::GraphicsExtent& outputExtent, Settings::EGraphicsQuality quality, const Settings::GraphicsQualityProfile& profile);
		SAILOR_API static const char* GetRendererAssetPath();
		// Main-thread configuration lookup; does not instantiate GPU resources or resolve viewport sizes.
		SAILOR_API bool GetEnvironmentMap(std::string& outPath, std::string& outDiagnostic);

	protected:

		friend class FrameGraphImporterTestAccess;

		SAILOR_API FrameGraphPtr BuildFrameGraph(const FileId& uid, const FrameGraphAssetPtr& frameGraphAsset,
			Settings::EGraphicsQuality quality, const Settings::GraphicsQualityProfile& profile) const;

		PrepareSamplers m_prepareSamplers;
		TConcurrentMap<FileId, FrameGraphPtr> m_loadedFrameGraphs{};
		Memory::ObjectAllocatorPtr m_allocator{};
		FileId m_environmentRenderer;
		FileRevision m_environmentRendererRevision;
		std::string m_environmentMap;
	};
}
