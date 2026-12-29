#include "AssetRegistry/AssetRegistryInternal.h"
#include "YamlExceptionBoundary.h"
#include <fstream>

using namespace Sailor;
using namespace Sailor::AssetRegistryInternal;
using namespace Sailor::Workspace;

bool AssetRegistry::SaveCatalog(std::string& diagnostic) const
{
	// Store virtual paths, including shadowed engine assets accessible only by ID.
	// Never persist the staging directory or a machine's cache state.
	return External::GuardYamlExceptions([&]()
	{
		for (const auto& mount : m_source->m_contentMounts)
		{
			if (!IsInside(m_workspaceContext.GetRoot(), mount.m_root))
			{
				throw std::runtime_error("Asset catalogs require staged content inside the game package.");
			}
			const auto catalog = mount.m_root / "assets.yaml";
			if (std::filesystem::exists(catalog))
			{
				throw std::runtime_error("Reserved game catalog path already exists: " + PathToUtf8(catalog));
			}
			std::ofstream file(catalog, std::ios::binary);
			YAML::Emitter out(file);
			out << YAML::BeginMap << YAML::Key << "version" << YAML::Value << 1
				<< YAML::Key << "assets" << YAML::Value << YAML::BeginMap;
			for (const auto& pair : m_loadedAssetInfo)
			{
				const auto& info = **pair.m_second;
				if (info.GetMountKind() != mount.m_kind)
				{
					continue;
				}
				const auto& path = info.GetVirtualAssetFilepath();
				const auto& meta = info.GetVirtualMetaFilepath();
				if (!IsSafeVirtualPath(path))
				{
					throw std::runtime_error("Cannot package asset " + info.GetAssetFilepath());
				}
				out << YAML::Key << pair.m_first.ToString() << YAML::Value << YAML::BeginMap
					<< YAML::Key << "path" << YAML::Value << path
					<< YAML::Key << "metadata" << YAML::Value << info.Serialize();
				if (!meta.empty() && meta != GetMetaFilePath(path))
				{
					out << YAML::Key << "meta" << YAML::Value << meta;
				}
				out << YAML::EndMap;
			}
			out << YAML::EndMap << YAML::EndMap;
			file.close();
			if (!file || !out.good())
			{
				throw std::runtime_error("Cannot write assets.yaml");
			}
		}
	}, diagnostic);
}

bool AssetRegistry::LoadCatalog(const TVector<FileSystem::ArchiveMountPtr>& archives, std::string& diagnostic)
{
	if (!m_loadedAssetInfo.IsEmpty())
	{
		diagnostic = "Asset catalogs must be loaded into an empty registry.";
		return false;
	}
	return External::GuardYamlExceptions([&]()
	{
		for (const auto& archive : archives)
		{
			const auto& root = archive->GetRoot();
			if (root != m_workspaceContext.GetContent() && root != m_workspaceContext.GetEngineContent())
			{
				m_source->m_contentMounts.Add({ root, EAssetMountKind::Workspace, 100, false });
			}
		}
		// Mounts are ordered engine first. The project wins path lookups, while
		// both assets remain addressable by FileId. Legacy games use one root.
		for (const auto& mount : m_source->m_contentMounts)
		{
			if (mount.m_kind == EAssetMountKind::Engine && mount.m_root == m_workspaceContext.GetContent())
			{
				continue;
			}
			const auto catalog = PathToUtf8(mount.m_root / "assets.yaml");
			std::string text;
			if (!ReadAllTextFile(catalog, text))
			{
				throw std::runtime_error("Cannot read game asset catalog " + catalog);
			}
			const auto document = YAML::Load(text);
			const auto assets = document["assets"];
			if (document["version"].as<unsigned>(0) != 1 || !assets.IsMap())
			{
				throw std::runtime_error("Invalid assets.yaml catalog or version.");
			}
			for (const auto& entry : assets)
			{
				const FileId id = FileId::FromReference(entry.first);
				const auto& data = entry.second;
				if (m_loadedAssetInfo.ContainsKey(id))
				{
					throw std::runtime_error("Duplicate FileId " + id.ToString() + " in " + catalog);
				}
				if (!RegisterCatalogAsset(id, data, mount))
				{
					throw std::runtime_error("Invalid assets.yaml entry " + entry.first.Scalar());
				}
				auto* info = m_loadedAssetInfo[id];
				const auto& path = info->m_virtualAssetFilepath;
				const auto physical = PathFromUtf8(info->GetAssetFilepath());
				const auto meta = data["meta"].as<std::string>(GetMetaFilePath(path));
				if (!IsSafeVirtualPath(meta) || PathFromUtf8(meta).parent_path() != PathFromUtf8(path).parent_path())
				{
					throw std::runtime_error("Invalid metadata path in assets.yaml for " + path);
				}
				info->m_virtualMetaFilepath = meta;
				info->m_metaFilepath = PathToUtf8(mount.m_root / PathFromUtf8(meta));
				auto registerPath = [&](const std::string& name)
				{
					const auto key = VirtualPathKey(name);
					const auto previous = m_source->m_contentFileWinners.Find(key);
					if (previous != m_source->m_contentFileWinners.end() && previous.Value().m_mountKind == mount.m_kind)
					{
						throw std::runtime_error("Duplicate asset path in " + catalog + ": " + name);
					}
					m_fileIds[key] = id;
					m_source->m_contentFileWinners[key] = AssetReadLocation{ physical, name, info->m_mountKind, false };
				};
				if (meta == GetMetaFilePath(path))
				{
					registerPath(path);
					m_source->m_physicalFileIds[PathKey(physical)] = id;
				}
				// Cooked files can move to another archive and share payloads. Keep
				// the original lookup name bound to its own FileId and sampler.
				if (const auto alias = data["alias"])
				{
					const auto name = alias.as<std::string>();
					if (!IsSafeVirtualPath(name))
					{
						throw std::runtime_error("Invalid asset alias in " + catalog + ": " + name);
					}
					registerPath(name);
				}
			}
		}
	}, diagnostic);
}
