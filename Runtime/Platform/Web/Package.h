#pragma once

#include "Platform/Web/Render.h"
#include "AssetRegistry/Texture/TextureStreaming.h"
#include "RHI/Mesh.h"
#include "FrameGraph/RHIFrameGraph.h"
#include <nlohmann/json.hpp>

namespace Sailor::Web
{
	using Json = nlohmann::json;
	using namespace RHI;

	class Package
	{
	public:
		void Load(const Json& manifest, const uint8_t* geometry, size_t length, const uint8_t* noise, size_t noiseLength);
		void BuildGraph(RHIFrameGraph& graph, const FrameGraphAsset& asset, const std::string& key);
		void Publish(const Frame& frame);
		bool Request(uint32_t source);
		void MeshReady(uint32_t source, const uint8_t* bytes, size_t size);
		void ImageReady(uint32_t id, uint32_t width, uint32_t height);

		void Stream(TextureStreaming::Controller& controller);
		size_t GetSamplerCount() const { return m_images.Num() + 1; }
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
			RHITexturePtr texture;
			bool pinned = false;
			uint32_t pending = UINT32_MAX;
			uint32_t held = 0;
			double retry = 0;
		};
		struct Material
		{
			RHIMaterialPtr rhi;
			TVector<uint32_t> slots;
			TVector<TexturePtr> targets;
			glm::vec4 color{ 1.0f };
			float cutoff = 0.5f;
			bool hasBaseColor = false;
		};
		struct Draw
		{
			uint32_t material;
			uint32_t vertices, skin, indices;
			TVector<glm::uvec2> lods;
			Math::Sphere bounds;
		};
		struct Model
		{
			std::string file;
			TVector<Draw> draws;
			RHISceneProxyResourcePtr topology;
			Math::AABB bounds;
			uint32_t revision = 0;
			uint32_t used = 0;
			bool pending = false;
		};

		uint32_t RegisterImage(const Json& info, const Json& catalog, bool pinned);
		void Fetch(uint32_t image, uint32_t level);
		void LoadMaterial(const Json& material, const Json& catalog);
		void Upload(Model& model, const uint8_t* bytes, size_t size, const TerrainMesh* terrain = nullptr);
		void LoadClouds(const uint8_t* noise, size_t length);

		struct ParticlePass
		{
			StringHash tag;
			uint32_t source, shadow;
		};
		TMap<std::string, TVector<ParticlePass>> m_particles;
		struct Instance
		{
			size_t identity = 0;
			uint32_t source = UINT32_MAX;
			RHISceneProxyResourcePtr overrideLods;
		};
		TVector<Instance> m_active;
		TVector<Model> m_models;
		TVector<Material> m_materials;
		TVector<Image> m_images;
		TMap<ImageKey, uint32_t> m_files;
		TMap<std::string, TVector<TPair<StringHash, uint32_t>>> m_samplers;
		RHITexturePtr m_clouds[2];
		uint32_t m_sky = UINT32_MAX;
		uint32_t m_sourceCount = 0;
		uint32_t m_frame = 1;
		uint32_t m_pending = 0;
		uint64_t m_imageBytes = 0;
		uint32_t m_failures = 0;
		bool m_streaming = false;
	};
}
