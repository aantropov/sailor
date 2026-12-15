#pragma once
#include "AssetRegistry/FileId.h"
#include <functional>

namespace Sailor
{
	class WorldPrefab;
	class AssetRegistry;

	bool ValidateWorldAssets(AssetRegistry& registry, const std::string& name, std::string& diagnostic);

	// Keep independent chunks separate so large worlds do not merge every
	// chunk's YAML storage into the startup document.
	struct WorldDependencies
	{
		YAML::Node startup;
		TVector<YAML::Node> chunks;
		TSet<FileId> required;
		TSet<std::string> manifests;

		void Require(const FileId& id)
		{
			if (id && id.ToString() != "00000000-0000-0000-0000-000000000000")
			{
				required.Insert(id);
			}
		}

		void Add(const char* usage, const FileId& id)
		{
			if (id)
			{
				Require(id);
				startup[usage].push_back(id.ToString());
			}
		}
	};

	struct ReadAssetSource
	{
		std::function<std::string(const std::string&)> manifest;
		std::function<std::string(const FileId&)> world;
	};
	SAILOR_API WorldDependencies CollectWorldDependencies(const WorldPrefab& level, const ReadAssetSource& readSource);
}
