#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Animation/AnimationImporter.h"
#include "AssetRegistry/Animation/AnimationController.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/RenderTextureDescriptor.h"
#include "AssetRegistry/Texture/TextureDecode.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "Math/Math.h"
#include "RHI/Material.h"
#include "RHI/Renderer.h"
#include <glm/gtc/packing.hpp>
#include "Workspace/WorkspacePathEncoding.h"
#include <cstring>
#include <stdexcept>

using namespace Sailor;

namespace
{
	// assets.bin uses little-endian glTF floats. Never reinterpret packed
	// translation/rotation/scale as Transform, whose alignment is platform dependent.
	struct Reader
	{
		const uint8_t* bytes;
		size_t size;
		size_t offset;

		template<class T>
		T Read()
		{
			if (offset > size || size - offset < sizeof(T))
			{
				throw std::runtime_error("Truncated WebGPU asset.");
			}
			T value;
			std::memcpy(&value, bytes + offset, sizeof(T));
			offset += sizeof(T);
			return value;
		}

		void ReadPoses(size_t count, TVector<Math::Transform>& poses)
		{
			if (offset > size || count > (size - offset) / (10 * sizeof(float)))
			{
				throw std::runtime_error("Invalid animation size.");
			}
			poses.Resize(count);
			for (auto& pose : poses)
			{
				pose.m_position = glm::vec4(Read<glm::vec3>(), 1.0f);
				const auto rotation = Read<glm::vec4>();
				pose.SetRotation({ rotation.w, rotation.x, rotation.y, rotation.z });
				pose.m_scale = glm::vec4(Read<glm::vec3>(), 1.0f);
			}
		}
	};

	template<class T, class TAsset>
	ObjectPtr ReadController(FileId id, const YAML::Node& record, const Memory::ObjectAllocatorPtr& allocator)
	{
		auto result = TObjectPtr<T>::Make(allocator, id);
		TAsset asset;
		asset.Deserialize(record);
		TVector<std::string> errors;
		if (!result->Initialize(asset, errors))
		{
			throw std::runtime_error("Invalid animation graph " + id.ToString() + " " +
				(errors.IsEmpty() ? "" : errors[0]));
		}
		return result;
	}

	std::string ContentPath(std::string_view path)
	{
		if (path.starts_with("Content/"))
		{
			path.remove_prefix(8);
		}
		return std::string(path);
	}
}

void AssetRegistry::LoadPackage(const YAML::Node& package, const Memory::ObjectAllocatorPtr& allocator,
	const uint8_t* bytes, size_t byteCount)
{
	for (const auto& entry : package)
	{
		const auto id = entry.first.as<FileId>();
		const auto& record = entry.second;
		const auto type = record["type"].as<std::string>();
		Reader source{ bytes, byteCount, record["offset"].as<size_t>(0) };
		if (type == "model")
		{
			auto model = ModelPtr::Make(allocator, id);
			for (const auto& variant : record["variants"])
			{
				Model::WebVariant selection{ variant["source"].as<uint32_t>(), variant["mesh"].as<int32_t>(), {} };
				selection.bounds.m_min = variant["min"].as<glm::vec3>();
				selection.bounds.m_max = variant["max"].as<glm::vec3>();
				selection.lods = variant["lods"].as<uint32_t>();
				model->m_boundsAabb.Extend(selection.bounds);
				for (const auto& material : variant["overrides"])
				{
					selection.overrides.Add(material.as<FileId>());
				}
				model->m_webVariants.Add(std::move(selection));
			}
			auto& inverseBind = model->GetInverseBind();
			const auto count = record["bones"].as<uint32_t>(0);
			if (count > 65535)
			{
				throw std::runtime_error("Invalid skin size.");
			}
			inverseBind.Resize(count);
			for (auto& matrix : inverseBind)
			{
				matrix = source.Read<glm::mat4>();
			}
			model->Flush();
			auto* info = new ModelAssetInfo();
			m_loadedAssetInfo.Add(id, info);
			info->Deserialize(record["metadata"]);
			m_fileIds.Add(record["path"].as<std::string>(), id);
			m_packagedAssets.Add(id, model);
		}
		else if (type == "panorama")
		{
			const auto size = record["size"].as<int>();
			int width = 0;
			int height = 0;
			TVector<uint8_t> rgba;
			if (size <= 0 || source.offset > byteCount || static_cast<size_t>(size) > byteCount - source.offset ||
				!DecodeTextureBytes(bytes + source.offset, size, true, rgba, width, height) || width != height * 2)
			{
				throw std::runtime_error("Expected a 2:1 reflection panorama for " + id.ToString());
			}
			auto texture = TexturePtr::Make(allocator, id, UINT32_MAX, width, height);
			texture->SetDecodedData(std::move(rgba));
			m_packagedAssets.Add(id, texture);
		}
		else if (type == "target")
		{
			RenderTextureDescriptor descriptor;
			descriptor.Deserialize(record["descriptor"]);
			m_packagedAssets.Add(id, TexturePtr::Make(allocator, id, record["index"].as<uint32_t>(),
				descriptor.m_width, descriptor.m_height));
		}
		else if (type == "material")
		{
			m_packagedAssets.Add(id, MaterialPtr::Make(allocator, id));
		}
		else if (type == "clip")
		{
			auto clip = AnimationPtr::Make(allocator, id);
			clip->m_numBones = record["bones"].as<uint32_t>();
			clip->m_numFrames = record["frames"].as<uint32_t>();
			clip->m_duration = record["duration"].as<float>();
			if (!clip->m_numBones || clip->m_numBones > 65535 || !clip->m_numFrames ||
				clip->m_numFrames > byteCount / clip->m_numBones / 40 || !std::isfinite(clip->m_duration) ||
				clip->m_duration < 0.0f)
			{
				throw std::runtime_error("Invalid animation clip " + id.ToString());
			}
			clip->m_fps = clip->m_duration > 0 ? (clip->m_numFrames - 1) / clip->m_duration : 30.0f;
			clip->m_skeletonSignature = record["signature"].as<uint64_t>();
			clip->m_parentBoneIndices.Resize(clip->m_numBones);
			for (auto& parent : clip->m_parentBoneIndices)
			{
				parent = source.Read<int32_t>();
			}
			source.ReadPoses(clip->m_numBones, clip->m_restPose);
			source.ReadPoses(clip->m_numFrames * clip->m_numBones, clip->m_frames);
			clip->m_revision = 1;
			m_packagedAssets.Add(id, clip);
		}
		else if (type == "controller")
		{
			m_packagedAssets.Add(id, ReadController<AnimationController, AnimationControllerAsset>(id, record["data"], allocator));
		}
		else if (type == "set")
		{
			m_packagedAssets.Add(id, ReadController<AnimationSet, AnimationSetAsset>(id, record["data"], allocator));
		}
		else
		{
			throw std::runtime_error("Unknown WebGPU asset type " + type);
		}
	}
}

