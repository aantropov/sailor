#pragma once

#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "AssetRegistry/Texture/TextureImporter.h"

namespace Sailor::Web
{
	class PackagedTexture final : public Texture
	{
	public:
		using Texture::Texture;
		void Upload();
		bool m_direct = false;
		bool m_panorama = false;
		RHI::ETextureFormat m_targetFormat = RHI::ETextureFormat::UNDEFINED;
		void SetResident(const RHI::RHITexturePtr& texture, const TextureStreaming::State& state, bool mips, bool streamed)
		{
			m_rhiTexture = streamed ? nullptr : texture;
			m_width = state.m_width;
			m_height = state.m_height;
			m_mipLevels = mips ? std::bit_width((std::max)(state.m_width, state.m_height)) : 1u;
			m_streamingSlot.store(streamed ? state.m_slot : 0u, std::memory_order_release);
		}
		using Texture::SetDecodedData;
	};
}

namespace Sailor
{
	struct AssetRegistry::Source
	{
		static Source& Get() { return *App::GetSubmodule<AssetRegistry>()->m_source; }
		void LoadPackage(const YAML::Node& package, const Memory::ObjectAllocatorPtr& allocator);
		TextureStreaming::Controller* InitializeTextures();
		uint32_t RegisterSampler(FileId uid, const RHI::RHITexturePtr& texture);
		void SetSampler(uint32_t slot, const RHI::RHITexturePtr& texture);
		void RegisterMaterial(FileId uid, const RHI::RHIMaterialPtr& material);
		FileId RegisterShader(std::string_view path);

		struct Entry
		{
			IAssetFactory* factory;
			YAML::Node data;
			ObjectPtr cached;
			uint32_t sampler = 0;
		};

		template<typename T, typename Create>
		Tasks::TaskPtr<TObjectPtr<T>> Load(FileId id, TObjectPtr<T>& out, IAssetFactory* factory, Create create);
		bool TryUnload(FileId id, IAssetFactory* factory);

		TMap<FileId, Entry> m_entries;
		TMap<FileId, TVector<RHI::RHIMaterialPtr>> m_materials;
		Memory::ObjectAllocatorPtr m_allocator;
		bool m_deviceReady = false;
	};

	struct ShaderCompiler::Source
	{
		static Source& Get() { return *App::GetSubmodule<ShaderCompiler>()->m_source; }
		void LoadAssets(const YAML::Node& shaders);
		void LoadPackage(const nlohmann::json& programs, const Memory::ObjectAllocatorPtr& allocator);
		ShaderSetPtr GetProgram(StringHash id) const;

		TMap<StringHash, ShaderSetPtr> m_programs;
		TMap<FileId, TSharedPtr<ShaderAsset>> m_assets;
		TMap<FileId, TVector<ShaderSetPtr>> m_variants;
	};
}
