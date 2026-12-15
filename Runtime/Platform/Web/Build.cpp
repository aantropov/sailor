#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "AssetRegistry/World/WorldDependencies.h"
#include "Platform/Web/Assets.h"
#include "Engine/World.h"
#include <emscripten.h>
#include <fstream>

using namespace Sailor;

namespace
{
	// Only the build host provides this reader. Lookups use indexed asset IDs or
	// project-relative manifest paths, never a path taken directly from the scene.
	std::string ReadSource(const std::string& key)
	{
		EM_ASM({ Module.readSource(UTF8ToString($0)); }, key.c_str());
		std::string text;
		if (!AssetRegistry::ReadTextFile("/source", text))
		{
			throw std::runtime_error("Cannot read " + key);
		}
		return text;
	}
}

// Inspect the same reflected data that the player will instantiate. Only asset
// requests leave the engine; the world and prefab documents remain untouched.
extern "C" EMSCRIPTEN_KEEPALIVE bool SailorCollectAssets()
{
	try
	{
		App::Initialize();
		const auto allocator = Memory::ObjectAllocatorPtr::Make(Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		AssetRegistry::Source::Get().LoadPackage(YAML::LoadFile("/prefabs.yaml"), allocator);
		const auto scene = YAML::LoadFile("/scene.world");
		TSet<FileId> mounted;
		for (const auto& record : scene["prefabs"])
		{
			const auto id = FileId::FromReference(record["fileId"]);
			if (id && mounted.Insert(id))
			{
				const auto* info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<PrefabAssetInfoPtr>(id);
				if (info)
				{
					EM_ASM({ Module.mountPrefab(UTF8ToString($0)); }, info->GetAssetFilepath().c_str());
				}
			}
		}
		WorldPrefab level(FileId::Invalid);
		level.Deserialize(scene);
		if (!level.IsReady())
		{
			throw std::runtime_error(level.GetLoadDiagnostic());
		}
		std::ofstream output("/requests.yaml");
		CollectWorldDependencies(level, ReadSource, output);
		output.close();
		return output.good();
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Asset collection failed. %s", error.what());
		return false;
	}
}