AssetRegistry::AssetRegistry() = default;

void AssetRegistry::UploadPanoramas()
{
	// Node validates scene deserialization without a device. Upload HDR data
	// only once the player owns a queue, before ReflectionsECS starts ticking.
	for (auto& asset : m_packagedAssets.GetValues())
	{
		auto texture = asset.DynamicCast<Texture>();
		if (!texture || !texture->HasCpuData())
		{
			continue;
		}
		const auto& bytes = texture->GetDecodedData();
		const auto* rgba = reinterpret_cast<const float*>(bytes.GetData());
		TVector<uint16_t> half;
		half.Resize(bytes.Num() / sizeof(float));
		for (size_t i = 0; i < half.Num(); ++i)
		{
			half[i] = glm::packHalf1x16(rgba[i]);
		}
		texture->m_rhiTexture = RHI::Renderer::GetDriver()->CreateTexture(half.GetData(), half.Num() * sizeof(uint16_t),
			{ texture->GetWidth(), texture->GetHeight(), 1 }, 1, RHI::ETextureType::Texture2D, RHI::EFormat::R16G16B16A16_SFLOAT);
		texture->SetDecodedData({});
	}
}

AssetRegistry::~AssetRegistry()
{
	for (auto* info : m_loadedAssetInfo.GetValues())
	{
		delete info;
	}
	for (auto& asset : m_packagedAssets.GetValues())
	{
		asset.ForcelyDestroyObject();
	}
}

ObjectPtr AssetRegistry::LoadAsset(IAssetInfoHandler*, const FileId& id, bool)
{
	const ObjectPtr* asset = nullptr;
	return m_packagedAssets.Find(id, asset) ? *asset : ObjectPtr{};
}

const FileId& AssetRegistry::GetOrLoadFile(std::string_view path)
{
	const FileId* id = nullptr;
	return m_fileIds.Find(ContentPath(path), id) ? *id : FileId::Invalid;
}

AssetInfoPtr AssetRegistry::GetAssetInfoPtr_Internal(FileId uid) const
{
	AssetInfoPtr const* info = nullptr;
	return m_loadedAssetInfo.Find(uid, info) ? *info : nullptr;
}

AssetInfoPtr AssetRegistry::GetAssetInfoPtr_Internal(std::string_view path) const
{
	const FileId* id = nullptr;
	return m_fileIds.Find(ContentPath(path), id) ? GetAssetInfoPtr_Internal(*id) : nullptr;
}

