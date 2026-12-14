#include "AssetRegistry/Material/MaterialImporter.h"
#include "Memory/ObjectPtr.hpp"
#include "AssetRegistry/FileId.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "MaterialAssetInfo.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "Core/StringHash.h"
#include "Math/Math.h"
#include "Core/Utils.h"
#include "Engine/World.h"
#include "Memory/WeakPtr.hpp"
#include "Memory/ObjectAllocator.hpp"
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <cstring>
#include <iostream>

#include "RHI/Renderer.h"
#include "RHI/Material.h"
#include "RHI/VertexDescription.h"
#include "RHI/Shader.h"
#include "RHI/Fence.h"
#include "RHI/CommandList.h"

using namespace Sailor;

namespace
{
	TVector<std::string> ResolveForwardDefines(const MaterialAsset& material)
	{
		auto defines = material.GetShaderDefines();
		defines.RemoveFirst("DEPTH_ONLY"); // Selected by the camera depth pass.
		auto shader = App::GetSubmodule<ShaderCompiler>()->LoadShaderAsset(material.GetShader());
		const auto tag = material.GetRenderState().GetTag();
		const bool forward = tag == "Opaque"_h.GetHash() || tag == "Masked"_h.GetHash() || tag == "Transparent"_h.GetHash();
		if (forward && shader && shader->GetSupportedDefines().Contains("MOTIONS") && !defines.Contains("MOTIONS"))
			defines.Add("MOTIONS");
		return defines;
	}
}

MaterialPtr Material::CreateInstance(WorldPtr world, const MaterialPtr& material)
{
	auto allocator = world->GetAllocator();

	MaterialPtr newMaterial = MaterialPtr::Make(allocator, material->GetFileId());

	newMaterial->m_uniformsVec4 = material->m_uniformsVec4;
	newMaterial->m_uniformsFloat = material->m_uniformsFloat;
	newMaterial->m_renderState = material->GetRenderState();
	newMaterial->m_samplers = material->GetSamplers();
	newMaterial->m_shader = material->GetShader();
	newMaterial->m_renderMetadata = material->m_renderMetadata;
	newMaterial->m_bIsDirty = true;

	newMaterial->UpdateRHIResource();
	newMaterial->UpdateUniforms(world->GetCommandList());

	return newMaterial;
}

Tasks::ITaskPtr Material::OnHotReload()
{
	m_bIsDirty = true;
	// Invalidate completed probes before this dependency update enters Render.
	AdvanceContentRevision();

	const auto retained = App::GetSubmodule<MaterialImporter>()->GetLoadedMaterial(GetFileId());
	if (retained.GetRawPtr() != this)
	{
		return {};
	}
	auto updateRHI = Tasks::CreateTask("Update material RHI resource"_h, [this, retained]
		{
			AdvanceRenderMetadataRevision();
			UpdateRHIResource();
			ForcelyUpdateUniforms();
			// Consumers observing the scheduling revision must also see publication.
			AdvanceContentRevision();
		}, EThreadType::Render);

	return updateRHI;
}

RHI::RHIMaterialPtr Material::GetOrAddRHI(RHI::RHIVertexDescriptionPtr vertexDescription)
{
	SAILOR_PROFILE_FUNCTION();

	SAILOR_PROFILE_BLOCK("Achieve exclusive access to rhi"_h);
	// TODO: Resolve collisions of VertexAttributeBits
	const auto attributes = vertexDescription->GetVertexAttributeBits();
	RHI::RHIMaterialPtr& material = m_rhiMaterials.At_Lock(attributes);
	SAILOR_PROFILE_END_BLOCK("Achieve exclusive access to rhi"_h);

	if (!material)
	{
		SAILOR_PROFILE_SCOPE("Create RHI material for resource");

		if (!m_commonShaderBindings)
		{
			if ((material = RHI::Renderer::GetDriver()->CreateMaterial(vertexDescription, RHI::EPrimitiveTopology::TriangleList, m_renderState, m_shader)))
			{
				m_commonShaderBindings = material->GetBindings();
				m_commonShaderBindings->RecalculateCompatibility();
			}
			else
			{
				SAILOR_LOG_ERROR("Cannot create RHI material %s for vertex attribute identity %llu.",
					GetFileId().ToString().c_str(),
					static_cast<unsigned long long>(vertexDescription->GetVertexAttributeBits()));
				m_rhiMaterials.Unlock(attributes);
				return nullptr;
			}
		}
		else
		{
			material = RHI::Renderer::GetDriver()->CreateMaterial(vertexDescription, RHI::EPrimitiveTopology::TriangleList, m_renderState, m_shader, m_commonShaderBindings);
		}
	}

	auto result = material;
	m_rhiMaterials.Unlock(attributes);
	return result;
}

