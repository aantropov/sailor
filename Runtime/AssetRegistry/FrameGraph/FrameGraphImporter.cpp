#include "FrameGraphImporter.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "Settings/GraphicsSettings.h"
#include "FrameGraph/FrameGraphNode.h"
#include "RHI/Renderer.h"
#include "RHI/RenderTarget.h"
#include "RHI/Surface.h"
#include "RHI/Texture.h"

#include <algorithm>
#include <cmath>

using namespace Sailor;

FrameGraphImporter::FrameGraphImporter(FrameGraphAssetInfoHandler* infoHandler, PrepareSamplers prepare) : m_prepareSamplers(prepare)
{
	SAILOR_PROFILE_FUNCTION();
	m_allocator = Memory::ObjectAllocatorPtr::Make(Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
	infoHandler->Subscribe(this);
}

FrameGraphImporter::~FrameGraphImporter()
{
	for (auto& instance : m_loadedFrameGraphs)
	{
		instance.m_second.DestroyObject(m_allocator);
	}
}

void FrameGraphImporter::OnImportAsset(AssetInfoPtr assetInfo)
{
}

void FrameGraphImporter::OnUpdateAssetInfo(AssetInfoPtr assetInfo, bool bWasExpired)
{
	if (assetInfo->GetFileId() == m_environmentRenderer)
		m_environmentRendererRevision = {};
}

const char* FrameGraphImporter::GetRendererAssetPath()
{
	return App::HasEditor() ? "EditorCamera.renderer" : "DefaultRenderer.renderer";
}

bool FrameGraphImporter::GetEnvironmentMap(std::string& outPath, std::string& outDiagnostic)
{
	outPath.clear();
	outDiagnostic.clear();
	const auto* asset = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(GetRendererAssetPath());
	FileRevision revision;
	if (!asset || !Utils::TryGetFileRevision(asset->GetAssetFilepath(), revision))
	{
		outDiagnostic = "cannot read the active renderer configuration";
		return false;
	}
	if (asset->GetFileId() != m_environmentRenderer || revision != m_environmentRendererRevision)
	{
		std::string text;
		if (!AssetRegistry::ReadAllTextFile(asset->GetAssetFilepath(), text))
		{
			outDiagnostic = "cannot read renderer '" + asset->GetAssetFilepath() + "'";
			return false;
		}
		std::string environmentMap;
		try
		{
			const auto document = YAML::Load(text);
			for (const auto& entry : document["frame"])
			{
				FrameGraphAsset::Node node;
				node.Deserialize(entry);
				if (node.m_name != "Environment") continue;
				if (const auto it = node.m_values.Find("EnvironmentMap"); it != node.m_values.end())
					environmentMap = it->m_second->GetString();
				break;
			}
		}
		catch (const YAML::Exception& error)
		{
			outDiagnostic = "cannot read renderer '" + asset->GetAssetFilepath() + "': " + error.what();
			return false;
		}
		m_environmentRenderer = asset->GetFileId();
		m_environmentRendererRevision = revision;
		m_environmentMap = std::move(environmentMap);
	}
	outPath = m_environmentMap;
	return true;
}

FrameGraphAssetPtr FrameGraphImporter::LoadFrameGraphAsset(FileId uid, const Settings::GraphicsExtent* outputExtent, float resolutionFactor)
{
	SAILOR_PROFILE_FUNCTION();

	if (FrameGraphAssetInfoPtr assetInfo = dynamic_cast<FrameGraphAssetInfoPtr>(App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(uid)))
	{
		SAILOR_PROFILE_TEXT(assetInfo->GetAssetFilepath());

		const std::string& filepath = assetInfo->GetAssetFilepath();

		std::string text;

		if (!AssetRegistry::ReadAllTextFile(filepath, text))
		{
			SAILOR_LOG_ERROR("Cannot load frame graph '%s': cannot read the file.", filepath.c_str());
			return {};
		}

		try
		{
			auto frameGraphAsset = FrameGraphAssetPtr::Make();
			if (outputExtent)
			{
				frameGraphAsset->Deserialize(YAML::Load(text), *outputExtent, resolutionFactor);
			}
			else
			{
				frameGraphAsset->Deserialize(YAML::Load(text));
			}
			return frameGraphAsset;
		}
		catch (const YAML::Exception& error)
		{
			SAILOR_LOG_ERROR("Cannot load frame graph '%s': %s", filepath.c_str(), error.what());
			return {};
		}
	}

	SAILOR_LOG("Cannot find frameGraph asset info with FileId: %s", uid.ToString().c_str());
	return FrameGraphAssetPtr();
}

bool FrameGraphImporter::LoadAsset(FileId uid, ObjectPtr& out, bool)
{
	FrameGraphPtr graph;
	if (!App::GetSubmodule<RHI::Renderer>() || !LoadFrameGraph(uid, graph))
	{
		return false;
	}
	out = graph;
	return true;
}

bool FrameGraphImporter::LoadFrameGraph(FileId uid, FrameGraphPtr& outFrameGraph)
{
	auto it = m_loadedFrameGraphs.Find(uid);
	if (it != m_loadedFrameGraphs.end())
	{
		outFrameGraph = (*it).m_second;
		return true;
	}

	if (!Instantiate(uid, outFrameGraph))
	{
		return false;
	}

	m_loadedFrameGraphs.At_Lock(uid) = outFrameGraph;
	m_loadedFrameGraphs.Unlock(uid);
	return true;
}

FrameGraphPtr FrameGraphImporter::BuildFrameGraph(const FileId& uid, const FrameGraphAssetPtr& frameGraphAsset) const
{
	RHI::RHIFrameGraphPtr pRhiFrameGraph = RHI::RHIFrameGraphPtr::Make();

	// A package may already have resident textures with graph-specific sampling modes.
	if (m_prepareSamplers)
	{
		m_prepareSamplers(uid, *pRhiFrameGraph);
	}
	for (const auto& sampler : frameGraphAsset->m_samplers)
	{
		const auto name = StringHash::Runtime(sampler.m_first);
		if (pRhiFrameGraph->GetSampler(name))
		{
			continue;
		}
		TexturePtr texture;
		if (sampler.m_second->m_fileId)
		{
			App::GetSubmodule<TextureImporter>()->LoadTexture(sampler.m_second->m_fileId, texture);
		}
		else if (auto assetInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(sampler.m_second->m_path))
		{
			App::GetSubmodule<TextureImporter>()->LoadTexture(assetInfo->GetFileId(), texture);
		}
		if (!texture)
		{
			const std::string source = sampler.m_second->m_fileId ? sampler.m_second->m_fileId.ToString() : sampler.m_second->m_path;
			SAILOR_LOG_ERROR("Cannot build frame graph %s: sampler '%s' could not load texture '%s'.",
				uid.ToString().c_str(), sampler.m_first.c_str(), source.c_str());
			return {};
		}
		if (!texture->IsReady())
		{
			return {};
		}
		pRhiFrameGraph->SetSampler(name, texture->GetRHI());
	}

	if (!pRhiFrameGraph->Build(*frameGraphAsset))
	{
		return {};
	}

	FrameGraphPtr pFrameGraph = FrameGraphPtr::Make(m_allocator, uid);
	pFrameGraph->m_frameGraph = pRhiFrameGraph;

	// Default graphs receive active settings
	pRhiFrameGraph->SetCameraQuality(App::GetActiveGraphicsQuality(), App::GetActiveGraphicsSettings());

	return pFrameGraph;
}

bool FrameGraphImporter::Instantiate(FileId uid, FrameGraphPtr& outFrameGraph)
{
	if (auto pFrameGraphAsset = LoadFrameGraphAsset(uid))
	{
		if (FrameGraphPtr pFrameGraph = BuildFrameGraph(uid, pFrameGraphAsset))
		{
			outFrameGraph = pFrameGraph;
			return true;
		}
	}

	return false;
}

bool FrameGraphImporter::Instantiate(FileId uid, FrameGraphPtr& outFrameGraph, const Settings::GraphicsExtent& outputExtent, Settings::EGraphicsQuality quality, const Settings::GraphicsQualityProfile& profile)
{
	if (auto pFrameGraphAsset = LoadFrameGraphAsset(uid, &outputExtent, profile.GetResolutionFactor(outputExtent)))
	{
		if (FrameGraphPtr pFrameGraph = BuildFrameGraph(uid, pFrameGraphAsset))
		{
			// Override with explicit camera values before publication
			pFrameGraph->m_frameGraph->SetCameraOutputExtent(outputExtent);
			pFrameGraph->m_frameGraph->SetCameraQuality(quality, profile);
			outFrameGraph = pFrameGraph;
			return true;
		}
	}

	return false;
}