RHI::RHITexturePtr Texture::GetRHI() const { return m_rhiTexture; }

bool Texture::IsReady() const { return m_width > 0 && m_height > 0; }
bool Material::IsReady() const { return static_cast<bool>(GetFileId()); }
Tasks::ITaskPtr Material::OnHotReload() { return Object::OnHotReload(); }

const Model::WebVariant* Model::GetWebVariant(int32_t mesh, const TVector<FileId>& overrides) const
{
	const WebVariant* fallback = nullptr;
	for (const auto& variant : m_webVariants)
	{
		if (variant.mesh == mesh && variant.overrides == overrides)
		{
			return &variant;
		}
		if (variant.overrides.IsEmpty() && (variant.mesh == mesh || (variant.mesh == -1 && !fallback)))
		{
			fallback = &variant;
		}
	}
	return fallback;
}

bool ModelImporter::LoadModel_Immediate(FileId uid, ModelPtr& model)
{
	model = App::GetSubmodule<AssetRegistry>()->LoadAssetFromFile<Model>(uid);
	return model.IsValid();
}

bool AnimationImporter::LoadAnimation_Immediate(FileId uid, AnimationPtr& clip)
{
	clip = App::GetSubmodule<AssetRegistry>()->LoadAssetFromFile<Animation>(uid);
	return clip.IsValid();
}

// Browser metadata is read-only and has no filesystem handlers.
AssetInfo::AssetInfo() : m_metaLoadTime(0), m_assetImportTime(0), m_bWritable(false) {}
std::string AssetInfo::GetAssetInfoType() const { return GetTypeInfo().Name(); }
YAML::Node AssetInfo::Serialize() const { return SerializeReflectedAssetInfo(*this); }
void AssetInfo::Deserialize(const YAML::Node& node) { DeserializeReflectedAssetInfo(*this, node); }
void AssetInfo::CopyMetadata(const AssetInfo& source) { CopyReflectedAssetInfo(*this, source); }
bool AssetInfo::SaveMetaFile() { return false; }
IAssetInfoHandler* AssetInfo::GetHandler() { return nullptr; }

FileId AssetRegistry::RegisterPackagedResource(std::string_view path, const TexturePtr& texture)
{
	const auto key = ContentPath(path);
	if (const auto& registered = GetOrLoadFile(key))
	{
		return registered;
	}
	const FileId uid = texture ? texture->GetFileId() : FileId(key);
	AssetInfoPtr info = texture ? static_cast<AssetInfoPtr>(new TextureAssetInfo()) : new AssetInfo();
	info->m_virtualAssetFilepath = key;
	info->m_fileId = uid;
	m_fileIds.Add(key, uid);
	m_loadedAssetInfo.Add(uid, info);
	if (texture)
	{
		m_packagedAssets.Add(uid, texture);
	}
	return uid;
}

std::string AssetRegistry::GetCacheFolder()
{
	return "/Cache/";
}

bool AssetRegistry::ResolveContentFile(std::string_view path, AssetReadLocation& location) const
{
	const auto relative = Workspace::PathFromUtf8(ContentPath(path));
	if (relative.empty() || relative.is_absolute() || relative.lexically_normal() != relative || *relative.begin() == "..")
	{
		return false;
	}
	location.m_physicalPath = "/Content" / relative;
	location.m_virtualPath = path;
	return std::filesystem::is_regular_file(location.m_physicalPath);
}

bool AssetRegistry::ReadContentText(std::string_view path, std::string& text) const
{
	AssetReadLocation file;
	return ResolveContentFile(path, file) && FileSystem::ReadText(file.m_physicalPath, text);
}

TextureImporter::TextureImporter() : m_textureSamplersBindings(RHI::RHIShaderBindingSetPtr::Make()) {}

bool TextureImporter::LoadAsset(FileId uid, ObjectPtr& out, bool)
{
	out = App::GetSubmodule<AssetRegistry>()->LoadAssetFromFile<Texture>(uid);
	return out.IsValid();
}

Tasks::TaskPtr<TexturePtr> TextureImporter::LoadTexture(FileId uid, TexturePtr& out)
{
	out = App::GetSubmodule<AssetRegistry>()->LoadAssetFromFile<Texture>(uid);
	return Tasks::TaskPtr<TexturePtr>::Make(out);
}

bool TextureImporter::CaptureCpuDecodeRequest(const TextureAssetInfo& asset, CpuDecodeRequest& request)
{
	request.m_fileId = asset.GetFileId();
	request.m_filepath = asset.GetVirtualAssetFilepath();
	request.m_bGenerateMips = asset.ShouldGenerateMips();
	return bool(request.m_fileId);
}
