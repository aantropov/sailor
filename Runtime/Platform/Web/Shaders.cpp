#include "Platform/Web/Assets.h"
#include "GraphicsDriver/WebGPU/WebGPUGraphicsDriver.h"
#include "RHI/Renderer.h"
#include <algorithm>
#include <stdexcept>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::GraphicsDriver::WebGPU;
using Json = nlohmann::json;

namespace
{
	EShaderBindingType BindingType(std::string_view kind)
	{
		if (kind == "texture")
		{
			return EShaderBindingType::CombinedImageSampler;
		}
		if (kind == "storageImage")
		{
			return EShaderBindingType::StorageImage;
		}
		if (kind == "sampler")
		{
			return EShaderBindingType::Sampler;
		}
		if (kind == "storage")
		{
			return EShaderBindingType::StorageBuffer;
		}
		if (kind == "uniform")
		{
			return EShaderBindingType::UniformBuffer;
		}
		throw std::runtime_error("Unknown cooked WebGPU binding type.");
	}

	ShaderStageLayout Reflect(const Json& stage, EShaderStage kind)
	{
		ShaderStageLayout result;
		result.m_stage = kind;
		for (const auto& location : stage.at("interfaceSlots"))
		{
			const uint32_t slot = location.get<uint32_t>();
			if (kind == EShaderStage::Vertex)
			{
				result.m_vertexAttributeBindings.Insert(slot);
			}
			else if (kind == EShaderStage::Fragment && slot < 32)
			{
				result.m_fragmentOutputMask |= 1u << slot;
			}
		}
		for (const auto& item : stage.at("bindings"))
		{
			ShaderLayoutBinding binding;
			const auto group = item.at("group").get<uint32_t>();
			binding.m_set = item.value("sourceGroup", group);
			binding.m_binding = item.at("slot").get<uint8_t>();
			binding.m_type = BindingType(item.at("kind").get_ref<const std::string&>());
			std::string_view name = item.at("name").get_ref<const std::string&>();
			for (const auto prefix : { std::string_view("sailor_"), std::string_view("sailorSampler_") })
			{
				if (name.starts_with(prefix))
				{
					name.remove_prefix(prefix.size());
					break;
				}
			}
			binding.m_name = StringHash::Runtime(name);
			const auto dimension = item.value("dimension", 1);
			binding.m_textureType = dimension == 3 ? ETextureType::Cubemap :
				dimension == 2 ? ETextureType::Texture3D : ETextureType::Texture2D;
			binding.m_size = item.value("stride", 0u);
			if (item.contains("fields"))
			{
				for (const auto& field : item.at("fields"))
				{
					ShaderLayoutBindingMember member;
					member.m_name = StringHash::Runtime(field.at("name").get_ref<const std::string&>());
					member.m_absoluteOffset = field.at("offset").get<uint32_t>();
					member.m_size = field.at("width").get<uint32_t>() * 4u;
					member.m_type = field.at("integer").get<bool>() ? EShaderBindingMemberType::Int : EShaderBindingMemberType::Float;
					binding.m_size = (std::max)(binding.m_size, member.m_absoluteOffset + member.m_size);
					binding.m_members.Add(member);
				}
			}
			binding.m_paddedSize = (binding.m_size + 15u) & ~15u;
			if (group >= result.m_bindings.Num())
			{
				result.m_bindings.Resize(group + 1);
			}
			result.m_bindings[group].Add(std::move(binding));
		}
		result.m_bValid = true;
		return result;
	}
}

ShaderCompiler::ShaderCompiler(ShaderAssetInfoHandler*) : m_source(TUniquePtr<Source>::Make()) {}
ShaderCompiler::~ShaderCompiler() = default;

void ShaderCompiler::Source::LoadAssets(const YAML::Node& shaders)
{
	auto& registry = AssetRegistry::Source::Get();
	for (const auto& entry : shaders)
	{
		auto asset = TSharedPtr<ShaderAsset>::Make();
		asset->Deserialize(entry.second);
		m_assets.Add(registry.RegisterShader(entry.first.Scalar()), std::move(asset));
	}
}