void Material::UpdateRHIResource()
{
	SAILOR_PROFILE_FUNCTION();

	//SAILOR_LOG("Update material RHI resource: %s", GetFileId().ToString().c_str());

	// All RHI materials are outdated now
	m_rhiMaterials.Clear();
	m_commonShaderBindings.Clear();

	// Create base material
	if (!GetOrAddRHI(RHI::Renderer::GetDriver()->GetOrAddVertexDescription<RHI::VertexP3N3T3B3UV2C4I4W4>()))
	{
		m_bIsDirty = true;
		SAILOR_LOG_ERROR("Cannot update RHI resource for material %s.", GetFileId().ToString().c_str());
		return;
	}

	{
		SAILOR_PROFILE_SCOPE("Update samplers");
		for (auto& sampler : m_samplers)
		{
			// The sampler could be bound directly to 'sampler2D' by its name
			if (m_commonShaderBindings->HasBinding(sampler.m_first))
			{
				RHI::Renderer::GetDriver()->UpdateShaderBinding(m_commonShaderBindings, sampler.m_first, sampler.m_second->GetRHI());
			}

			// Also the sampler could be bound by texture array, by its name
			if (m_commonShaderBindings->HasParameter("material"_h, sampler.m_first))
			{
				m_commonShaderBindings->GetOrAddShaderBinding("material"_h);
			}
		}
	}

	{
		SAILOR_PROFILE_SCOPE("Update shader bindings");
		// Create all bindings first
		// TODO: Remove boilerplate
		for (auto& uniform : m_uniformsVec4)
		{
			if (m_commonShaderBindings->HasParameter(uniform.m_first))
			{
				StringHash outBinding;
				StringHash outVariable;

				RHI::RHIShaderBindingSet::ParseParameter(uniform.m_first, outBinding, outVariable);
				m_commonShaderBindings->GetOrAddShaderBinding(outBinding);
			}
		}

		for (auto& uniform : m_uniformsFloat)
		{
			if (m_commonShaderBindings->HasParameter(uniform.m_first))
			{
				StringHash outBinding;
				StringHash outVariable;

				RHI::RHIShaderBindingSet::ParseParameter(uniform.m_first, outBinding, outVariable);
				m_commonShaderBindings->GetOrAddShaderBinding(outBinding);
			}
		}
	}

	m_commonShaderBindings->RecalculateCompatibility();
	m_bIsDirty = false;
	m_bIsInitialized.store(true, std::memory_order_release);
}

void Material::UpdateRHIResourceAndUniforms()
{
	UpdateRHIResource();
	ForcelyUpdateUniforms();
}

void Material::SynchronizeUniformValues(const Material& source)
{
	const float previousAlpha = m_renderMetadata.m_baseColorFactor.a;
	const float previousCutoff = m_renderMetadata.m_alphaCutoff;
	m_uniformsVec4 = source.m_uniformsVec4;
	m_uniformsFloat = source.m_uniformsFloat;
	m_renderMetadata.m_baseColorFactor = source.m_renderMetadata.m_baseColorFactor;
	m_renderMetadata.m_alphaCutoff = source.m_renderMetadata.m_alphaCutoff;
	if (previousAlpha != m_renderMetadata.m_baseColorFactor.a || previousCutoff != m_renderMetadata.m_alphaCutoff)
		AdvanceRenderMetadataRevision();
	m_bIsDirty = true;
	AdvanceContentRevision();
	ForcelyUpdateUniforms();
}

