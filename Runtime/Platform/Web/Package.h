#pragma once

#include "Platform/Web/Render.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Texture/TextureStreaming.h"
#include "RHI/Mesh.h"
#include "RHI/MaterialMetadata.h"
#include "FrameGraph/RHIFrameGraph.h"
#include <nlohmann/json.hpp>

namespace Sailor { class ModelImporter; class MaterialImporter; class Material; }
namespace Sailor::TextureStreaming { struct Controller; }

namespace Sailor::Web
{
	using Json = nlohmann::json;
	using namespace RHI;

	class Package
	{
	public:
		static Package& Get();
		void Prepare();
		static constexpr uint32_t TerrainBase = 0x20000000u;
		uint32_t TerrainMaterial(FileId id, const TVector<FileId>& layers);
		uint32_t VegetationModel(FileId id, int32_t mesh, FileId material);
		void Load(const uint8_t* noise, size_t noiseLength);
		void BindSamplers(const FileId& id, RHIFrameGraph& graph);
		void Publish(const Frame& frame);
		bool Request(uint32_t source);
		void ModelReady(uint32_t index, bool loaded);
		void ImageReady(uint32_t id, uint32_t width, uint32_t height);

		void Stream();
		bool RequestImage(uint32_t slot, bool direct = false);
		bool ReleaseImage(uint32_t slot, bool force);
		uint64_t GetTextureBytes() const { return m_imageBytes; }

	private:
		struct ImageKey
		{
			std::string file;
			bool srgb, mips, repeat, nearest;

			bool operator==(const ImageKey&) const = default;
			size_t GetHash() const
			{
				size_t hash = HashString(file);
				HashCombine(hash, srgb, mips, repeat, nearest);
				return hash;
			}
		};
		struct Image
		{
			ImageKey key;
			FileId fileId;
			TexturePtr asset;
			TVector<std::string> levels;
			TextureStreaming::State state;
			TVector<TPair<RHIMaterialPtr, StringHash>> users;
			TVector<MaterialPtr> waiting;
			RHITexturePtr texture;
			bool pinned = false;
			bool direct = false;
			uint32_t pending = UINT32_MAX;
			uint32_t held = 0;
			double retry = 0;

			bool CanEvict(uint32_t frame) const
			{
				return !pinned && frame - held > 2 && pending == TextureStreaming::NoMip &&
					asset.GetNumRetainedReferences() == 2;
			}
		};
		struct Material
		{
			RHIMaterialPtr rhi;
			RHIMaterialMetadata metadata;
			TVector<TexturePtr> targets;
			uint64_t revision = 0;
			uint32_t bindingOwner = 0;
		};
		struct MaterialSource
		{
			FileId id;
			StringHash program;
			bool skinned;
			TVector<FileId> layers;
		};
		enum class MeshState { Unloaded, Pending, Resident, Failed };
		struct Geometry
		{
			FileId fileId;
			std::string file;
			TVector<bool> skinned;
			TVector<uint32_t> variants;
			uint32_t used = 0;
			MeshState state = MeshState::Unloaded;

			void SetUploadFailed(bool failed);
			void Upload();
		};
		struct Model
		{
			uint32_t geometry;
			int32_t meshIndex;
			TVector<int32_t> materials;
			TVector<FileId> overrides;
			RHISceneProxyResourcePtr topology;
			Math::AABB bounds;
			uint32_t revision = 0;
		};

		uint32_t FindModel(FileId id, int32_t mesh, const TVector<MaterialPtr>& materials);
		bool RequestGeometry(uint32_t index, bool retry = false);
		void ReleaseGeometry(FileId id);
		void Bind(Model& model, const TerrainMesh* terrain = nullptr);
		friend class Sailor::ModelImporter;
		friend class Sailor::MaterialImporter;
		friend struct Sailor::AssetRegistry::Source;
		void BindSampler(Material& material, const ShaderLayoutBinding& field, uint32_t slot, TexturePtr target);
		void RefreshMaterial(uint32_t index, const Sailor::Material& source);

		uint32_t RegisterImage(FileId id, bool pinned, bool dither = false);
		void Fetch(uint32_t image, uint32_t level);
		void LoadClouds(const uint8_t* noise, size_t length);

		struct Instance
		{
			size_t identity = 0;
			uint32_t source = UINT32_MAX;
			RHISceneProxyResourcePtr overrideLods;
			ModelPtr retained;
		};
		TVector<Instance> m_active;
		TVector<MaterialSource> m_materialSources;
		TVector<Model> m_terrainModels;
		TMap<FileId, uint32_t> m_geometryById;
		TVector<Geometry> m_geometry;
		TVector<Model> m_models;
		TVector<Material> m_materials;
		TMap<FileId, TVector<uint32_t>> m_materialsById;
		TVector<Image> m_images;
		TMap<ImageKey, uint32_t> m_files;
		TMap<FileId, TVector<TPair<StringHash, uint32_t>>> m_samplers;
		RHITexturePtr m_clouds[2];
		uint32_t m_sky = UINT32_MAX;
		uint32_t m_frame = 1;
		uint32_t m_pending = 0;
		uint64_t m_imageBytes = 0;
		TextureStreaming::Controller* m_streaming = nullptr;
	};
}
