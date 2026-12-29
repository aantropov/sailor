#include "RenderSceneNode.h"
#if defined(SAILOR_IOS)
#include "Platform/iOS/PlayerProfile.h"
#endif
#include "RHI/RenderQueue.h"
#include "RHI/PackedDrawCommands.hpp"
#include "RHI/MaterialPreparationCache.h"
#include "RHI/SceneView.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#include "RHI/Surface.h"
#include "RHI/RenderTarget.h"
#include "RHI/Texture.h"
#include "RHI/Types.h"
#include "RHI/VertexDescription.h"
#include "RHI/CommandList.h"
#include "RHI/Buffer.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/AssetRegistry.h"
#include "Core/StringHash.h"
#include "Core/SpinLock.h"

#include <cmath>
#include <limits>
#include <utility>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

const TVector<StringHash>& RenderSceneNode::GetMsaaOutputs() const
{
	static const TVector<StringHash> outputs = { "color"_h, "motionVectors"_h, "reflectionSurface"_h, "reflectionFallback"_h };
	return outputs;
}

namespace
{
	bool IsMaterialInRenderQueue(const RHIMaterialPtr& material, size_t queueTagHash)
	{
		return material && RenderQueue::Matches(queueTagHash, material->GetRenderState().GetTag());
	}

	RHIObjectMotionData ResolveMeshMotion(const RHISceneViewSnapshot& view,
		const RHIVisibleSceneProxy& proxy, size_t meshIndex,
		const RHIInstancedMeshGroup* group = nullptr, size_t instanceIndex = 0u)
	{
		auto previous = proxy;
		const bool valid = ResolvePreviousMotionProxy(view, proxy, previous);
		const auto currentModel = group ? proxy.ResolveInstancedMeshWorldMatrix(*group, instanceIndex, meshIndex) : proxy.ResolveMeshWorldMatrix(meshIndex);
		const auto previousModel = valid ? (group ? previous.ResolveInstancedMeshWorldMatrix(*group, instanceIndex, meshIndex) : previous.ResolveMeshWorldMatrix(meshIndex)) : currentModel;
		return MakeObjectMotionData(currentModel, previousModel, valid ? previous.GetSkeletonOffset() : 0xFFFFFFFFu, valid);
	}

	bool TryPrepareBatch(const RHIMaterialPtr& material, const RHIMeshPtr& mesh,
		RHIMaterialPreparationCache& preparedMaterials, RHIBatch& batch)
	{
		const auto& prepared = preparedMaterials.Get(material);
		if (!mesh || !prepared.m_bHasGraphicsShaders)
		{
			return false;
		}
		batch = preparedMaterials.MakeBatch(prepared, mesh);
		const auto* bindings = batch.GetMaterialBindingsRaw();
		// Some forward shaders use only shared pass data and have an empty material layout.
		return bindings && (bindings->GetLayoutBindings().IsEmpty() || !bindings->GetShaderBindings().IsEmpty());
	}

	RenderSceneNode::PerInstanceData MakeInstanceData(
		const RHISceneViewSnapshot& view, const RHIVisibleSceneProxy& proxy,
		const RHIMesh& mesh, const RHIMaterialPreparationCache::Entry& material,
		size_t meshIndex, const RHIInstancedMeshGroup* group = nullptr, size_t instanceIndex = 0)
	{
		RenderSceneNode::PerInstanceData data;
		data.model = group ? proxy.ResolveInstancedMeshWorldMatrix(*group, instanceIndex, meshIndex) :
			proxy.ResolveMeshWorldMatrix(meshIndex);
		data.motion = ResolveMeshMotion(view, proxy, meshIndex, group, instanceIndex);
		data.motion.m_state.z = material.m_material->GetRenderState().GetBlendMode() != EBlendMode::None;
		data.skeletonOffset = proxy.GetSkeletonOffset();
		data.reflectionProbeIndex = group ? InvalidReflectionProbeIndex : proxy.GetReflectionProbeIndex();
		data.materialInstance = material.m_materialInstance;
		data.sphereBounds = mesh.m_bounds.ToSphere().GetVec4();
		data.bakedVolumeScale = vec4(mesh.m_bakedVolumeScale, 1.0f);
		return data;
	}

	void HashMotionHistory(size_t& revision, const RHISceneViewSnapshot& view, const RHIVisibleSceneProxy& proxy)
	{
		auto previous = proxy;
		const bool valid = ResolvePreviousMotionProxy(view, proxy, previous);
		HashCombine(revision, valid);
		if (valid)
			HashCombine(revision, std::hash<glm::mat4>{}(previous.GetWorldMatrix()), previous.GetSkeletonOffset());
	}

	RHITexturePtr GetBoundTexture(
		const RHIShaderBindingSetPtr& bindings,
		StringHash samplerName)
	{
		if (!bindings)
		{
			return nullptr;
		}

		const auto& shaderBindings = bindings->GetShaderBindings();
		const auto bindingIt = shaderBindings.Find(samplerName);
		if (bindingIt == shaderBindings.end() || !bindingIt->m_second)
		{
			return nullptr;
		}

		return bindingIt->m_second->GetTextureBinding();
	}
}

bool Details::CanReuseRenderSceneTextureBindings(
	uint64_t cachedSourceRevision,
	uint64_t currentSourceRevision,
	bool bHasCachedBindings,
	const TVector<uint64_t>* cachedSlotRevisions,
	const TVector<uint64_t>* currentSlotRevisions)
{
	if (!bHasCachedBindings)
	{
		return false;
	}

	if (cachedSourceRevision == currentSourceRevision)
	{
		return true;
	}

	return cachedSlotRevisions &&
		currentSlotRevisions &&
		*cachedSlotRevisions == *currentSlotRevisions;
}

uint64_t Details::CalculateTextureDependencyRevision(
	const TVector<uint32_t>& requestedTextures)
{
	auto* textureImporter = App::GetSubmodule<TextureImporter>();
	if (!textureImporter)
	{
		return 0ull;
	}

#if defined(__APPLE__)
	return textureImporter->CalculateTextureSamplersRevision(requestedTextures);
#else
	const auto bindings = textureImporter->GetTextureSamplersBindingSet();
	return bindings ? bindings->GetDescriptorRevision() : 0ull;
#endif
}

TVector<uint32_t> Details::BuildDenseTextureRemap(
	const TVector<uint32_t>& globalTextureIndices)
{
	uint32_t maxTextureIndex = 0u;
	for (const uint32_t textureIndex : globalTextureIndices)
	{
		maxTextureIndex = (std::max)(maxTextureIndex, textureIndex);
	}

	TVector<uint32_t> globalToLocal;
	globalToLocal.AddDefault(static_cast<size_t>(maxTextureIndex) + 1u);

	uint32_t nextLocalIndex = 1u;
	for (const uint32_t textureIndex : globalTextureIndices)
	{
		if (textureIndex == 0u ||
			textureIndex >= globalToLocal.Num() ||
			globalToLocal[textureIndex] != 0u)
		{
			continue;
		}

		globalToLocal[textureIndex] = nextLocalIndex++;
	}

	return globalToLocal;
}