void Material::UpdateUniforms(RHI::RHICommandListPtr cmdList)
{
	if (!m_commonShaderBindings)
	{
		return;
	}

	TMap<StringHash, TVector<uint8_t>> bindingData;

	auto writeParameter = [this, &bindingData](
		StringHash bindingName,
		StringHash variableName,
		const void* value,
		size_t valueSize)
		{
			if (!m_commonShaderBindings->HasParameter(bindingName, variableName))
			{
				return;
			}

			RHI::RHIShaderBindingPtr& binding =
				m_commonShaderBindings->GetOrAddShaderBinding(bindingName);
			RHI::ShaderLayoutBindingMember memberLayout;
			if (!binding->FindVariableInUniformBuffer(
				variableName,
				memberLayout))
			{
				return;
			}

			const size_t bindingSize = (std::max)(
				static_cast<size_t>(binding->GetLayout().m_size),
				static_cast<size_t>(binding->GetLayout().m_paddedSize));
			if (bindingSize == 0 ||
				value == nullptr ||
				valueSize > memberLayout.m_size ||
				memberLayout.m_absoluteOffset > bindingSize ||
				valueSize > bindingSize - memberLayout.m_absoluteOffset)
			{
				ensure(false,
					"Cannot pack material parameter %s.%s",
					bindingName.ToString().c_str(), variableName.ToString().c_str());
				return;
			}

			TVector<uint8_t>& data = bindingData[bindingName];
			if (data.IsEmpty())
			{
				// Value-initialize the complete reflected block. Optional material
				// fields which are absent from the asset must remain deterministic
				// zeros instead of retaining data from a recycled SSBO allocation.
				data.Resize(bindingSize);
			}

			std::memcpy(
				data.GetData() + memberLayout.m_absoluteOffset,
				value,
				valueSize);
		};

	for (auto& uniform : m_uniformsVec4)
	{
		StringHash bindingName, variableName;
		RHI::RHIShaderBindingSet::ParseParameter(uniform.m_first, bindingName, variableName);
		const glm::vec4 value = uniform.m_second;
		writeParameter(bindingName, variableName, &value, sizeof(value));
	}

	for (auto& uniform : m_uniformsFloat)
	{
		StringHash bindingName, variableName;
		RHI::RHIShaderBindingSet::ParseParameter(uniform.m_first, bindingName, variableName);
		const float value = uniform.m_second;
		writeParameter(bindingName, variableName, &value, sizeof(value));
	}

	for (auto& sampler : m_samplers)
	{
		const uint32_t value = static_cast<uint32_t>(
			App::GetSubmodule<TextureImporter>()->GetTextureIndex(
				sampler.m_second->GetFileId()));
		writeParameter("material"_h, sampler.m_first, &value, sizeof(value));
	}

	for (const auto& data : bindingData)
	{
		RHI::RHIShaderBindingPtr& binding =
			m_commonShaderBindings->GetOrAddShaderBinding(data.m_first);
		RHI::Renderer::GetDriverCommands()->UpdateShaderBinding(
			cmdList,
			binding,
			data.m_second->GetData(),
			data.m_second->Num());
	}
}

void Material::ForcelyUpdateUniforms()
{
	if (!m_commonShaderBindings)
	{
		return;
	}
	auto nextBindings = RHI::Renderer::GetDriver()->CloneMaterialShaderBindings(
		m_commonShaderBindings);
	if (!nextBindings)
	{
		m_bIsDirty = true;
		return;
	}
	m_commonShaderBindings = std::move(nextBindings);
	m_bGpuInitializationFailed.store(false, std::memory_order_release);

	RHI::RHICommandListPtr cmdList;
	{
		SAILOR_PROFILE_SCOPE("Create command list");

		cmdList = RHI::Renderer::GetDriver()->CreateCommandList(false, RHI::ECommandListQueue::Transfer);
		RHI::Renderer::GetDriver()->SetDebugName(cmdList, "Forcely Update Uniforms"_h);
		RHI::Renderer::GetDriverCommands()->BeginCommandList(cmdList, true);
		UpdateUniforms(cmdList);
		RHI::Renderer::GetDriverCommands()->EndCommandList(cmdList);
	}

	// Create fences to track the state of material update
	RHI::RHIFencePtr fence = RHI::RHIFencePtr::Make();
	RHI::Renderer::GetDriver()->SetDebugName(fence, "Forcely update uniforms"_h);

	RHI::Renderer::GetDriver()->TrackDelayedInitialization(m_commonShaderBindings.GetRawPtr(), fence);
	m_rhiMaterials.LockAll();
	for (const auto& entry : m_rhiMaterials)
	{
		auto material = entry.m_second;
		if (material)
		{
			material->StageBindings(m_commonShaderBindings);
			fence->AddObservable(material);
		}
	}
	m_rhiMaterials.UnlockAll();

	// Submit cmd lists
	SAILOR_ENQUEUE_TASK_RENDER_THREAD("Update shader bindings set rhi"_h,
		([cmdList, fence]()
			{
				RHI::Renderer::GetDriver()->SubmitCommandList(cmdList, fence);
			}));
}

