#include "DepthPrepassNode.h"
#include "ECS/CameraECS.h"
#if defined(SAILOR_IOS)
#include "Platform/iOS/PlayerProfile.h"
#endif
#include "RHI/RenderQueue.h"
#include "Core/StringHash.h"
#include "RHI/SceneView.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#include "RHI/Texture.h"
#include "RHI/RenderTarget.h"
#include "RHI/Surface.h"
#include "RHI/Types.h"
#include "RHI/PackedDrawCommands.hpp"
#include "RHI/MaterialPreparationCache.h"
#include "RHI/VertexDescription.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/AssetRegistry.h"

#include <limits>

using namespace Sailor;
using namespace Sailor::RHI;

namespace
{
	struct DepthMaterialData
	{
		uint32_t m_materialInstance = 0;
		uint32_t m_alphaCutoffBits = 0;
	};

	DepthMaterialData GetDepthMaterialData(const RenderState& sourceState, uint32_t materialInstance,
		uint32_t baseColorSampler, float baseColorAlpha, float alphaCutoff)
	{
		DepthMaterialData data;
		if (sourceState.IsRequiredCustomDepthShader())
		{
			data.m_materialInstance = materialInstance;
		}
		else if (sourceState.GetTag() == RenderQueue::Masked)
		{
			data.m_materialInstance = baseColorSampler;
			const float effectiveAlphaCutoff = baseColorAlpha > 0.000001f ? alphaCutoff / baseColorAlpha : 2.0f;
			data.m_alphaCutoffBits = glm::floatBitsToUint(effectiveAlphaCutoff);
		}
		return data;
	}

	DepthPrepassNode::PerInstanceData MakeInstanceData(
		const glm::mat4& model, const RHIMesh& mesh, uint32_t skeletonOffset, const DepthMaterialData& material)
	{
		DepthPrepassNode::PerInstanceData data;
		data.model = model;
		data.sphereBounds = mesh.m_bounds.ToSphere().GetVec4();
		data.skeletonOffset = skeletonOffset;
		data.materialInstance = material.m_materialInstance;
		data.padding = material.m_alphaCutoffBits;
		return data;
	}

	DepthPrepassNode::CustomPerInstanceData MakeCustomInstanceData(
		const DepthPrepassNode::PerInstanceData& source, const RHIMesh& mesh)
	{
		DepthPrepassNode::CustomPerInstanceData data;
		data.model = source.model;
		data.sphereBounds = source.sphereBounds;
		data.materialInstance = source.materialInstance;
		data.skeletonOffset = source.skeletonOffset;
		data.bakedVolumeScale = vec4(mesh.m_bakedVolumeScale, 1.0f);
		return data;
	}
}

RHI::RHIMaterialPtr DepthPrepassNode::GetOrAddDepthMaterial(
	const RHI::RHIMaterialPtr& source,
	RHI::RHIVertexDescriptionPtr vertexDescription,
	bool bSkinned)
{
	const auto& state = source->GetRenderState();
	if (state.IsRequiredCustomDepthShader())
	{
		return source;
	}
	const bool bMasked = state.GetTag() == RenderQueue::Masked;
	const auto cullMode = state.GetCullMode();
	auto& materials = bMasked ?
		(bSkinned ? m_skinnedMaskedDepthOnlyMaterials : m_maskedDepthOnlyMaterials) :
		(bSkinned ? m_skinnedDepthOnlyMaterials : m_depthOnlyMaterials);
	const DepthMaterialKey key{ vertexDescription->GetVertexAttributeBits(), cullMode };
	auto& material = materials[key];

	if (!material)
	{
		auto shaderFileId = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/DepthOnly.shader");
		ShaderSetPtr pShader;
		TVector<std::string> defines;
		if (bSkinned)
		{
			defines.Add("SKINNING");
		}
		if (bMasked)
		{
			defines.Add("MASKED");
		}

		App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderFileId->GetFileId(), pShader, defines);
		if (pShader && pShader->IsReady())
		{
			RenderState renderState = RHI::RenderState(true, true, 0.0f, false, cullMode, EBlendMode::None, EFillMode::Fill, "DepthOnly"_h.GetHash(), true);
			material = RHI::Renderer::GetDriver()->CreateMaterial(vertexDescription, RHI::EPrimitiveTopology::TriangleList, renderState, pShader);
		}
	}

	return material;
}

bool DepthPrepassNode::SelectCustomDepthPipeline(RHIBatch& batch, uint64_t frame)
{
	const auto& sourceShader = batch.m_material->GetSourceShader();
	if (!sourceShader)
	{
		return true;
	}

	auto& entry = m_customDepthPipelines[batch.m_material];
	entry.m_lastUsedFrame = frame;
	if (!entry.m_pipeline || entry.m_sourceVersion != batch.m_materialVersion)
	{
		auto compiler = App::GetSubmodule<ShaderCompiler>();
		const auto asset = compiler->LoadShaderAsset(sourceShader->GetFileId());
		if (asset && asset->GetSupportedDefines().Contains("DEPTH_ONLY"))
		{
			auto defines = sourceShader->GetDefines();
			if (!defines.Contains("DEPTH_ONLY"))
			{
				defines.Add("DEPTH_ONLY");
			}
			ShaderSetPtr shader;
			compiler->LoadShader(sourceShader->GetFileId(), shader, defines);
			if (!shader || !shader->IsReady())
			{
				return false;
			}
			entry.m_pipeline = RHI::Renderer::GetDriver()->CreateMaterial(
				batch.m_material->GetVertexDescription(), batch.m_material->GetTopology(),
				batch.m_material->GetRenderState(), shader, batch.GetMaterialBindings());
			if (!entry.m_pipeline)
			{
				return false;
			}
		}
		else
		{
			entry.m_pipeline = batch.m_material;
		}
		entry.m_sourceVersion = batch.m_materialVersion;
	}
	// The source version owns the material SSBO and its instance index for this submission.
	batch.m_material = entry.m_pipeline;
	return true;
}