RHI::ESortingOrder RenderSceneNode::GetSortingOrder() const
{
	std::string_view sortOrder;

	if (TryGetString("Sorting"_h, sortOrder))
	{
		return magic_enum::enum_cast<RHI::ESortingOrder>(sortOrder).value_or(RHI::ESortingOrder::FrontToBack);
	}

	return RHI::ESortingOrder::FrontToBack;
}

bool Details::BindBatchTextures(TextureBindingCache& cache, uint64_t frame, RHIBatch& batch,
	const TVector<uint32_t>& requested, const RHIMaterialPtr& depthSource)
{
#if defined(SAILOR_WEBGPU)
	// A depth-only pipeline samples the source material's own views.
	if (depthSource)
	{
		batch.m_textureBindings = depthSource->GetBindings();
		return batch.m_textureBindings.IsValid();
	}
#endif
	bool current = false;
	batch.m_textureBindings = GetTextureBindingSet(cache, requested, frame, batch.m_supportedMeshesPerBatch, current);
	return current;
}

RHIShaderBindingSetPtr Details::GetTextureBindingSet(
	TextureBindingCache& textureBindingCache,
	const TVector<uint32_t>& requestedTextures,
	uint64_t frame,
	uint32_t& outSupportedMeshesPerBatch,
	bool& outCurrent)
{
	outCurrent = false;
	auto textureImporter = App::GetSubmodule<TextureImporter>();
	if (!textureImporter)
	{
		outSupportedMeshesPerBatch = 1;
		return nullptr;
	}

	auto globalTextureSet = textureImporter->GetTextureSamplersBindingSet();

#if defined(__APPLE__)
	TextureBindingCacheKey key(requestedTextures);
	const uint64_t currentSourceDescriptorRevision = globalTextureSet ? globalTextureSet->GetDescriptorRevision() : 0;
	TextureBindingCacheEntry* cachedEntry = nullptr;
	textureBindingCache.Find(key, cachedEntry);

	if (cachedEntry && Details::CanReuseRenderSceneTextureBindings(
		cachedEntry->m_sourceDescriptorRevision,
		currentSourceDescriptorRevision,
		cachedEntry->m_textureBindings.IsValid()))
	{
		cachedEntry->m_lastUsedFrame = frame;
#ifdef _DEBUG
		if (cachedEntry->m_textureBindings)
		{
			const auto shaderBinding = cachedEntry->m_textureBindings->GetOrAddShaderBinding("textureSamplers"_h);
			const uint32_t actualTextureCount = static_cast<uint32_t>(shaderBinding->GetTextureBindings().Num());
			const uint32_t actualLayoutCount = shaderBinding->GetLayout().m_arrayCount;
			check(actualTextureCount == cachedEntry->m_textureSetSize);
			check(actualLayoutCount == cachedEntry->m_textureSetSize);
		}
#endif
		outSupportedMeshesPerBatch = (std::max)(1u, MaxTextureSlotsPerBatch / (std::max)(1u, cachedEntry->m_textureSetSize));
		outCurrent = true;
		return cachedEntry->m_textureBindings;
	}

	auto& driver = App::GetSubmodule<RHI::Renderer>()->GetDriver();
	const auto sourceSnapshot = textureImporter->GetTextureSamplersSnapshot(requestedTextures);
	TVector<uint64_t> currentSlotRevisions;
	currentSlotRevisions.Reserve(sourceSnapshot.m_slots.Num());
	for (const auto& slot : sourceSnapshot.m_slots)
	{
		currentSlotRevisions.Emplace(slot.m_contentRevision);
	}

	if (cachedEntry && Details::CanReuseRenderSceneTextureBindings(
		cachedEntry->m_sourceDescriptorRevision,
		sourceSnapshot.m_descriptorRevision,
		cachedEntry->m_textureBindings.IsValid(),
		&cachedEntry->m_sourceSlotRevisions,
		&currentSlotRevisions))
	{
		cachedEntry->m_sourceDescriptorRevision = sourceSnapshot.m_descriptorRevision;
		cachedEntry->m_lastUsedFrame = frame;
		outSupportedMeshesPerBatch = (std::max)(1u, MaxTextureSlotsPerBatch / (std::max)(1u, cachedEntry->m_textureSetSize));
		outCurrent = true;
		return cachedEntry->m_textureBindings;
	}

	auto getFallbackBindings = [&]() -> RHIShaderBindingSetPtr
		{
			if (cachedEntry)
			{
				cachedEntry->m_lastUsedFrame = frame;
				outSupportedMeshesPerBatch = (std::max)(1u, MaxTextureSlotsPerBatch / (std::max)(1u, cachedEntry->m_textureSetSize));
				return cachedEntry->m_textureBindings;
			}

			outSupportedMeshesPerBatch = 1u;
			return nullptr;
		};

	RHITexturePtr defaultTexture = driver->GetDefaultTexture();
	TVector<RHITexturePtr> localTextures{ defaultTexture };
	TVector<uint32_t> globalToLocal =
		Details::BuildDenseTextureRemap(requestedTextures);
	globalToLocal.Resize(TextureImporter::MaxTexturesInScene);

	for (const auto& slot : sourceSnapshot.m_slots)
	{
		if (slot.m_index != 0u)
		{
			localTextures.Add(slot.m_texture.IsValid() ?
				slot.m_texture :
				defaultTexture);
		}
	}
	const uint32_t denseTextureCount =
		static_cast<uint32_t>(localTextures.Num());

	RHIShaderBindingSetPtr localTextureSet = driver->CreateShaderBindings();
	const size_t remapBufferSize =
		globalToLocal.Num() * sizeof(uint32_t);
	RHI::RHIBufferPtr remapBuffer = driver->CreateBuffer(
		remapBufferSize,
		RHI::EBufferUsageBit::StorageBuffer_Bit,
		RHI::EMemoryPropertyBit::HostVisible |
			RHI::EMemoryPropertyBit::HostCoherent);
	if (!remapBuffer || !remapBuffer->GetPointer())
	{
		return getFallbackBindings();
	}
	memcpy(remapBuffer->GetPointer(), globalToLocal.GetData(), remapBufferSize);

	if (!driver->AddBufferToShaderBindings(
		localTextureSet,
		remapBuffer,
		"textureSamplerRemap"_h,
		0))
	{
		return getFallbackBindings();
	}
	if (!driver->AddSamplerToShaderBindings(
		localTextureSet,
		"textureSamplers"_h,
		localTextures,
		1,
		true,
		denseTextureCount))
	{
		return getFallbackBindings();
	}
	localTextureSet->RecalculateCompatibility();

#if defined(SAILOR_BUILD_WITH_VULKAN)
	if (!localTextureSet->m_vulkan.m_descriptorSet || !localTextureSet->m_vulkan.m_descriptorSet->IsCompiled())
	{
		return getFallbackBindings();
	}
#endif

#ifdef _DEBUG
	if (const auto localBinding = localTextureSet->GetOrAddShaderBinding("textureSamplers"_h))
	{
		const uint32_t actualTextureCount = static_cast<uint32_t>(localBinding->GetTextureBindings().Num());
		const uint32_t actualLayoutCount = localBinding->GetLayout().m_arrayCount;
		check(actualTextureCount == denseTextureCount);
		check(actualLayoutCount == denseTextureCount);
	}
#endif

	if (!cachedEntry)
	{
		key.Materialize();
	}
	auto& entry = cachedEntry ? *cachedEntry : textureBindingCache[key];
	entry.m_textureBindings = localTextureSet;
	entry.m_textureRemapBuffer = remapBuffer;
	entry.m_textureSetSize = denseTextureCount;
	entry.m_lastUsedFrame = frame;
	entry.m_sourceDescriptorRevision = sourceSnapshot.m_descriptorRevision;
	entry.m_sourceSlotRevisions = std::move(currentSlotRevisions);

	outSupportedMeshesPerBatch = (std::max)(1u, MaxTextureSlotsPerBatch / (std::max)(1u, entry.m_textureSetSize));
	outCurrent = true;
	return entry.m_textureBindings;
#else
	outSupportedMeshesPerBatch = (std::numeric_limits<uint32_t>::max)();
	outCurrent = globalTextureSet.IsValid();
	return globalTextureSet;
#endif
}

