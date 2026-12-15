#include "WorldDependencies.h"
#include "WorldPrefabImporter.h"
#include "AssetRegistry/AssetRegistry.h"

using namespace Sailor;

bool Sailor::ValidateWorldAssets(AssetRegistry& registry, const std::string& name, std::string& diagnostic)
{
	try
	{
		auto read = [&](const std::string& path) {
			std::string text;
			if (!registry.ReadContentText(path, text))
			{
				throw std::runtime_error("Missing content file " + path);
			}
			return text;
		};
		auto world = [&](const FileId& id) {
			const auto* info = registry.GetAssetInfoPtr<WorldPrefabAssetInfoPtr>(id);
			std::string text;
			if (!info || !AssetRegistry::ReadTextFile(info->GetAssetFilepath(), text))
			{
				throw std::runtime_error("Missing world " + id.ToString());
			}
			return text;
		};
		WorldPrefab level(FileId::Invalid);
		if (!level.LoadText(read(name)))
		{
			throw std::runtime_error(level.GetLoadDiagnostic());
		}
		const auto dependencies = CollectWorldDependencies(level, { read, world });
		for (const auto& id : dependencies.required)
		{
			if (!registry.GetAssetInfoPtr<AssetInfoPtr>(id))
			{
				throw std::runtime_error("Missing asset " + id.ToString());
			}
		}
		return true;
	}
	catch (const std::exception& error)
	{
		diagnostic = name + ": " + error.what();
		return false;
	}
}