void DepthPrepassNode::EvictCustomDepthPipelines(uint64_t frame)
{
	TVector<RHIMaterialPtr> expired;
	for (const auto& entry : m_customDepthPipelines)
	{
		if (frame > entry.Second()->m_lastUsedFrame && frame - entry.Second()->m_lastUsedFrame > 5u)
		{
			expired.Add(entry.First());
		}
	}
	for (const auto& material : expired)
	{
		m_customDepthPipelines.Remove(material);
	}
}

RHI::ESortingOrder DepthPrepassNode::GetSortingOrder() const
{
	const std::string& sortOrder = GetString("Sorting"_h);

	if (!sortOrder.empty())
	{
		return magic_enum::enum_cast<RHI::ESortingOrder>(sortOrder).value_or(RHI::ESortingOrder::FrontToBack);
	}

	return RHI::ESortingOrder::FrontToBack;
}

Tasks::TaskPtr<void, void> DepthPrepassNode::Prepare(RHI::RHIFrameGraphPtr frameGraph, RHI::RHISceneViewSnapshot& sceneView)
{
	SAILOR_PROFILE_FUNCTION();

	const size_t QueueTagHash = HashString(GetString("Tag"_h));
	std::string_view virtualizeInstancePayloadsSetting;
	const bool bVirtualizeInstancePayloads =
		!TryGetString("VirtualizeInstancePayloads"_h, virtualizeInstancePayloadsSetting) ||
		virtualizeInstancePayloadsSetting != "false";

	auto res = Tasks::CreateTask("Prepare DepthPrepassNode"_h,
		[=, this, holdRhiResources = frameGraph, &syncSharedResources = m_syncSharedResources, &sceneViewSnapshot = sceneView]() mutable {
			if (!sceneViewSnapshot.m_submissionContext)
			{
				return;
			}
			RHIMaterialPreparationCache preparedMaterials(sceneViewSnapshot.m_submissionContext->GetSubmissionId());

			auto submissionResources = sceneViewSnapshot.m_submissionContext->GetOrAddFrameGraphResources<SubmissionResources>(
				this,
				sceneViewSnapshot.m_cameraIndex,
				0u);
			auto& packet = submissionResources->m_packet;
			auto& customPacket = submissionResources->m_customPacket;

			const uint32_t cacheOptions = bVirtualizeInstancePayloads ? 1u : 0u;
			auto* textureImporter = App::GetSubmodule<TextureImporter>();
			const auto textures = textureImporter ? textureImporter->GetTextureSamplersBindingSet() : RHIShaderBindingSetPtr{};
			const uint64_t textureRevision = textures ? textures->GetDescriptorRevision() : 0ull;
			if (submissionResources->m_preparedDrawCache.Matches(
				sceneViewSnapshot, QueueTagHash, cacheOptions, textures, textureRevision))
			{
				packet.m_metrics = {};
				customPacket.m_metrics = {};
				return;
			}
			packet.Reset();
			customPacket.Reset();
			submissionResources->m_bAreMaterialsReady = true;
			submissionResources->m_bPacketComplete = true;
			syncSharedResources.Lock();
			if (bVirtualizeInstancePayloads)
			{
				BuildStableArenas(sceneViewSnapshot, *submissionResources, preparedMaterials, QueueTagHash);
			}
			Framegraph::Details::EvictTextureBindingCache(m_textureBindingCache, sceneViewSnapshot.m_frame);
			EvictCustomDepthPipelines(sceneViewSnapshot.m_frame);
			m_pagedArenaCache.Evict(sceneViewSnapshot.m_frame);
			m_customPagedArenaCache.Evict(sceneViewSnapshot.m_frame);
			BuildVisiblePacket(sceneViewSnapshot, *submissionResources, preparedMaterials, QueueTagHash, bVirtualizeInstancePayloads);
			syncSharedResources.Unlock();

			packet.Finalize(false);
			customPacket.Finalize(false);
			submissionResources->m_preparedDrawCache.Capture(sceneViewSnapshot, QueueTagHash,
				cacheOptions, textures, textureRevision,
				submissionResources->m_bPacketComplete && submissionResources->m_bAreMaterialsReady);
		}, EThreadType::RHI);

	return res;
}