MaterialImporter::MaterialImporter(MaterialAssetInfoHandler* infoHandler)
{
	SAILOR_PROFILE_FUNCTION();
	m_allocator = ObjectAllocatorPtr::Make(EAllocationPolicy::SharedMemory_MultiThreaded);
	m_source = TUniquePtr<Source>::Make(*this, *infoHandler);
}

MaterialImporter::~MaterialImporter()
{
	m_source->Unsubscribe();
	for (auto& instance : m_source->m_loadedMaterials)
	{
		instance.m_second.DestroyObject(m_allocator);
	}
}

void MaterialImporter::OnImportAsset(AssetInfoPtr assetInfo)
{
}

void MaterialImporter::OnUpdateAssetInfo(AssetInfoPtr assetInfo, bool bWasExpired)
{
	SAILOR_PROFILE_FUNCTION();
	if (!bWasExpired)
	{
		return;
	}

	const auto uid = assetInfo->GetFileId();
	auto material = GetLoadedMaterial(uid);
	if (!material)
	{
		return;
	}
	auto* registry = App::GetSubmodule<AssetRegistry>();
	const auto token = registry->BeginAssetProcessing(assetInfo);
	if (!token)
	{
		return;
	}
	auto asset = LoadMaterialAsset(uid);
	if (!asset)
	{
		registry->CompleteAssetProcessing(token, false);
		return;
	}

	auto& promise = m_source->m_promises.At_Lock(uid, nullptr);
	promise = CreateMaterialTask(material, asset, true, promise);
	auto task = promise;
	m_source->m_promises.Unlock(uid);
	auto acknowledge = Tasks::CreateTask<bool>("Acknowledge material reload"_h, [registry, token, task]()
		{
			const bool succeeded = task->GetResult().IsValid();
			registry->CompleteAssetProcessing(token, succeeded);
			return succeeded;
		});
	acknowledge->Join(task);
	registry->TrackScanProcessingTask(acknowledge);
	task->Run();
	acknowledge->Run();
}

bool MaterialImporter::IsMaterialLoaded(FileId uid) const
{
	return m_source->m_loadedMaterials.ContainsKey(uid);
}

const FileId& MaterialImporter::CreateMaterialAsset(const std::string& assetFilepath, MaterialAsset::Data data)
{
	if (auto shader = App::GetSubmodule<ShaderCompiler>()->LoadShaderAsset(data.m_shader))
	{
		for (const auto& entry : shader->GetDefaultUniformsVec4())
		{
			if (!data.m_uniformsVec4.ContainsKey(entry.m_first))
				data.m_uniformsVec4.Add(entry.m_first, *entry.m_second);
		}
		for (const auto& entry : shader->GetDefaultUniformsFloat())
		{
			if (!data.m_uniformsFloat.ContainsKey(entry.m_first))
				data.m_uniformsFloat.Add(entry.m_first, *entry.m_second);
		}
	}

	MaterialAsset asset;
	asset.m_pData = TUniquePtr<MaterialAsset::Data>::Make(std::move(data));

	YAML::Node newMaterial = asset.Serialize();

	std::ofstream assetFile(Workspace::PathFromUtf8(assetFilepath));

	assetFile << newMaterial;
	assetFile.close();

	return App::GetSubmodule<AssetRegistry>()->GetOrLoadFile(assetFilepath);
}