TextureBindingGroups Details::BuildTextureBindingGroups(const TVector<TVector<uint32_t>>& requests)
{
	auto normalize = [](TVector<uint32_t>& textures)
	{
		textures.Add(0u);
		std::sort(textures.begin(), textures.end());
		size_t count = 0u;
		for (uint32_t texture : textures)
		{
			if (count == 0u || textures[count - 1u] != texture)
			{
				textures[count++] = texture;
			}
		}
		textures.Resize(count);
	};
	TVector<uint32_t> allTextures;
	for (const auto& request : requests)
	{
		for (uint32_t texture : request)
		{
			allTextures.Add(texture);
		}
	}
	normalize(allTextures);
	const size_t targetSize = (std::min)(size_t(MaxTextureSlotsPerBatch),
		(std::max)(size_t(2u), static_cast<size_t>(std::ceil(std::sqrt(double(allTextures.Num()))))));
	TextureBindingGroups result;
	TVector<uint32_t> merged;
	for (const auto& request : requests)
	{
		uint32_t bestGroup = static_cast<uint32_t>(result.m_textures.Num());
		size_t bestAdded = (std::numeric_limits<size_t>::max)();
		for (uint32_t groupIndex = 0u; groupIndex < result.m_textures.Num(); ++groupIndex)
		{
			const auto& group = result.m_textures[groupIndex];
			merged = group;
			for (uint32_t texture : request)
			{
				merged.Add(texture);
			}
			normalize(merged);
			const size_t added = merged.Num() - group.Num();
			if ((merged.Num() <= targetSize || added == 0u) && added < bestAdded)
			{
				bestGroup = groupIndex;
				bestAdded = added;
				if (added == 0u)
				{
					break;
				}
			}
		}
		if (bestGroup == result.m_textures.Num())
		{
			result.m_textures.Add(request);
		}
		else
		{
			for (uint32_t texture : request)
			{
				result.m_textures[bestGroup].Add(texture);
			}
		}
		normalize(result.m_textures[bestGroup]);
		result.m_requestGroups.Add(bestGroup);
	}
	return result;
}

void Details::ApplyTextureBindingGroups(TextureBindingCache& cache,
	TextureBindingGroupingCache& groupingCache, TVector<RHI::PackedDrawGroup>& draws, uint64_t frame)
{
#if defined(__APPLE__)
	TMap<const RHIShaderBindingSet*, uint32_t> sourceIndices;
	TVector<RHIShaderBindingSetPtr> sources;
	for (const auto& draw : draws)
	{
		const auto& bindings = draw.m_batch.m_textureBindings;
		if (bindings && sourceIndices.Insert(bindings.GetRawPtr(), static_cast<uint32_t>(sources.Num())))
		{
			sources.Add(bindings);
		}
	}
	if (sources.Num() <= 1u)
	{
		return;
	}
	if (groupingCache.m_sources != sources)
	{
		TVector<TVector<uint32_t>> requests(sources.Num());
		uint32_t found = 0u;
		for (const auto& entry : cache)
		{
			const uint32_t* index = nullptr;
			if (sourceIndices.Find(entry.Second()->m_textureBindings.GetRawPtr(), index))
			{
				requests[*index] = entry.First().GetTextures();
				++found;
			}
		}
		if (found != sources.Num())
		{
			return;
		}
		groupingCache.m_sources = std::move(sources);
		groupingCache.m_plan = BuildTextureBindingGroups(requests);
	}
	const auto& plan = groupingCache.m_plan;
	TVector<RHIShaderBindingSetPtr> bindings(plan.m_textures.Num());
	TVector<uint32_t> limits(plan.m_textures.Num());
	for (uint32_t index = 0u; index < plan.m_textures.Num(); ++index)
	{
		bool current = false;
		bindings[index] = GetTextureBindingSet(cache, plan.m_textures[index], frame, limits[index], current);
	}
	for (auto& draw : draws)
	{
		const uint32_t* source = nullptr;
		if (sourceIndices.Find(draw.m_batch.m_textureBindings.GetRawPtr(), source))
		{
			const uint32_t group = plan.m_requestGroups[*source];
			if (bindings[group])
			{
				draw.m_batch.m_textureBindings = bindings[group];
				draw.m_batch.m_supportedMeshesPerBatch = limits[group];
			}
		}
	}
#endif
}

void Details::EvictTextureBindingCache(
	TextureBindingCache& textureBindingCache,
	uint64_t frame)
{
	TVector<TextureBindingCacheKey> expiredEntries;

	for (const auto& entry : textureBindingCache)
	{
		if (frame > entry.Second()->m_lastUsedFrame && frame - entry.Second()->m_lastUsedFrame > MaxTextureBindingCacheUnusedFrames)
		{
			expiredEntries.Add(entry.First());
		}
	}

	for (const auto& key : expiredEntries)
	{
		textureBindingCache.Remove(key);
	}
}