void DepthPrepassNode::BuildStableArenas(const RHISceneViewSnapshot& sceneView,
	SubmissionResources& resources, RHIMaterialPreparationCache& preparedMaterials, size_t queueTagHash)
{
	SAILOR_PROFILE_SCOPE("Build depth stable arenas");
	RHIPackedDrawSceneState sceneState{ sceneView.m_sceneVersions };
	HashCombine(sceneState.m_configurationRevision, queueTagHash, sceneView.m_submissionContext->GetMaterialRevision());
	auto& packet = resources.m_packet;
	auto& customPacket = resources.m_customPacket;
	const uint64_t materialSubmissionId = sceneView.m_submissionContext->GetSubmissionId();
	for (const EMobilityType mobility : { EMobilityType::Static, EMobilityType::Stationary })
	{
		const size_t arenaPayloadIndex = TPackedDrawPacket<PerInstanceData>::ToSegmentIndex(mobility);
		size_t payloadRevision = size_t(Fnv1aOffsetBasis);
		HashCombine(payloadRevision, arenaPayloadIndex, queueTagHash,
			sceneView.m_submissionContext->GetMaterialRevision(), sceneView.GetMobilityRevision(mobility));
		size_t arenaCacheSlot = size_t(Fnv1aOffsetBasis);
		HashCombine(arenaCacheSlot, 0u, arenaPayloadIndex);
		auto packetPayload = m_pagedArenaCache.Find(arenaCacheSlot, payloadRevision, sceneView.m_frame, &sceneState);
		auto customPayload = m_customPagedArenaCache.Find(arenaCacheSlot, payloadRevision, sceneView.m_frame, &sceneState);
		const bool bBuildPacketPayload = !packetPayload;
		const bool bBuildCustomPayload = !customPayload;
		if (packetPayload) packet.UseSharedArenaPayload(mobility, std::move(packetPayload));
		if (customPayload) customPacket.UseSharedArenaPayload(mobility, std::move(customPayload));
		if (!bBuildPacketPayload && !bBuildCustomPayload)
		{
			continue;
		}
		if (bBuildPacketPayload)
		{
			m_arenaChanges.Gather(sceneState, m_pagedArenaCache.GetSceneState(arenaCacheSlot), mobility);
			m_pagedArenaCache.BeginUpdate(
				arenaCacheSlot, payloadRevision, sceneView.m_frame, sceneState);
			for (const auto& proxy : m_arenaChanges.m_removed)
				m_pagedArenaCache.RemoveRange(BuildPackedDrawRangeKey(proxy.m_handle, proxy.m_record->m_producerKey, proxy.m_resource));
		}
		if (bBuildCustomPayload)
		{
			m_customArenaChanges.Gather(sceneState, m_customPagedArenaCache.GetSceneState(arenaCacheSlot), mobility);
			m_customPagedArenaCache.BeginUpdate(
				arenaCacheSlot, payloadRevision, sceneView.m_frame, sceneState);
			for (const auto& proxy : m_customArenaChanges.m_removed)
				m_customPagedArenaCache.RemoveRange(BuildPackedDrawRangeKey(proxy.m_handle, proxy.m_record->m_producerKey, proxy.m_resource));
		}
		auto& rangeInstances = resources.m_arenaRangeInstances;
		auto& rangeStableKeys = resources.m_arenaRangeStableKeys;
		auto& rangeMaterialVersionRuns = resources.m_arenaRangeMaterialVersionRuns;
		auto& customRangeInstances = resources.m_customArenaRangeInstances;
		auto& customRangeStableKeys = resources.m_customArenaRangeStableKeys;
		auto& customRangeMaterialVersionRuns = resources.m_customArenaRangeMaterialVersionRuns;
		bool bPacketPayloadComplete = true;
		bool bCustomPayloadComplete = true;
		bool bBuildPacketRange = false;
		bool bBuildCustomRange = false;
		auto addArenaDepthInstance = [&](const RHIVisibleSceneProxy& proxy,
			const RHIMeshPtr& mesh,
			const RHIMaterialPtr& sourceMaterial,
			const glm::mat4& model,
			uint32_t baseColorSampler,
			const glm::vec4& baseColorFactor,
			float alphaCutoff,
			uint64_t stableKey)
		{
			if (!sourceMaterial || !RenderQueue::Matches(queueTagHash, sourceMaterial->GetRenderState().GetTag()))
			{
				return;
			}
			const bool bRequiredCustomDepth =
				sourceMaterial->GetRenderState().IsRequiredCustomDepthShader();
			if ((bRequiredCustomDepth && !bBuildCustomRange) ||
				(!bRequiredCustomDepth && !bBuildPacketRange))
			{
				return;
			}
			if (!mesh)
			{
				if (bRequiredCustomDepth)
				{
					bCustomPayloadComplete = false;
				}
				else
				{
					bPacketPayloadComplete = false;
				}
				return;
			}

			const bool bSkinned = proxy.GetSkeletonOffset() != (std::numeric_limits<uint32_t>::max)() &&
				mesh->m_vertexDescription->HasAttribute(RHIVertexDescription::DefaultBoneIdsBinding) &&
				mesh->m_vertexDescription->HasAttribute(RHIVertexDescription::DefaultBoneWeightsBinding);
			auto depthMaterial = GetOrAddDepthMaterial(sourceMaterial, mesh->m_vertexDescription, bSkinned);
			const bool bReady = depthMaterial &&
				preparedMaterials.Get(depthMaterial).m_bHasGraphicsShaders &&
				depthMaterial->GetRenderState().IsEnabledZWrite();
			if (!bReady)
			{
				resources.m_bAreMaterialsReady = false;
				if (bRequiredCustomDepth)
				{
					bCustomPayloadComplete = false;
				}
				else
				{
					bPacketPayloadComplete = false;
				}
				return;
			}

			RHIBatch batch = preparedMaterials.MakeBatch(depthMaterial, mesh);
			const auto materialData = GetDepthMaterialData(sourceMaterial->GetRenderState(),
				bRequiredCustomDepth ? preparedMaterials.Get(depthMaterial).m_materialInstance : 0u,
				baseColorSampler, baseColorFactor.a, alphaCutoff);
			auto data = MakeInstanceData(model, *mesh,
				bSkinned ? proxy.GetSkeletonOffset() : (std::numeric_limits<uint32_t>::max)(), materialData);

			if (bRequiredCustomDepth)
			{
				auto customData = MakeCustomInstanceData(data, *mesh);
				customRangeInstances.Add(std::move(customData));
				customRangeStableKeys.Add(stableKey);
				RHI::AppendPackedDrawArenaMaterialVersion(
					customRangeMaterialVersionRuns, batch.m_materialVersion);
			}
			else
			{
				rangeInstances.Add(std::move(data));
				rangeStableKeys.Add(stableKey);
				RHI::AppendPackedDrawArenaMaterialVersion(
					rangeMaterialVersionRuns, batch.m_materialVersion);
			}
		};

		auto buildRange = [&](const RHIVisibleSceneProxy& proxy)
		{
			const auto* source = proxy.GetSource();
			const uint64_t rangeKey =
				BuildPackedDrawRangeKey(proxy.m_handle, proxy.m_record->m_producerKey, proxy.m_resource);
			size_t rangeRevision = proxy.m_resource->m_depthRevision;
			HashCombine(rangeRevision,
				queueTagHash,
				proxy.GetContentRevision(),
				std::hash<glm::mat4>{}(proxy.GetWorldMatrix()),
				proxy.GetSkeletonOffset());
			HashCombine(rangeRevision, proxy.m_record->m_materialRevision, proxy.m_record->m_renderFlags);
			auto hashCustomDepthMaterialVersion =
				[&](const RHI::RHIMaterialPtr& material)
				{
					if (!material ||
						!RenderQueue::Matches(queueTagHash, material->GetRenderState().GetTag()) ||
						!material->GetRenderState().IsRequiredCustomDepthShader())
					{
						return;
					}

					const auto version =
						material->GetVersionForSubmission(materialSubmissionId);
					HashCombine(
						rangeRevision,
						version ? version->GetVersionId() : 0ull);
				};
			for (const auto& material : source->GetMaterials())
			{
				hashCustomDepthMaterialVersion(material);
			}
			for (const auto& group : source->m_instancedGroups)
			{
				for (const auto& material : group.m_materials)
				{
					hashCustomDepthMaterialVersion(material);
				}
			}
			bBuildPacketRange = bBuildPacketPayload &&
				!m_pagedArenaCache.TryReuseRange(rangeKey, rangeRevision);
			bBuildCustomRange = bBuildCustomPayload &&
				!m_customPagedArenaCache.TryReuseRange(rangeKey, rangeRevision);
			if (!bBuildPacketRange && !bBuildCustomRange)
			{
				return;
			}
			rangeInstances.Clear(false);
			rangeStableKeys.Clear(false);
			rangeMaterialVersionRuns.Clear(false);
			customRangeInstances.Clear(false);
			customRangeStableKeys.Clear(false);
			customRangeMaterialVersionRuns.Clear(false);
			for (size_t meshIndex = 0u; meshIndex < source->m_meshes.Num(); ++meshIndex)
			{
				if (meshIndex >= source->GetMaterials().Num())
				{
					break;
				}
				addArenaDepthInstance(proxy,
					source->m_meshes[meshIndex],
					source->GetMaterials()[meshIndex],
					proxy.ResolveMeshWorldMatrix(meshIndex),
					meshIndex < source->m_baseColorSamplers.Num() ?
						source->m_baseColorSamplers[meshIndex] :
						0u,
					meshIndex < source->m_baseColorFactors.Num() ?
						source->m_baseColorFactors[meshIndex] :
						glm::vec4(1.0f),
					meshIndex < source->m_alphaCutoffs.Num() ? source->m_alphaCutoffs[meshIndex] : 0.5f,
					BuildPackedDrawStableKey(proxy.m_handle,
						proxy.m_record->m_producerKey,
						0u,
						static_cast<uint32_t>(meshIndex),
						0u));
			}
			for (size_t groupIndex = 0u; groupIndex < source->m_instancedGroups.Num(); ++groupIndex)
			{
				const auto& group = source->m_instancedGroups[groupIndex];
				for (size_t meshIndex = 0u; meshIndex < group.m_meshes.Num(); ++meshIndex)
				{
					if (meshIndex >= group.m_materials.Num())
					{
						break;
					}
					for (size_t instanceIndex = 0u; instanceIndex < group.m_instanceTransforms.Num();
						++instanceIndex)
					{
						addArenaDepthInstance(proxy,
							group.m_meshes[meshIndex],
							group.m_materials[meshIndex],
							proxy.ResolveInstancedMeshWorldMatrix(group, instanceIndex, meshIndex),
							meshIndex < group.m_baseColorSamplers.Num() ?
								group.m_baseColorSamplers[meshIndex] :
								0u,
							meshIndex < group.m_baseColorFactors.Num() ?
								group.m_baseColorFactors[meshIndex] :
								glm::vec4(1.0f),
							meshIndex < group.m_alphaCutoffs.Num() ? group.m_alphaCutoffs[meshIndex] :
																	 0.5f,
							BuildPackedDrawStableKey(proxy.m_handle,
								proxy.m_record->m_producerKey,
								static_cast<uint32_t>(groupIndex + 1u),
								static_cast<uint32_t>(meshIndex),
								static_cast<uint32_t>(instanceIndex)));
					}
				}
			}
			if (bBuildPacketRange &&
				!m_pagedArenaCache.ReplaceRange(rangeKey,
					rangeRevision,
					rangeInstances,
					rangeStableKeys,
					&rangeMaterialVersionRuns))
			{
				bPacketPayloadComplete = false;
			}
			if (bBuildCustomRange &&
				!m_customPagedArenaCache.ReplaceRange(rangeKey,
					rangeRevision,
					customRangeInstances,
					customRangeStableKeys,
					&customRangeMaterialVersionRuns))
			{
				bCustomPayloadComplete = false;
			}
		};
		for (const auto& proxy : m_customArenaChanges.m_updated) m_arenaChanges.m_updated.Add(proxy);
		m_arenaChanges.m_updated.Sort([](const auto& lhs, const auto& rhs)
		{
			return std::less<const RHISceneInstanceRecord*>{}(lhs.m_record, rhs.m_record);
		});
		const RHISceneInstanceRecord* lastRecord = nullptr;
		for (const auto& proxy : m_arenaChanges.m_updated)
		{
			if (proxy.m_record == lastRecord) continue;
			lastRecord = proxy.m_record;
			buildRange(proxy);
		}
		m_arenaChanges.Clear();
		m_customArenaChanges.Clear();

		resources.m_bPacketComplete &= bPacketPayloadComplete && bCustomPayloadComplete;
		if (bBuildPacketPayload)
		{
			auto packetPayload = m_pagedArenaCache.EndUpdate(bPacketPayloadComplete);
			packet.UseSharedArenaPayload(mobility, std::move(packetPayload));
		}
		if (bBuildCustomPayload)
		{
			auto customPayload =
				m_customPagedArenaCache.EndUpdate(bCustomPayloadComplete);
			customPacket.UseSharedArenaPayload(mobility, std::move(customPayload));
		}
		rangeInstances.Clear(false);
		rangeStableKeys.Clear(false);
		rangeMaterialVersionRuns.Clear(false);
		customRangeInstances.Clear(false);
		customRangeStableKeys.Clear(false);
		customRangeMaterialVersionRuns.Clear(false);
	}
}