MaterialPtr MaterialImporter::GetLoadedMaterial(FileId uid)
{
	MaterialPtr material;
	m_source->m_loadedMaterials.TryGet(uid, material);
	return material;
}

Tasks::TaskPtr<MaterialPtr> MaterialImporter::GetLoadPromise(FileId uid)
{
	Tasks::TaskPtr<MaterialPtr> promise;
	m_source->m_promises.TryGet(uid, promise);
	return promise;
}

Tasks::TaskPtr<MaterialPtr> MaterialImporter::CreateMaterialTask(
	MaterialPtr material, TSharedPtr<MaterialAsset> asset, bool bHotReload,
	const Tasks::ITaskPtr& previous, bool bTransient)
{
	ShaderSetPtr shader;
	auto loadShader = App::GetSubmodule<ShaderCompiler>()->LoadShader(
		asset->GetShader(), shader, ResolveForwardDefines(*asset));
	auto samplers = LoadSamplers(*asset, bTransient);
	const std::string filename = bTransient ? "Transient material preview" :
		App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(material->GetFileId())->GetAssetFilepath();

	auto publish = Tasks::CreateTask<MaterialPtr>("Publish material"_h,
		[material, asset, loadShader, samplers, filename, bHotReload, bTransient]() mutable
		{
			auto shader = loadShader ? loadShader->GetResult() : ShaderSetPtr{};
			if (!shader || !shader->IsReady())
			{
				SAILOR_LOG_ERROR("Cannot load material '%s': shader loading failed.", filename.c_str());
				return MaterialPtr{};
			}

			Material prepared(material->GetFileId());
			prepared.m_shader = shader;
			prepared.ApplyProperties(*asset);
			for (const auto& sampler : samplers)
			{
				auto texture = sampler.m_second ? sampler.m_second->GetResult() : TexturePtr{};
				if (!texture || !texture->GetRHI())
				{
					SAILOR_LOG_ERROR("Cannot load material '%s': texture '%s' failed.",
						filename.c_str(), sampler.m_first.c_str());
					return MaterialPtr{};
				}
				prepared.m_samplers.Insert(StringHash::Runtime(sampler.m_first), texture);
			}
			prepared.UpdateRHIResourceAndUniforms();
			if (prepared.IsDirty() || !prepared.m_commonShaderBindings)
			{
				SAILOR_LOG_ERROR("Cannot create material '%s'.", filename.c_str());
				return MaterialPtr{};
			}
			for (const auto& entry : prepared.m_rhiMaterials)
			{
				RHI::Renderer::GetDriver()->SetDebugName(entry.m_second, filename);
			}

			// Keep the last-good values and dependencies until the replacement is built.
			for (auto& source : material->m_reloadSources)
			{
				source->RemoveHotReloadDependentObject(material);
			}
			material->m_reloadSources.Clear();
			material->m_shader = std::move(prepared.m_shader);
			material->m_renderState = prepared.m_renderState;
			material->m_samplers = std::move(prepared.m_samplers);
			material->m_uniformsVec4 = std::move(prepared.m_uniformsVec4);
			material->m_uniformsFloat = std::move(prepared.m_uniformsFloat);
			material->m_commonShaderBindings = std::move(prepared.m_commonShaderBindings);
			material->m_bGpuInitializationFailed.store(false, std::memory_order_release);
			material->m_rhiMaterials = std::move(prepared.m_rhiMaterials);
			material->m_bIsDirty = false;
			material->AdvanceContentRevision();
			material->AdvanceRenderMetadataRevision();

			if (!bTransient)
			{
				material->m_reloadSources.Add(material->m_shader);
				for (const auto& sampler : material->m_samplers)
				{
					material->m_reloadSources.AddUnique(sampler.m_second);
				}
				for (auto& source : material->m_reloadSources)
				{
					source->AddHotReloadDependentObject(material);
				}
				// Named sampler2D bindings retain an image instead of looking up a global slot.
				for (const auto& sampler : material->m_samplers)
				{
					if (sampler.m_second->IsStreamed() && material->m_commonShaderBindings->HasBinding(sampler.m_first))
					{
						TexturePtr pinned;
						App::GetSubmodule<TextureImporter>()->LoadTexture(sampler.m_second->GetFileId(), pinned);
					}
				}
			}
			if (bHotReload)
			{
				material->TraceHotReloadDependents(nullptr);
			}
			material->m_bIsInitialized.store(true, std::memory_order_release);
			return material;
		}, EThreadType::Render);
	publish->Join(loadShader);
	for (const auto& sampler : samplers)
	{
		publish->Join(sampler.m_second);
	}
	publish->Join(previous);
	return publish;
}