Tasks::TaskPtr<void, void> RenderSceneNode::Prepare(RHI::RHIFrameGraphPtr frameGraph, RHI::RHISceneViewSnapshot& sceneView)
{
	SAILOR_PROFILE_FUNCTION();

	const size_t QueueTagHash = HashString(GetString("Tag"_h));
	const bool bBackToFront = GetSortingOrder() == RHI::ESortingOrder::BackToFront;
	std::string_view virtualizeInstancePayloadsSetting;
	const bool bVirtualizeInstancePayloads =
		!TryGetString("VirtualizeInstancePayloads"_h, virtualizeInstancePayloadsSetting) ||
		virtualizeInstancePayloadsSetting != "false";

	auto res = Tasks::CreateTask("Prepare RenderSceneNode"_h,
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
			auto& orderedDrawItems = submissionResources->m_orderedDrawItems;

			const bool bUsesPagedArenas = bVirtualizeInstancePayloads && !bBackToFront;
			std::string_view cullSetting;
			const bool bCullSubmeshes = !bBackToFront && sceneViewSnapshot.m_camera &&
				TryGetString("CullSubmeshes"_h, cullSetting) && cullSetting == "true";
			const uint32_t cacheOptions = (bUsesPagedArenas ? 1u : 0u) | (bBackToFront ? 2u : 0u) |
				(bCullSubmeshes ? 4u : 0u);
			auto* textureImporter = App::GetSubmodule<TextureImporter>();
			const auto textures = textureImporter ? textureImporter->GetTextureSamplersBindingSet() : RHIShaderBindingSetPtr{};
			const uint64_t textureRevision = textures ? textures->GetDescriptorRevision() : 0ull;
			if (submissionResources->m_preparedDrawCache.Matches(
				sceneViewSnapshot, QueueTagHash, cacheOptions, textures, textureRevision))
			{
				packet.m_metrics = {};
				return;
			}
			packet.Reset();
			orderedDrawItems.Clear(false);
			submissionResources->m_bPacketComplete = true;
			syncSharedResources.Lock();
			if (bUsesPagedArenas)
			{
				BuildStableArenas(sceneViewSnapshot, *submissionResources, preparedMaterials, QueueTagHash);
			}
			Details::EvictTextureBindingCache(m_textureBindingCache, sceneViewSnapshot.m_frame);
			m_pagedArenaCache.Evict(sceneViewSnapshot.m_frame);
			BuildVisiblePacket(sceneViewSnapshot, *submissionResources, preparedMaterials, QueueTagHash,
				bUsesPagedArenas, bBackToFront, bCullSubmeshes);
			syncSharedResources.Unlock();

			if (bBackToFront)
			{
				orderedDrawItems.Sort([](const OrderedDrawItem& lhs, const OrderedDrawItem& rhs)
					{
						if (lhs.m_cameraDepth != rhs.m_cameraDepth)
						{
							return lhs.m_cameraDepth > rhs.m_cameraDepth;
						}

						if (lhs.m_staticMeshEcs != rhs.m_staticMeshEcs)
						{
							return lhs.m_staticMeshEcs < rhs.m_staticMeshEcs;
						}

						return lhs.m_meshIndex < rhs.m_meshIndex;
					});
				for (auto& item : orderedDrawItems)
				{
					packet.Add(std::move(item.m_batch), item.m_mesh, item.m_instanceData);
				}
				packet.Finalize(true);
			}
			else
			{
				packet.Finalize(false);
			}
			syncSharedResources.Lock();
			Details::ApplyTextureBindingGroups(m_textureBindingCache, m_textureBindingGroupingCache,
				packet.m_groups, sceneViewSnapshot.m_frame);
			syncSharedResources.Unlock();
			orderedDrawItems.Clear(false);
			submissionResources->m_preparedDrawCache.Capture(sceneViewSnapshot, QueueTagHash,
				cacheOptions, textures, textureRevision, submissionResources->m_bPacketComplete);
		}, EThreadType::RHI);

	return res;
}

