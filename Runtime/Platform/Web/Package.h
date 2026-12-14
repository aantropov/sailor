#pragma once

#include "Platform/Web/Render.h"
#include "AssetRegistry/Texture/TextureStreaming.h"
#include "RHI/Mesh.h"
#include "RHI/MaterialMetadata.h"
#include "FrameGraph/RHIFrameGraph.h"
#include <nlohmann/json.hpp>

namespace Sailor { class ModelImporter; class Material; }
namespace Sailor::TextureStreaming { struct Controller; }

namespace Sailor::Web
{
	using Json = nlohmann::json;
	using namespace RHI;

	class Package
	{
	public:
		static Package& Get();
		void Prepare(Json manifest);
		uint32_t GetModelCount() const { return m_sourceCount; }
		void Load(const uint8_t* geometry, size_t length, const uint8_t* noise, size_t noiseLength);
		void BindSamplers(const FileId& id, RHIFrameGraph& graph);
		void Publish(const Frame& frame);
		bool Request(uint32_t source);
		void MeshReady(uint32_t source, const uint8_t* bytes, size_t size);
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
			TVector<TPair<RHIShaderBindingSetPtr, StringHash>> users;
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
		};
		struct Draw
		{
			uint32_t slot, meshIndex;
			uint32_t vertexOffset, vertexStride, indexOffset;
			TVector<glm::uvec2> lods;
			Math::AABB bounds;
			RHIMeshPtr mesh;

			RHIMeshPtr& GetMesh();
			void Bind(const RHIBufferPtr& vertices, const RHIBufferPtr& indices);
		};
		enum class MeshState { Unloaded, Pending, Resident, Failed };
		struct Geometry
		{
			FileId fileId;
			int32_t meshIndex = -1;
			std::string file;
			TVector<Draw> draws;
			Math::AABB bounds;
			TVector<uint32_t> variants;
			uint32_t revision = 0;
			uint32_t used = 0;
			MeshState state = MeshState::Unloaded;

			void Bind(const RHIBufferPtr& storage);
			void SetUploadFailed(bool failed);
		};
		struct Model
		{
			uint32_t geometry;
			TVector<uint32_t> materials;
			TVector<FileId> overrides;
			RHISceneProxyResourcePtr topology;
		};

		uint32_t FindModel(FileId id, int32_t mesh, const TVector<MaterialPtr>& materials) const;
		bool RequestGeometry(uint32_t index, bool retry = false);
		void Bind(Model& model, const TerrainMesh* terrain = nullptr);
		friend class Sailor::ModelImporter;
		friend class Sailor::Material;
		void BindSampler(Material& material, const ShaderLayoutBinding& field, uint32_t slot, TexturePtr target);
		void RefreshMaterial(uint32_t index, const Sailor::Material& source);

		uint32_t RegisterImage(const Json& info, const Json& catalog, bool pinned);
		void Fetch(uint32_t image, uint32_t level);
		void LoadMaterial(const Json& material, const Json& catalog);
		void LoadClouds(const uint8_t* noise, size_t length);

		struct Instance
		{
			size_t identity = 0;
			uint32_t source = UINT32_MAX;
			RHISceneProxyResourcePtr overrideLods;
		};
		TVector<Instance> m_active;
		Json m_manifest;
		TMap<FileId, TVector<uint32_t>> m_geometryById;
		TVector<Geometry> m_geometry;
		TVector<Model> m_models;
		uint32_t m_geometryCount = 0;
		TVector<Material> m_materials;
		TMap<FileId, TVector<uint32_t>> m_materialsById;
		TVector<Image> m_images;
		TMap<ImageKey, uint32_t> m_files;
		TMap<FileId, TVector<TPair<StringHash, uint32_t>>> m_samplers;
		RHITexturePtr m_clouds[2];
		uint32_t m_sky = UINT32_MAX;
		uint32_t m_sourceCount = 0;
		uint32_t m_frame = 1;
		uint32_t m_pending = 0;
		uint64_t m_imageBytes = 0;
		TextureStreaming::Controller* m_streaming = nullptr;
	};
}