void DepthPrepassNode::BuildVisiblePacket(const RHISceneViewSnapshot& sceneView,
	SubmissionResources& resources, RHIMaterialPreparationCache& preparedMaterials, size_t queueTagHash,
	bool bUsesPagedArenas)
{
	SAILOR_PROFILE_SCOPE("Build visible depth packet");
	auto& packet = resources.m_packet;
	auto& customPacket = resources.m_customPacket;
	// Cull rigid parts of large visible proxies without changing the persistent arena.
	Math::Frustum frustum;
	if (sceneView.m_camera)
	{
		// Leave a small guard band for temporal jitter, including off-axis views.
		glm::mat4 guardBand(1.0f);
		guardBand[0][0] = guardBand[1][1] = 0.995f;
		frustum.ExtractFrustumPlanes(guardBand * sceneView.m_camera->GetProjectionMatrix() *
			sceneView.m_camera->GetViewMatrix());
	}
	for (const auto& proxy : sceneView.m_proxies)
	{
		const auto* source = proxy.GetSource();
		const EMobilityType payloadMobility = proxy.GetMobility();
		const bool bArenaView = bUsesPagedArenas &&
			(payloadMobility == EMobilityType::Static || payloadMobility == EMobilityType::Stationary);
		for (size_t i = 0; i < source->m_meshes.Num(); i++)
		{
			const bool bHasMaterial = source->GetMaterials().Num() > i;
			if (!bHasMaterial)
			{
				break;
			}
			if (source->GetMaterials()[i] == nullptr)
			{
				continue;
			}

			const auto& sourceMaterial = source->GetMaterials()[i];
			if (!RenderQueue::Matches(queueTagHash, sourceMaterial->GetRenderState().GetTag()))
			{
				continue;
			}

			const auto& mesh = sceneView.ResolveMesh(proxy, i);
			if (mesh && mesh->m_indexCount == 0u)
			{
				continue;
			}
			if (!mesh)
			{
				resources.m_bPacketComplete = false;
				continue;
			}

			const bool bSkinned =
				proxy.GetSkeletonOffset() != (std::numeric_limits<uint32_t>::max)() &&
				mesh->m_vertexDescription->HasAttribute(RHI::RHIVertexDescription::DefaultBoneIdsBinding) &&
				mesh->m_vertexDescription->HasAttribute(RHI::RHIVertexDescription::DefaultBoneWeightsBinding);
			auto depthMaterial = GetOrAddDepthMaterial(sourceMaterial, mesh->m_vertexDescription, bSkinned);

			const bool bRequiredCustomDepth =
				sourceMaterial->GetRenderState().IsRequiredCustomDepthShader();
			if (sceneView.m_camera && !bSkinned && !bRequiredCustomDepth &&
				source->m_meshes.Num() > 1u && mesh->m_bounds.IsValid())
			{
				auto bounds = mesh->m_bounds;
				bounds.Apply(proxy.ResolveMeshWorldMatrix(i));
				if (!frustum.OverlapsAABB(bounds))
				{
					continue;
				}
			}
			const auto& preparedDepthMaterial = preparedMaterials.Get(depthMaterial);
			const bool bIsDepthMaterialReady = depthMaterial &&
				preparedDepthMaterial.m_bHasGraphicsShaders &&
				depthMaterial->GetRenderState().IsEnabledZWrite();

			if (!bIsDepthMaterialReady)
			{
				resources.m_bAreMaterialsReady = false;
				continue;
			}
			RHIBatch batch = preparedMaterials.MakeBatch(preparedDepthMaterial, mesh);
			if (bRequiredCustomDepth && !SelectCustomDepthPipeline(batch, sceneView.m_frame))
			{
				resources.m_bAreMaterialsReady = false;
				continue;
			}

			if (bRequiredCustomDepth || sourceMaterial->GetRenderState().GetTag() == RenderQueue::Masked)
			{
				resources.m_bPacketComplete &= Framegraph::Details::BindBatchTextures(m_textureBindingCache, sceneView.m_frame,
					batch, source->m_materialTextureSamplers, i, sourceMaterial);
				if (!batch.m_textureBindings)
				{
					continue;
				}
			}
			const uint64_t stableKey = BuildPackedDrawStableKey(
				proxy.m_handle,
				proxy.m_record->m_producerKey,
				0u,
				static_cast<uint32_t>(i),
				0u);
			if (bArenaView)
			{
				const uint64_t rangeKey = BuildPackedDrawRangeKey(
					proxy.m_handle, proxy.m_record->m_producerKey, proxy.m_resource);
				if (bRequiredCustomDepth)
				{
					resources.m_bPacketComplete &= customPacket.AddArenaView(
						std::move(batch), mesh, rangeKey, stableKey, payloadMobility);
				}
				else
				{
					resources.m_bPacketComplete &= packet.AddArenaView(
						std::move(batch), mesh, rangeKey, stableKey, payloadMobility);
				}
				continue;
			}

			const auto materialData = GetDepthMaterialData(sourceMaterial->GetRenderState(),
				bRequiredCustomDepth ? preparedDepthMaterial.m_materialInstance : 0u,
				i < source->m_baseColorSamplers.Num() ? source->m_baseColorSamplers[i] : 0u,
				i < source->m_baseColorFactors.Num() ? source->m_baseColorFactors[i].a : 1.0f,
				i < source->m_alphaCutoffs.Num() ? source->m_alphaCutoffs[i] : 0.5f);
			auto data = MakeInstanceData(proxy.ResolveMeshWorldMatrix(i), *mesh,
				bSkinned ? proxy.GetSkeletonOffset() : (std::numeric_limits<uint32_t>::max)(), materialData);

			if (bRequiredCustomDepth)
			{
				auto customData = MakeCustomInstanceData(data, *mesh);
				customPacket.Add(
					std::move(batch),
					mesh,
					customData,
					stableKey,
					payloadMobility);
			}
			else
			{
				packet.Add(
					std::move(batch),
					mesh,
					data,
					stableKey,
					payloadMobility);
			}
		}

		for (size_t groupIndex = 0u;
			groupIndex < source->m_instancedGroups.Num(); ++groupIndex)
		{
			const auto& group = source->m_instancedGroups[groupIndex];
			for (size_t meshIndex = 0u; meshIndex < group.m_meshes.Num(); ++meshIndex)
			{
				if (meshIndex >= group.m_materials.Num())
				{
					break;
				}

				const auto& sourceMaterial = group.m_materials[meshIndex];
				if (!sourceMaterial ||
					!RenderQueue::Matches(queueTagHash, sourceMaterial->GetRenderState().GetTag()))
				{
					continue;
				}

				const auto& sourceMesh = group.m_meshes[meshIndex];
				if (!sourceMesh)
				{
					resources.m_bPacketComplete = false;
					continue;
				}

				const bool bSkinned =
					proxy.GetSkeletonOffset() != (std::numeric_limits<uint32_t>::max)() &&
					sourceMesh->m_vertexDescription->HasAttribute(RHI::RHIVertexDescription::DefaultBoneIdsBinding) &&
					sourceMesh->m_vertexDescription->HasAttribute(RHI::RHIVertexDescription::DefaultBoneWeightsBinding);
				auto depthMaterial = GetOrAddDepthMaterial(
					sourceMaterial, sourceMesh->m_vertexDescription, bSkinned);
				const bool bRequiredCustomDepth =
					sourceMaterial->GetRenderState().IsRequiredCustomDepthShader();
				const bool bIsDepthMaterialReady = depthMaterial &&
					preparedMaterials.Get(depthMaterial).m_bHasGraphicsShaders &&
					depthMaterial->GetRenderState().IsEnabledZWrite();
				if (!bIsDepthMaterialReady)
				{
					resources.m_bAreMaterialsReady = false;
					continue;
				}

				RHIBatch batchTemplate = preparedMaterials.MakeBatch(depthMaterial, sourceMesh);
				if (bRequiredCustomDepth && !SelectCustomDepthPipeline(batchTemplate, sceneView.m_frame))
				{
					resources.m_bAreMaterialsReady = false;
					continue;
				}
				const auto materialData = GetDepthMaterialData(sourceMaterial->GetRenderState(),
					bRequiredCustomDepth ? preparedMaterials.Get(depthMaterial).m_materialInstance : 0u,
					meshIndex < group.m_baseColorSamplers.Num() ? group.m_baseColorSamplers[meshIndex] : 0u,
					meshIndex < group.m_baseColorFactors.Num() ? group.m_baseColorFactors[meshIndex].a : 1.0f,
					meshIndex < group.m_alphaCutoffs.Num() ? group.m_alphaCutoffs[meshIndex] : 0.5f);

				if (bRequiredCustomDepth || sourceMaterial->GetRenderState().GetTag() == RenderQueue::Masked)
				{
					resources.m_bPacketComplete &= Framegraph::Details::BindBatchTextures(m_textureBindingCache, sceneView.m_frame,
						batchTemplate, group.m_materialTextureSamplers, meshIndex, sourceMaterial);
					if (!batchTemplate.m_textureBindings)
					{
						continue;
					}
				}

				for (size_t instanceIndex = 0u;
					instanceIndex < group.m_instanceTransforms.Num(); ++instanceIndex)
				{
					if (!proxy.IsInstancedMeshWithinDistance(
						group,
						instanceIndex,
						meshIndex,
						glm::vec3(sceneView.m_cameraTransform.m_position),
						source->m_lodPolicy.m_maxCameraDistance))
					{
						continue;
					}
					const auto& mesh = sceneView.ResolveInstancedMesh(
						proxy, groupIndex, instanceIndex, meshIndex);
					if (mesh && mesh->m_indexCount == 0u)
					{
						continue;
					}
					if (!mesh)
					{
						resources.m_bPacketComplete = false;
						continue;
					}
					if (sceneView.m_camera && !bSkinned && !bRequiredCustomDepth && mesh->m_bounds.IsValid())
					{
						auto bounds = mesh->m_bounds;
						bounds.Apply(proxy.ResolveInstancedMeshWorldMatrix(group, instanceIndex, meshIndex));
						if (!frustum.OverlapsAABB(bounds))
						{
							continue;
						}
					}
					const uint64_t stableKey = BuildPackedDrawStableKey(
						proxy.m_handle,
						proxy.m_record->m_producerKey,
						static_cast<uint32_t>(groupIndex + 1u),
						static_cast<uint32_t>(meshIndex),
						static_cast<uint32_t>(instanceIndex));
					RHIBatch batch = batchTemplate;
					batch.m_mesh = mesh;
					if (bArenaView)
					{
						const uint64_t rangeKey = BuildPackedDrawRangeKey(
							proxy.m_handle, proxy.m_record->m_producerKey, proxy.m_resource);
						if (bRequiredCustomDepth)
						{
							resources.m_bPacketComplete &= customPacket.AddArenaView(
								std::move(batch), mesh, rangeKey, stableKey, payloadMobility);
						}
						else
						{
							resources.m_bPacketComplete &= packet.AddArenaView(
								std::move(batch), mesh, rangeKey, stableKey, payloadMobility);
						}
						continue;
					}

					auto data = MakeInstanceData(
						proxy.ResolveInstancedMeshWorldMatrix(group, instanceIndex, meshIndex), *mesh,
						bSkinned ? proxy.GetSkeletonOffset() : (std::numeric_limits<uint32_t>::max)(), materialData);

					if (bRequiredCustomDepth)
					{
						auto customData = MakeCustomInstanceData(data, *mesh);
						customPacket.Add(
							std::move(batch),
							mesh,
							customData,
							stableKey,
							payloadMobility);
					}
					else
					{
						packet.Add(
							std::move(batch),
							mesh,
							data,
							stableKey,
							payloadMobility);
					}
				}
			}
		}
	}
}