void RenderSceneNode::BuildStableArenas(const RHISceneViewSnapshot& sceneView,
	SubmissionResources& resources, RHIMaterialPreparationCache& preparedMaterials, size_t queueTagHash)
{
	SAILOR_PROFILE_SCOPE("Build main stable arenas");
	auto& packet = resources.m_packet;
	const uint64_t materialSubmissionId = sceneView.m_submissionContext->GetSubmissionId();
	RHIPackedDrawSceneState sceneState{ sceneView.m_sceneVersions,
		sceneView.m_previousMotionFrame ? sceneView.m_previousMotionFrame->m_sceneVersions : nullptr };
	HashCombine(sceneState.m_configurationRevision, queueTagHash, sceneView.m_submissionContext->GetMaterialRevision());
	for (const EMobilityType mobility : { EMobilityType::Static, EMobilityType::Stationary })
	{
		const size_t arenaPayloadIndex = TPackedDrawPacket<PerInstanceData>::ToSegmentIndex(mobility);
		size_t payloadRevision = size_t(Fnv1aOffsetBasis);
		HashCombine(payloadRevision, arenaPayloadIndex, queueTagHash,
			sceneView.m_submissionContext->GetMaterialRevision(), sceneView.GetMobilityRevision(mobility));
		HashCombine(payloadRevision, sceneView.m_previousMotionFrame ?
			sceneView.m_previousMotionFrame->m_mobilityRevisions[static_cast<size_t>(mobility)] : 0ull);
		size_t arenaCacheSlot = size_t(Fnv1aOffsetBasis);
		HashCombine(arenaCacheSlot, 0u, arenaPayloadIndex);
		if (auto payload = m_pagedArenaCache.Find(arenaCacheSlot, payloadRevision, sceneView.m_frame, &sceneState))
		{
			packet.UseSharedArenaPayload(mobility, std::move(payload));
			continue;
		}
		m_arenaChanges.Gather(sceneState, m_pagedArenaCache.GetSceneState(arenaCacheSlot), mobility);
		m_pagedArenaCache.BeginUpdate(arenaCacheSlot, payloadRevision, sceneView.m_frame, sceneState);
		for (const auto& proxy : m_arenaChanges.m_removed)
			m_pagedArenaCache.RemoveRange(BuildPackedDrawRangeKey(proxy.m_handle, proxy.m_record->m_producerKey, proxy.m_resource));
		auto& rangeInstances = resources.m_arenaRangeInstances;
		auto& rangeStableKeys = resources.m_arenaRangeStableKeys;
		auto& rangeMaterialVersionRuns = resources.m_arenaRangeMaterialVersionRuns;
		bool bPayloadComplete = true;
		auto buildRange = [&](const RHIVisibleSceneProxy& proxy)
		{
			const auto* source = proxy.GetSource();
			const uint64_t rangeKey =
				BuildPackedDrawRangeKey(proxy.m_handle, proxy.m_record->m_producerKey, proxy.m_resource);
			size_t rangeRevision = proxy.m_resource->m_mainRevision;
			HashCombine(rangeRevision,
				queueTagHash,
				proxy.GetContentRevision(),
				std::hash<glm::mat4>{}(proxy.GetWorldMatrix()),
				proxy.GetSkeletonOffset(), proxy.GetReflectionProbeIndex());
			HashMotionHistory(rangeRevision, sceneView, proxy);
			HashCombine(rangeRevision, proxy.m_record->m_materialRevision, proxy.m_record->m_renderFlags);
			for (const auto& material : source->GetMaterials())
			{
				const auto version = material ?
					material->GetVersionForSubmission(materialSubmissionId) :
					RHIMaterialVersionPtr{};
				HashCombine(rangeRevision, version ? version->GetVersionId() : 0ull);
			}
			for (const auto& group : source->m_instancedGroups)
			{
				for (const auto& material : group.m_materials)
				{
					const auto version = material ?
						material->GetVersionForSubmission(materialSubmissionId) :
						RHIMaterialVersionPtr{};
					HashCombine(rangeRevision, version ? version->GetVersionId() : 0ull);
				}
			}
			if (m_pagedArenaCache.TryReuseRange(rangeKey, rangeRevision))
			{
				return;
			}

			rangeInstances.Clear(false);
			rangeStableKeys.Clear(false);
			rangeMaterialVersionRuns.Clear(false);
			bool bRangeComplete = true;

			for (size_t meshIndex = 0u; meshIndex < source->m_meshes.Num(); ++meshIndex)
			{
				if (meshIndex >= source->GetMaterials().Num())
				{
					break;
				}
				const auto& material = source->GetMaterials()[meshIndex];
				const auto& mesh = source->m_meshes[meshIndex];
				const bool bRelevantMaterial =
					IsMaterialInRenderQueue(material, queueTagHash);
				if (!bRelevantMaterial)
				{
					continue;
				}
				RHIBatch batch;
				if (!TryPrepareBatch(material, mesh, preparedMaterials, batch))
				{
					bRangeComplete = false;
					continue;
				}

				const auto& preparedMaterial = preparedMaterials.Get(material);
				auto data = MakeInstanceData(
					sceneView, proxy, *mesh, preparedMaterial, meshIndex);
				rangeInstances.Add(std::move(data));
				rangeStableKeys.Add(BuildPackedDrawStableKey(
					proxy.m_handle, proxy.m_record->m_producerKey, 0u, static_cast<uint32_t>(meshIndex), 0u));
				AppendPackedDrawArenaMaterialVersion(rangeMaterialVersionRuns, batch.m_materialVersion);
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
					const auto& material = group.m_materials[meshIndex];
					const auto& mesh = group.m_meshes[meshIndex];
					const bool bRelevantMaterial =
						IsMaterialInRenderQueue(material, queueTagHash);
					if (!bRelevantMaterial)
					{
						continue;
					}
					RHIBatch batch;
					if (!TryPrepareBatch(material, mesh, preparedMaterials, batch))
					{
						bRangeComplete = false;
						continue;
					}

					const auto& preparedMaterial = preparedMaterials.Get(material);
					for (size_t instanceIndex = 0u; instanceIndex < group.m_instanceTransforms.Num();
						++instanceIndex)
					{
						auto data = MakeInstanceData(
							sceneView, proxy, *mesh, preparedMaterial, meshIndex, &group, instanceIndex);
						rangeInstances.Add(std::move(data));
						rangeStableKeys.Add(BuildPackedDrawStableKey(proxy.m_handle,
							proxy.m_record->m_producerKey,
							static_cast<uint32_t>(groupIndex + 1u),
							static_cast<uint32_t>(meshIndex),
							static_cast<uint32_t>(instanceIndex)));
						AppendPackedDrawArenaMaterialVersion(
							rangeMaterialVersionRuns, batch.m_materialVersion);
					}
				}
			}

			if (!m_pagedArenaCache.ReplaceRange(rangeKey,
					rangeRevision,
					rangeInstances,
					rangeStableKeys,
					&rangeMaterialVersionRuns))
			{
				bRangeComplete = false;
			}
			bPayloadComplete &= bRangeComplete;
		};
		for (const auto& proxy : m_arenaChanges.m_updated) buildRange(proxy);
		m_arenaChanges.Clear();

		auto arenaPayload = m_pagedArenaCache.EndUpdate(bPayloadComplete);
		resources.m_bPacketComplete &= bPayloadComplete;
		packet.UseSharedArenaPayload(mobility, std::move(arenaPayload));
		rangeInstances.Clear(false);
		rangeStableKeys.Clear(false);
		rangeMaterialVersionRuns.Clear(false);
	}
}

