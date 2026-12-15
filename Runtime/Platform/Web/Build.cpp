#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "AssetRegistry/Packaging/AssetPackage.h"
#include "Platform/Web/Assets.h"
#include "Engine/World.h"
#include <emscripten.h>

using namespace Sailor;
using namespace Sailor::Packaging;

std::string Sailor::Packaging::ContentName(std::string_view data)
{
	std::string name(32, '0');
	EM_ASM({ Module.hash($0, $1, $2); }, data.data(), data.size(), name.data());
	return name;
}

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorPrepareAssets()
{
	try
	{
		App::Initialize();
		AssetPackage package("/Project", "/Engine", "/Output");
		const auto allocator = Memory::ObjectAllocatorPtr::Make(Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		AssetRegistry::Source::Get().LoadPackage(package.Prefabs(), allocator);
		const auto scene = Load("/Output/scene.world");
		TSet<FileId> mounted;
		for (const auto& record : scene["prefabs"])
		{
			const auto id = FileId::FromReference(record["fileId"]);
			if (id && mounted.Insert(id))
			{
				const auto* info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<PrefabAssetInfoPtr>(id);
				if (info)
				{
					const auto& prefab = package.Get(Id(record["fileId"]), "Prefab");
					const Path path = info->GetAssetFilepath();
					std::filesystem::create_directories(path.parent_path());
					Write(path, Read(prefab.path));
				}
			}
		}
		WorldPrefab level(FileId::Invalid);
		level.Deserialize(scene);
		if (!level.IsReady())
		{
			throw std::runtime_error(level.GetLoadDiagnostic());
		}
		auto dependencies = CollectWorldDependencies(level, {
			[](const std::string& name) { return Read(Resolve("/Project", name)); },
			[&](const FileId& id) { return Read(package.Get(Id(Node(id.ToString())), "WorldPrefab").path); }
		});
		package.Publish(dependencies, std::filesystem::exists("/settings.yaml") ? Load("/settings.yaml") : Node{});
		return true;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Asset preparation failed. %s", error.what());
		return false;
	}
}