void DepthPrepassNode::Process(RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandList, const RHI::RHISceneViewSnapshot& sceneView)
{
	SAILOR_PROFILE_FUNCTION();
	m_drawCallStats = {};
	if (!sceneView.m_submissionContext)
	{
		return;
	}

	auto resources = sceneView.m_submissionContext->GetOrAddFrameGraphResources<SubmissionResources>(
		this,
		sceneView.m_cameraIndex,
		0u);
	if (!resources->m_bAreMaterialsReady ||
		(resources->m_packet.GetNumInstances() == 0u && resources->m_customPacket.GetNumInstances() == 0u))
	{
		return;
	}

	auto& driver = App::GetSubmodule<RHI::Renderer>()->GetDriver();
	auto commands = App::GetSubmodule<RHI::Renderer>()->GetDriverCommands();
	auto depthResource = GetRHIResource("depthStencil"_h, frameGraph.GetRawPtr());
	if (!depthResource) depthResource = frameGraph->GetResource("DepthBuffer"_h);
	const auto depthSurface = depthResource.DynamicCast<RHISurface>();
	const auto depthAttachment = depthSurface ? depthSurface->GetTarget() : depthResource.DynamicCast<RHITexture>();
	const auto depthResolve = depthSurface && depthSurface->NeedsResolve() ? depthSurface->GetResolved() : RHITexturePtr{};
	if (!depthAttachment)
	{
		return;
	}

	std::string_view gpuCullingSetting;
	TryGetString("GPUCulling"_h, gpuCullingSetting);
	const uint32_t compactCount = resources->m_packet.GetNumStorageInstances();
	const uint32_t compactIndexCount = resources->m_packet.GetNumDrawInstances();
	const bool bGpuCullingRequested = gpuCullingSetting == "true" && driver->SupportsIndirectFirstInstance();
	std::string_view occlusionCullingSetting;
	TryGetString("OcclusionCulling"_h, occlusionCullingSetting);
	const size_t compactIndexCapacity =
		static_cast<size_t>(compactIndexCount) * (bGpuCullingRequested ? 2u : 1u);
	if (compactCount > 0u && compactIndexCount > 0u &&
		(!resources->m_perInstanceData ||
			resources->m_sizePerInstanceData < sizeof(PerInstanceData) * compactCount ||
			resources->m_sizeInstanceIndices < sizeof(uint32_t) * compactIndexCapacity))
	{
		resources->m_perInstanceData = driver->CreateShaderBindings();
		driver->AddSsboToShaderBindings(resources->m_perInstanceData, "data"_h, sizeof(PerInstanceData), compactCount, 0u);
		driver->AddSsboToShaderBindings(resources->m_perInstanceData, "indices"_h, sizeof(uint32_t), compactIndexCapacity, 1u);
		resources->m_sizePerInstanceData = sizeof(PerInstanceData) * compactCount;
		resources->m_sizeInstanceIndices = sizeof(uint32_t) * compactIndexCapacity;
	}

	const uint32_t customCount = resources->m_customPacket.GetNumStorageInstances();
	const uint32_t customIndexCount = resources->m_customPacket.GetNumDrawInstances();
	const size_t customIndexCapacity = static_cast<size_t>(customIndexCount) * (bGpuCullingRequested ? 2u : 1u);
	if (customCount > 0u && customIndexCount > 0u &&
		(!resources->m_customPerInstanceData ||
			resources->m_sizeCustomPerInstanceData < sizeof(CustomPerInstanceData) * customCount ||
			resources->m_sizeCustomInstanceIndices < sizeof(uint32_t) * customIndexCapacity))
	{
		auto bindings = driver->CreateShaderBindings();
		if (!driver->AddSsboToShaderBindings(bindings, "data"_h, sizeof(CustomPerInstanceData), customCount, 0u) ||
			!driver->AddSsboToShaderBindings(bindings, "indices"_h, sizeof(uint32_t), customIndexCapacity, 1u) ||
			!frameGraph->BindDisabledContactShadows(bindings))
		{
			return;
		}
		resources->m_customPerInstanceData = std::move(bindings);
		resources->m_sizeCustomPerInstanceData = sizeof(CustomPerInstanceData) * customCount;
		resources->m_sizeCustomInstanceIndices = sizeof(uint32_t) * customIndexCapacity;
	}

	if (resources->m_indirectBuffers.IsEmpty())
	{
		resources->m_indirectBuffers.Resize(1u);
	}
	if (resources->m_cullingIndirectBufferBinding.IsEmpty())
	{
		resources->m_cullingIndirectBufferBinding.Resize(1u);
		resources->m_cullingIndirectBufferBinding[0] = driver->CreateShaderBindings();
	}

	RHITexturePtr depthHighZ;
	RHIShaderPtr cullingShader;
	RHIShaderPtr customCullingShader;
	if (bGpuCullingRequested)
	{
		depthHighZ = GetResolvedAttachment("depthHighZ"_h, frameGraph.GetRawPtr());
	}
	if (depthHighZ)
	{
		auto resolveShader = [](ShaderSetPtr& shader, const TVector<std::string>& defines)
		{
			if (!shader)
			{
				if (auto info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/ComputeMeshCulling.shader"))
				{
					App::GetSubmodule<ShaderCompiler>()->LoadShader(info->GetFileId(), shader, defines);
				}
			}
			return shader && shader->IsReady() ? shader->GetComputeShaderRHI() : RHIShaderPtr{};
		};
		if (compactIndexCount)
		{
			static const TVector<std::string> defines{ "DEPTH_INSTANCE_LAYOUT", "OCCLUSION_CULLING" };
			cullingShader = resolveShader(m_pComputeMeshCullingShader, defines);
		}
		if (customIndexCount)
		{
			static const TVector<std::string> defines{ "OCCLUSION_CULLING" };
			customCullingShader = resolveShader(m_customMeshCullingShader, defines);
			if (!resources->m_customCullingIndirectBinding)
			{
				resources->m_customCullingIndirectBinding = driver->CreateShaderBindings();
			}
		}
		if (!resources->m_computeMeshCullingBindings || resources->m_cullingDepthHighZ != depthHighZ)
		{
			resources->m_computeMeshCullingBindings = driver->CreateShaderBindings();
			driver->AddSamplerToShaderBindings(resources->m_computeMeshCullingBindings, "depthHighZ"_h, depthHighZ, 0u);
			resources->m_cullingDepthHighZ = depthHighZ;
		}
	}

	const auto viewport = glm::ivec4(
		0,
		depthAttachment->GetExtent().y,
		depthAttachment->GetExtent().x,
		-depthAttachment->GetExtent().y);
	const auto scissors = glm::uvec4(0, 0, depthAttachment->GetExtent().x, depthAttachment->GetExtent().y);
	const auto collectCompactBindings = [&](
		const RHIBatch& batch,
		TVector<RHIShaderBindingSetPtr>& sets)
		{
			sets.Add(sceneView.m_frameBindings);
			sets.Add(resources->m_perInstanceData);
			if (batch.m_textureBindings)
			{
				sets.Add(batch.m_textureBindings);
			}
			const bool bSkinned =
				batch.m_mesh->m_vertexDescription->HasAttribute(RHIVertexDescription::DefaultBoneIdsBinding) &&
				batch.m_mesh->m_vertexDescription->HasAttribute(RHIVertexDescription::DefaultBoneWeightsBinding);
			if (bSkinned && sceneView.m_boneMatrices)
			{
				sets.Add(sceneView.m_boneMatrices);
			}
		};
	const auto collectCustomBindings = [&](
		const RHIBatch& batch,
		TVector<RHIShaderBindingSetPtr>& sets)
		{
			sets.Add(sceneView.m_frameBindings);
			sets.Add(sceneView.m_rhiLightsData);
			sets.Add(resources->m_customPerInstanceData);
			sets.Add(batch.GetMaterialBindings());
			sets.Add(batch.m_textureBindings);
			const bool bSkinned =
				batch.m_mesh->m_vertexDescription->HasAttribute(RHIVertexDescription::DefaultBoneIdsBinding) &&
				batch.m_mesh->m_vertexDescription->HasAttribute(RHIVertexDescription::DefaultBoneWeightsBinding);
			if (bSkinned && sceneView.m_boneMatrices)
			{
				sets.Add(sceneView.m_boneMatrices);
			}
		};

	std::string_view clearDepth;
	TryGetString("ClearDepth"_h, clearDepth);
	commands->BeginDebugRegion(
		commandList,
		GetName().ToString() + " QueueTag:" + GetString("Tag"_h) + " Packed",
		DebugContext::Color_CmdGraphics);
	const auto depthLayout = RHI::IsDepthStencilFormat(depthAttachment->GetFormat()) ?
		EImageLayout::DepthStencilAttachmentOptimal : EImageLayout::DepthAttachmentOptimal;
	commands->ImageMemoryBarrier(commandList, depthAttachment, depthLayout);
	if (depthResolve) commands->ImageMemoryBarrier(commandList, depthResolve, depthLayout);
	static const TVector<RHI::RHITexturePtr> NoColorAttachments;
	const bool useCurrentPyramid = (cullingShader || customCullingShader) && occlusionCullingSetting == "true" &&
		frameGraph->HasCurrentDepthPyramid(depthHighZ);
	if (useCurrentPyramid)
	{
		commands->ImageMemoryBarrierForComputeSampling(commandList, depthHighZ);
	}

	// Both dispatches must finish before opening the shared depth render pass.
	auto preparePacket = [&](auto& packet, const RHIShaderBindingSetPtr& instances, RHIBufferPtr& indirect,
		RHIShaderBindingSetPtr& indirectBinding, const RHIShaderPtr& shader)
	{
		auto& sets = resources->m_cullingDispatchBindings;
		sets.Clear(false);
		if (shader)
		{
			sets = { resources->m_computeMeshCullingBindings, instances, indirectBinding, sceneView.m_frameBindings };
		}
		auto cullingList = useCurrentPyramid ? commandList : transferCommandList;
		return RHIPreparePackedDrawPacket(packet, transferCommandList, instances, indirect,
			shader, &indirectBinding, sets, cullingList, useCurrentPyramid, cullingList == commandList);
	};
	const bool drawCompact = preparePacket(resources->m_packet, resources->m_perInstanceData,
		resources->m_indirectBuffers[0], resources->m_cullingIndirectBufferBinding[0], cullingShader);
	const bool drawCustom = preparePacket(resources->m_customPacket, resources->m_customPerInstanceData,
		resources->m_customIndirectBuffer, resources->m_customCullingIndirectBinding, customCullingShader);

	if ((drawCompact || drawCustom) && commands->BeginRenderPass(commandList, NoColorAttachments, NoColorAttachments,
		depthAttachment, depthResolve, glm::vec4(0, 0, depthAttachment->GetExtent().x, depthAttachment->GetExtent().y),
		glm::ivec2(0, 0), clearDepth == "true", glm::vec4(0.0f), 0.0f, frameGraph->UsesMsaa(), true))
	{
		const glm::vec2 depthRange(0.0f, 1.0f);
		if (drawCompact)
		{
			m_drawCallStats += RHIDrawPackedDrawPacket(resources->m_packet, commandList, collectCompactBindings,
				resources->m_indirectBuffers[0], viewport, scissors, depthRange);
		}
		if (drawCustom)
		{
			m_drawCallStats += RHIDrawPackedDrawPacket(resources->m_customPacket, commandList, collectCustomBindings,
				resources->m_customIndirectBuffer, viewport, scissors, depthRange);
		}
#if defined(SAILOR_IOS)
		if (IOS::PlayerProfile::Enabled())
		{
			if (drawCompact)
			{
				IOS::PlayerProfile::depth.Record(resources->m_packet);
			}
			if (drawCustom)
			{
				IOS::PlayerProfile::depth.Record(resources->m_customPacket);
			}
		}
#endif
		commands->EndRenderPass(commandList);
	}
	commands->EndDebugRegion(commandList);
}

void DepthPrepassNode::Clear()
{
	m_customDepthPipelines.Clear();
	m_textureBindingCache.Clear();
	m_pagedArenaCache.Clear();
	m_customPagedArenaCache.Clear();
}