Tasks::TaskPtr<MaterialPtr> MaterialImporter::CreateTransientMaterial(TSharedPtr<MaterialAsset> asset,
	const Memory::ObjectAllocatorPtr& allocator, MaterialPtr& outMaterial)
{
	if (!asset || !allocator)
	{
		return {};
	}
	outMaterial = MaterialPtr::Make(allocator, FileId{});
	auto task = CreateMaterialTask(outMaterial, std::move(asset), false, {}, true);
	task->Run();
	return task;
}

Tasks::TaskPtr<MaterialPtr> MaterialImporter::LoadMaterial(FileId uid, MaterialPtr& outMaterial)
{
	SAILOR_PROFILE_FUNCTION();
	auto& promise = m_source->m_promises.At_Lock(uid, nullptr);
	auto& material = m_source->m_loadedMaterials.At_Lock(uid, MaterialPtr{});
	if (promise && !promise->IsFinished())
	{
		outMaterial = material;
		auto task = promise;
		m_source->m_loadedMaterials.Unlock(uid);
		m_source->m_promises.Unlock(uid);
		return task;
	}
	if (material && material->m_bIsInitialized.load(std::memory_order_acquire) &&
		!material->m_bGpuInitializationFailed.load(std::memory_order_acquire))
	{
		outMaterial = material;
		auto task = Tasks::TaskPtr<MaterialPtr>::Make(material);
		m_source->m_loadedMaterials.Unlock(uid);
		m_source->m_promises.Unlock(uid);
		return task;
	}

	auto asset = LoadMaterialAsset(uid);
	if (!asset)
	{
		outMaterial = nullptr;
		m_source->m_loadedMaterials.Unlock(uid);
		m_source->m_promises.Unlock(uid);
		return {};
	}
	if (!material)
	{
		material = MaterialPtr::Make(m_allocator, uid);
	}
	promise = CreateMaterialTask(material, asset, false, promise);
	outMaterial = material;
	auto task = promise;
	m_source->m_loadedMaterials.Unlock(uid);
	m_source->m_promises.Unlock(uid);
	task->Run();
	return task;
}

void MaterialImporter::CollectGarbage()
{
	m_source->m_promises.LockAll();
	auto ids = m_source->m_promises.GetKeys();
	m_source->m_promises.UnlockAll();

	for (const auto& id : ids)
	{
		auto promise = m_source->m_promises.At_Lock(id);
		if (!promise || promise->IsFinished())
		{
			m_source->m_promises.ForcelyRemove(id);
		}
		m_source->m_promises.Unlock(id);
	}

	CollectPendingUnloads();
}

bool MaterialImporter::TryUnloadAsset(FileId uid, bool bForce)
{
	MaterialPtr retired;
	const bool bUnloaded = TryUnloadCachedAsset(uid, bForce, m_source->m_promises, m_source->m_loadedMaterials,
		[](MaterialPtr& material)
		{
			if (material.GetNumRetainedReferences() != 1 + material->m_reloadSources.Num())
			{
				return false;
			}
			for (auto& source : material->m_reloadSources)
			{
				source->RemoveHotReloadDependentObject(material);
			}
			return true;
		}, retired);
	if (retired)
	{
		for (const auto& sampler : retired->GetSamplers())
		{
			App::GetSubmodule<TextureImporter>()->UnloadAsset(sampler.m_second->GetFileId());
		}
	}
	return bUnloaded;
}