void ShaderCompiler::Source::LoadPackage(const Json& programs, const Memory::ObjectAllocatorPtr& allocator)
{
	auto& driver = *static_cast<WebGPUGraphicsDriver*>(Renderer::GetDriver().GetRawPtr());
	auto* registry = App::GetSubmodule<AssetRegistry>();
	for (const auto& [key, program] : programs.items())
	{
		const auto& path = program.at("asset").get_ref<const std::string&>();
		const auto uid = registry->GetOrLoadFile(path);
		if (!m_assets.ContainsKey(uid))
		{
			throw std::runtime_error("Missing shader metadata for " + path);
		}
		const auto id = StringHash::Runtime(key);
		const auto& name = program.at("name").get_ref<const std::string&>();
		const auto load = [&](const char* code, EShaderStage kind)
		{
			const auto& stage = program.at(code);
			return driver.LoadShaderModule(name, stage.at("code").get_ref<const std::string&>(), Reflect(stage, kind));
		};
		TVector<std::string> defines;
		for (const auto& item : program.at("defines"))
		{
			defines.Add(item.get<std::string>());
		}
		auto shader = ShaderSetPtr::Make(allocator, uid, defines);
		if (program.contains("comp"))
		{
			shader->m_rhiComputeShader = load("comp", EShaderStage::Compute);
		}
		else
		{
			shader->m_rhiVertexShader = load("vert", EShaderStage::Vertex);
			shader->m_rhiFragmentShader = load("frag", EShaderStage::Fragment);
		}
		shader->m_ready = true;
		m_programs[id] = shader;
		m_variants[uid].Add(shader);
		if (program.contains("depth"))
		{
			// Preserve vertex displacement and alpha discard in the depth-only permutation.
			defines.Add("DEPTH_ONLY");
			auto depth = ShaderSetPtr::Make(allocator, uid, defines);
			depth->m_rhiVertexShader = shader->m_rhiVertexShader;
			depth->m_rhiFragmentShader = load("depth", EShaderStage::Fragment);
			depth->m_ready = true;
			m_variants[uid].Add(depth);
		}
		if (id == "filter"_h || id == "resolveDepth"_h || id == "resolveMsaa"_h || id == "clearTile"_h || id == "equirect"_h)
		{
			driver.SetBuiltin(id, shader);
		}
	}
}

ShaderSetPtr ShaderCompiler::Source::GetProgram(StringHash id) const
{
	const ShaderSetPtr* program = nullptr;
	if (!m_programs.Find(id, program))
	{
		throw std::runtime_error("Missing WebGPU program " + id.ToString());
	}
	return *program;
}

TSharedPtr<ShaderAsset> ShaderCompiler::LoadShaderAsset(const FileId& uid)
{
	const TSharedPtr<ShaderAsset>* asset = nullptr;
	return m_source->m_assets.Find(uid, asset) ? *asset : TSharedPtr<ShaderAsset>{};
}

Tasks::TaskPtr<ShaderSetPtr> ShaderCompiler::LoadShader(FileId uid, ShaderSetPtr& outShader, const TVector<std::string>& defines)
{
	outShader = nullptr;
	const auto asset = LoadShaderAsset(uid);
	if (!asset)
	{
		return {};
	}
	{
		const auto& supported = asset->GetSupportedDefines();
		TVector<std::string> requested;
		for (const auto& keyword : defines)
		{
			if (supported.Contains(keyword) || keyword == "DEPTH_ONLY")
			{
				requested.AddUnique(keyword);
			}
		}
		for (const auto& variant : m_source->m_variants[uid])
		{
			const auto& keywords = variant->GetDefines();
			if (keywords.Num() == requested.Num() && std::all_of(keywords.begin(), keywords.end(),
				[&](const auto& keyword) { return requested.Contains(keyword); }))
			{
				outShader = variant;
				return Tasks::TaskPtr<ShaderSetPtr>::Make(variant);
			}
		}
	}
	std::string message = "Missing cooked permutation " + uid.ToString();
	for (const auto& keyword : defines)
	{
		message += " " + keyword;
	}
	throw std::runtime_error(message);
}