void RenderSceneNode::BuildVisiblePacket(const RHISceneViewSnapshot& sceneView,
	SubmissionResources& resources, RHIMaterialPreparationCache& preparedMaterials, size_t queueTagHash,
	bool bUsesPagedArenas, bool bBackToFront, bool bCullSubmeshes)
{
	auto& packet = resources.m_packet;
	auto& orderedDrawItems = resources.m_orderedDrawItems;
	SAILOR_PROFILE_SCOPE("Build visible main packet");

	// Cull rigid parts of large visible proxies without changing the persistent arena.
	Math::Frustum frustum;
	if (bCullSubmeshes)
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
		const bool bCullRigid = bCullSubmeshes &&
			proxy.GetSkeletonOffset() == (std::numeric_limits<uint32_t>::max)();
		const EMobilityType payloadMobility = bBackToFront ?
			EMobilityType::Dynamic : proxy.GetMobility();
		const bool bArenaView = bUsesPagedArenas &&
			(payloadMobility == EMobilityType::Static || payloadMobility == EMobilityType::Stationary);
		for (size_t i = 0; i < source->m_meshes.Num(); i++)
		{
			const bool bHasMaterial = source->GetMaterials().Num() > i;
			if (!bHasMaterial)
			{
				break;
			}

			const auto& material = source->GetMaterials()[i];

			const bool bRelevantMaterial = IsMaterialInRenderQueue(material, queueTagHash);
			if (!bRelevantMaterial)
			{
				continue;
			}
			const auto& mesh = sceneView.ResolveMesh(proxy, i);
			if (mesh && mesh->m_indexCount == 0u)
			{
				continue;
			}
			const bool bCullPart = bCullRigid && !material->GetRenderState().IsRequiredCustomDepthShader();
			if (bCullPart && mesh && source->m_meshes.Num() > 1u && mesh->m_bounds.IsValid())
			{
				auto bounds = mesh->m_bounds;
				bounds.Apply(proxy.ResolveMeshWorldMatrix(i));
				if (!frustum.OverlapsAABB(bounds))
				{
					continue;
				}
			}
			RHIBatch batch;
			if (!TryPrepareBatch(material, mesh, preparedMaterials, batch))
			{
				resources.m_bPacketComplete = false;
				continue;
			}

			resources.m_bPacketComplete &= Details::BindBatchTextures(m_textureBindingCache, sceneView.m_frame,
				batch, source->m_materialTextureSamplers, i);
			if (!batch.m_textureBindings)
			{
				continue;
			}
			const uint64_t stableKey = BuildPackedDrawStableKey(
				proxy.m_handle,
				proxy.m_record->m_producerKey,
				0u,
				static_cast<uint32_t>(i),
				0u);
			if (bArenaView)
			{
				resources.m_bPacketComplete &= packet.AddArenaView(
					std::move(batch),
					mesh,
					BuildPackedDrawRangeKey(
						proxy.m_handle,
						proxy.m_record->m_producerKey,
						proxy.m_resource),
					stableKey,
					payloadMobility,
					bCullPart ? &frustum : nullptr);
				continue;
			}

			const auto& preparedMaterial = preparedMaterials.Get(material);
			auto data = MakeInstanceData(
				sceneView, proxy, *mesh, preparedMaterial, i);

			if (bBackToFront)
			{
				const glm::vec4 worldCenter = data.model *
					glm::vec4(mesh->m_bounds.GetCenter(), 1.0f);
				const glm::vec4 viewCenter = sceneView.m_camera->GetViewMatrix() *
					worldCenter;

				OrderedDrawItem item;
				item.m_batch = std::move(batch);
				item.m_mesh = mesh;
				item.m_instanceData = data;
				item.m_cameraDepth = std::isfinite(viewCenter.z) ?
					-viewCenter.z :
					-(std::numeric_limits<float>::max)();
				item.m_staticMeshEcs = proxy.m_record->m_producerKey;
				item.m_meshIndex = i;
				orderedDrawItems.Emplace(std::move(item));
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

				const auto& sourceMesh = group.m_meshes[meshIndex];
				const auto& material = group.m_materials[meshIndex];
				const bool bRelevantMaterial = IsMaterialInRenderQueue(material, queueTagHash);
				if (!bRelevantMaterial)
				{
					continue;
				}
				RHIBatch batchTemplate;
				if (!TryPrepareBatch(material, sourceMesh, preparedMaterials, batchTemplate))
				{
					resources.m_bPacketComplete = false;
					continue;
				}

				const auto& preparedMaterial = preparedMaterials.Get(material);

				resources.m_bPacketComplete &= Details::BindBatchTextures(m_textureBindingCache, sceneView.m_frame,
					batchTemplate, group.m_materialTextureSamplers, meshIndex);
				if (!batchTemplate.m_textureBindings)
				{
					continue;
				}

				const bool bCullPart = bCullRigid && !material->GetRenderState().IsRequiredCustomDepthShader();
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
					if (bCullPart && mesh->m_bounds.IsValid())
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
					RHI::RHIBatch batch = batchTemplate;
					batch.m_mesh = mesh;
					if (bArenaView)
					{
						resources.m_bPacketComplete &= packet.AddArenaView(
							std::move(batch),
							mesh,
							BuildPackedDrawRangeKey(
								proxy.m_handle,
								proxy.m_record->m_producerKey,
								proxy.m_resource),
							stableKey,
							payloadMobility,
							bCullPart ? &frustum : nullptr);
						continue;
					}

					auto data = MakeInstanceData(
						sceneView, proxy, *mesh, preparedMaterial, meshIndex, &group, instanceIndex);

					if (bBackToFront)
					{
						const glm::vec4 worldCenter = data.model *
							glm::vec4(mesh->m_bounds.GetCenter(), 1.0f);
						const glm::vec4 viewCenter = sceneView.m_camera->GetViewMatrix() *
							worldCenter;

						OrderedDrawItem item;
						item.m_batch = std::move(batch);
						item.m_mesh = mesh;
						item.m_instanceData = data;
						item.m_cameraDepth = std::isfinite(viewCenter.z) ?
							-viewCenter.z :
							-(std::numeric_limits<float>::max)();
						item.m_staticMeshEcs = proxy.m_record->m_producerKey;
						item.m_meshIndex = source->m_meshes.Num() + instanceIndex;
						HashCombine(item.m_meshIndex, groupIndex, meshIndex);
						orderedDrawItems.Emplace(std::move(item));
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

void RenderSceneNode::Process(RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandList, const RHI::RHISceneViewSnapshot& sceneView)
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
	if (resources->m_packet.GetNumInstances() == 0u)
	{
		return;
	}

	auto& driver = App::GetSubmodule<RHI::Renderer>()->GetDriver();
	auto commands = App::GetSubmodule<RHI::Renderer>()->GetDriverCommands();
	auto colorAttachment = GetTargetAttachment("color"_h, frameGraph.GetRawPtr());
	auto colorSurface = GetRHIResource("color"_h, frameGraph.GetRawPtr()).DynamicCast<RHI::RHISurface>();
	const auto resolveAuxiliaryOutput = [&](StringHash name)
	{
		auto target = GetTargetAttachment(name, frameGraph.GetRawPtr());
		auto surface = GetRHIResource(name, frameGraph.GetRawPtr()).DynamicCast<RHI::RHISurface>();
		RHITexturePtr resolve;
		if (colorSurface && !colorSurface->NeedsResolve() && surface)
		{
			target = surface->GetResolved();
		}
		else if (surface)
		{
			if (!surface->NeedsResolve())
			{
				if (const auto prepared = frameGraph->ResolveResource(target).DynamicCast<RHI::RHISurface>())
				{
					surface = prepared;
				}
			}
			if (surface->NeedsResolve())
			{
				target = surface->GetTarget();
				resolve = surface->GetResolved();
			}
		}
		return std::pair{ target, resolve };
	};
	const auto [motionAttachment, motionResolve] = resolveAuxiliaryOutput("motionVectors"_h);
	// Locations 1 through 3 hold motion, SSLR surface data, and specular IBL.
	const auto [reflectionAttachment, reflectionResolve] = motionAttachment ?
		resolveAuxiliaryOutput("reflectionSurface"_h) : std::pair<RHITexturePtr, RHITexturePtr>{};
	const auto [reflectionFallbackAttachment, reflectionFallbackResolve] = reflectionAttachment ?
		resolveAuxiliaryOutput("reflectionFallback"_h) : std::pair<RHITexturePtr, RHITexturePtr>{};
	if (motionAttachment)
	{
		UploadMotionData(transferCommandList, sceneView, frameGraph->GetSceneRenderExtent());
	}
	auto depthResource = GetRHIResource("depthStencil"_h, frameGraph.GetRawPtr());
	if (!depthResource) depthResource = frameGraph->GetResource("DepthBuffer"_h);
	const auto depthSurface = depthResource.DynamicCast<RHISurface>();
	RHITexturePtr depthAttachment = depthSurface ? depthSurface->GetResolved() : depthResource.DynamicCast<RHITexture>();
	RHITexturePtr depthResolve;
	if (depthSurface && depthSurface->NeedsResolve() && (!colorSurface || colorSurface->NeedsResolve()))
	{
		depthResolve = depthAttachment;
		depthAttachment = depthSurface->GetTarget();
	}
	if (!colorAttachment || !depthAttachment)
	{
		return;
	}

	RHI::RHITexturePtr transmissionFramebuffer = GetResolvedAttachment("transmissionFramebuffer"_h, frameGraph.GetRawPtr());
	RHI::RHITexturePtr sceneDepth = GetResolvedAttachment("sceneDepth"_h, frameGraph.GetRawPtr());
	RHI::RHITexturePtr sampledSceneDepth = GetSampledAttachment("sceneDepth"_h, frameGraph.GetRawPtr());
	RHI::RHITexturePtr globalIlluminationProbeCellIndicesTexture =
		GetResolvedAttachment("globalIlluminationProbeCellIndicesSampler"_h, frameGraph.GetRawPtr());
	const auto& contactSettings = frameGraph->GetCameraQualityProfile().m_contactShadows;
	RHITexturePtr contactDepth;
	bool bUseContactMask = false;
	if (contactSettings.m_strength > 0.0f)
	{
		contactDepth = frameGraph->GetCurrentLinearDepth(depthResolve ? depthResolve : depthAttachment);
		if (contactDepth)
		{
			const auto& mask = frameGraph->GetContactShadowMask();
			if (mask && mask == GetSampledAttachment("contactShadowMask"_h, frameGraph.GetRawPtr()))
			{
				contactDepth = mask;
				bUseContactMask = true;
			}
			commands->ImageMemoryBarrier(commandList, contactDepth, RHI::EImageLayout::ShaderReadOnlyOptimal);
		}
	}
	if (transmissionFramebuffer)
	{
		commands->ImageMemoryBarrier(commandList, transmissionFramebuffer, RHI::EImageLayout::ShaderReadOnlyOptimal);
	}
	if (sceneDepth)
	{
		commands->ImageMemoryBarrier(commandList, sceneDepth, RHI::EImageLayout::ShaderReadOnlyOptimal);
	}
	if (globalIlluminationProbeCellIndicesTexture)
	{
		commands->ImageMemoryBarrier(
			commandList,
			globalIlluminationProbeCellIndicesTexture,
			RHI::EImageLayout::ShaderReadOnlyOptimal);
	}
	std::string_view gpuCullingSetting;
	TryGetString("GPUCulling"_h, gpuCullingSetting);
	const bool bGpuCullingRequested = gpuCullingSetting == "true" && driver->SupportsIndirectFirstInstance();
	std::string_view occlusionCullingSetting;
	TryGetString("OcclusionCulling"_h, occlusionCullingSetting);
	const bool bOcclusionCullingRequested =
		bGpuCullingRequested && occlusionCullingSetting == "true";
	const uint32_t numInstances = resources->m_packet.GetNumStorageInstances();
	const uint32_t numInstanceIndices = resources->m_packet.GetNumDrawInstances();
	const size_t numAllocatedInstanceIndices =
		static_cast<size_t>(numInstanceIndices) * (bGpuCullingRequested ? 2u : 1u);
	if (!resources->m_perInstanceData ||
		resources->m_sizePerInstanceData < sizeof(PerInstanceData) * numInstances ||
		resources->m_sizeInstanceIndices < sizeof(uint32_t) * numAllocatedInstanceIndices)
	{
		resources->m_perInstanceData = driver->CreateShaderBindings();
		driver->AddSsboToShaderBindings(
			resources->m_perInstanceData,
			"data"_h,
			sizeof(PerInstanceData),
			numInstances,
			0u);
		driver->AddSsboToShaderBindings(
			resources->m_perInstanceData,
			"indices"_h,
			sizeof(uint32_t),
			numAllocatedInstanceIndices,
			1u);
		resources->m_contactShadows.reset();
		resources->m_sizePerInstanceData = sizeof(PerInstanceData) * numInstances;
		resources->m_sizeInstanceIndices =
			sizeof(uint32_t) * numAllocatedInstanceIndices;
	}

	// Pass inputs live with the instance data; lighting remains shared by the view.
	const auto bindPassTexture = [&](StringHash name, RHITexturePtr texture, uint32_t binding)
	{
		if (!texture) texture = driver->GetDefaultTexture();
		return GetBoundTexture(resources->m_perInstanceData, name) == texture ||
			driver->AddSamplerToShaderBindings(resources->m_perInstanceData, name, texture, binding);
	};
	if (!bindPassTexture("g_transmissionFramebufferSampler"_h, transmissionFramebuffer, 2u) ||
		!bindPassTexture("g_sceneDepthSampler"_h, sampledSceneDepth, 3u) ||
		!bindPassTexture("g_globalIlluminationProbeCellIndicesSampler"_h, globalIlluminationProbeCellIndicesTexture, 4u) ||
		!bindPassTexture("g_contactShadowDepth"_h, contactDepth, 5u))
	{
		return;
	}

	const ContactShadowParameters contact{ contactDepth ? contactSettings.m_strength : 0.0f,
		contactSettings.m_distance, contactSettings.m_rayLength, contactSettings.m_steps,
		contactSettings.m_thickness, contactSettings.m_bias, bUseContactMask ? 1u : 0u };
	if (resources->m_contactShadows != contact)
	{
		auto binding = resources->m_perInstanceData->GetOrAddShaderBinding("contactShadows"_h);
		if (!binding->IsBind())
		{
			binding = driver->AddBufferToShaderBindings(resources->m_perInstanceData, "contactShadows"_h,
				sizeof(ContactShadowParameters), 6u, EShaderBindingType::UniformBuffer);
			if (!binding)
			{
				return;
			}
		}
		commands->UpdateShaderBinding(transferCommandList, binding, &contact, sizeof(contact));
		resources->m_contactShadows = contact;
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

	bool bGpuCullingEnabled = bGpuCullingRequested;
	if (bGpuCullingEnabled && !m_pComputeMeshCullingShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/ComputeMeshCulling.shader"))
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(
				shaderInfo->GetFileId(),
				m_pComputeMeshCullingShader,
				{ "OCCLUSION_CULLING" });
		}
	}

	RHIShaderPtr cullingShader;
	RHITexturePtr depthHighZ;
	if (bGpuCullingEnabled && m_pComputeMeshCullingShader && m_pComputeMeshCullingShader->IsReady())
	{
		depthHighZ = GetResolvedAttachment("depthHighZ"_h, frameGraph.GetRawPtr());
		if (depthHighZ)
		{
			if (!resources->m_computeMeshCullingBindings ||
				resources->m_cullingDepthHighZ != depthHighZ)
			{
				resources->m_computeMeshCullingBindings = driver->CreateShaderBindings();
				driver->AddSamplerToShaderBindings(
					resources->m_computeMeshCullingBindings,
					"depthHighZ"_h,
					depthHighZ,
					0u);
				resources->m_cullingDepthHighZ = depthHighZ;
			}
#ifdef _DEBUG
			cullingShader = m_pComputeMeshCullingShader->GetComputeShaderRHI();
#else
			cullingShader = m_pComputeMeshCullingShader->GetComputeShaderRHI();
#endif
		}
	}

	const auto viewport = glm::ivec4(
		0,
		colorAttachment->GetExtent().y,
		colorAttachment->GetExtent().x,
		-colorAttachment->GetExtent().y);
	const auto scissors = glm::uvec4(0, 0, colorAttachment->GetExtent().x, colorAttachment->GetExtent().y);
	const auto collectShaderBindings = [&](
		const RHIBatch& batch,
		TVector<RHIShaderBindingSetPtr>& sets)
		{
			sets.Add(sceneView.m_frameBindings);
			sets.Add(sceneView.m_rhiLightsData);
			sets.Add(resources->m_perInstanceData);
			sets.Add(batch.GetMaterialBindings());
			sets.Add(batch.m_textureBindings);
			if (sceneView.m_boneMatrices)
			{
				sets.Add(sceneView.m_boneMatrices);
			}
		};

	commands->BeginDebugRegion(
		commandList,
		GetName().ToString() + " QueueTag:" + GetString("Tag"_h) + " Packed",
		DebugContext::Color_CmdGraphics);
	commands->ImageMemoryBarrier(commandList, colorAttachment, EImageLayout::ColorAttachmentOptimal);
	for (const auto& output : { motionAttachment, motionResolve, reflectionAttachment, reflectionResolve,
		reflectionFallbackAttachment, reflectionFallbackResolve })
	{
		if (output)
		{
			commands->ImageMemoryBarrier(commandList, output, EImageLayout::ColorAttachmentOptimal);
		}
	}
	if (colorSurface && colorSurface->NeedsResolve())
	{
		commands->ImageMemoryBarrier(
			commandList,
			colorSurface->GetResolved(),
			EImageLayout::ColorAttachmentOptimal);
	}
	const auto depthLayout = RHI::IsDepthStencilFormat(depthAttachment->GetFormat()) ?
		EImageLayout::DepthStencilAttachmentOptimal : EImageLayout::DepthAttachmentOptimal;
	commands->ImageMemoryBarrier(commandList, depthAttachment, depthLayout);
	if (depthResolve) commands->ImageMemoryBarrier(commandList, depthResolve, depthLayout);
	bool bRenderPassStarted = false;
	const auto beginRenderPass = [&]()
		{
			const glm::vec4 renderArea(
				0,
				0,
				colorAttachment->GetExtent().x,
				colorAttachment->GetExtent().y);
			auto& attachments = resources->m_renderPassColorAttachments;
			auto& resolves = resources->m_renderPassColorResolves;
			attachments.Clear(false);
			resolves.Clear(false);
			attachments.Add(colorAttachment);
			resolves.Add(colorSurface && colorSurface->NeedsResolve() ? colorSurface->GetResolved() : nullptr);
			if (motionAttachment)
			{
				attachments.Add(motionAttachment);
				resolves.Add(motionResolve);
			}
			if (reflectionAttachment)
			{
				attachments.Add(reflectionAttachment);
				resolves.Add(reflectionResolve);
			}
			if (reflectionFallbackAttachment)
			{
				attachments.Add(reflectionFallbackAttachment);
				resolves.Add(reflectionFallbackResolve);
			}
			bRenderPassStarted = commands->BeginRenderPass(commandList, attachments, resolves, depthAttachment, depthResolve, renderArea,
				glm::ivec2(0), false, glm::vec4(0), 0.0f, colorSurface ? colorSurface->NeedsResolve() : frameGraph->UsesMsaa(), true);
			return bRenderPassStarted;
		};

	auto& cullingBindings = resources->m_cullingDispatchBindings;
	cullingBindings.Clear(false);
	if (cullingShader)
	{
		cullingBindings = {
			resources->m_computeMeshCullingBindings,
			resources->m_perInstanceData,
			resources->m_cullingIndirectBufferBinding[0],
			sceneView.m_frameBindings };
	}
	const bool bCurrentDepthOcclusionEnabled =
		bOcclusionCullingRequested && cullingShader &&
		frameGraph->HasCurrentDepthPyramid(depthHighZ);
	if (bCurrentDepthOcclusionEnabled)
	{
		// Main-pass occlusion must execute on the graphics list after this frame's
		// depth pyramid. The flight upload list still completes before graphics.
		commands->ImageMemoryBarrierForComputeSampling(commandList, depthHighZ);
		m_drawCallStats = RHIRecordPackedDrawPacketWithCurrentDepthOcclusion(
			resources->m_packet,
			commandList,
			transferCommandList,
			collectShaderBindings,
			resources->m_perInstanceData,
			resources->m_indirectBuffers[0],
			viewport,
			scissors,
			glm::vec2(0.0f, 1.0f),
			cullingShader,
			&resources->m_cullingIndirectBufferBinding[0],
			cullingBindings,
			beginRenderPass);
	}
	else if (beginRenderPass())
	{
		m_drawCallStats = RHIRecordPackedDrawPacket(
			resources->m_packet,
			commandList,
			transferCommandList,
			collectShaderBindings,
			resources->m_perInstanceData,
			resources->m_indirectBuffers[0],
			viewport,
			scissors,
			glm::vec2(0.0f, 1.0f),
			cullingShader,
			&resources->m_cullingIndirectBufferBinding[0],
			cullingBindings);
	}

	if (bRenderPassStarted)
	{
#if defined(SAILOR_IOS)
		if (IOS::PlayerProfile::Enabled() && m_drawCallStats.m_numInstances &&
			HashString(GetString("Tag"_h)) == RenderQueue::OpaqueAndMasked)
		{
			IOS::PlayerProfile::opaque.Record(resources->m_packet);
		}
#endif
		commands->EndRenderPass(commandList);
	}
	commands->EndDebugRegion(commandList);
}

void RenderSceneNode::Clear()
{
#if defined(__APPLE__)
	m_textureBindingCache.Clear();
	m_textureBindingGroupingCache = {};
#endif
	m_pagedArenaCache.Clear();
}
