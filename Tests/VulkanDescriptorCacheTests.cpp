#include "GraphicsDriver/Vulkan/VulkanGraphicsDriver.h"
#include "GraphicsDriver/Vulkan/VulkanPipeline.h"
#include "GraphicsDriver/Vulkan/VulkanDevice.h"
#include "GraphicsDriver/Vulkan/VulkanShaderModule.h"
#include "FrameGraph/RenderSceneTextureCache.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "RHI/Material.h"
#include "RHI/Shader.h"
#include "RHI/Texture.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

using namespace Sailor;
using namespace Sailor::GraphicsDriver::Vulkan;

namespace
{
	class VulkanGraphicsDriverProbe final : public VulkanGraphicsDriver
	{
	public:
		using DescriptorCacheKey = CachedDescriptorSet;
		using ComputeCacheKey = ComputePipelineCacheKey;
		using GraphicsLayoutKey = GraphicsPipelineLayoutKey;
	};

	class VulkanDescriptorSetOwnershipProbe final : public VulkanDescriptorSet
	{
	public:
		using DescriptorPoolMemberType = decltype(m_descriptorPool);
		using DescriptorPoolPageMemberType = decltype(m_descriptorPoolPage);
	};

	class PushConstantStageProbe final : public VulkanShaderStage
	{
	public:
		explicit PushConstantStageProbe(TVector<VkPushConstantRange> ranges)
		{
			m_pushConstants = std::move(ranges);
		}
	};

	void Require(bool condition, std::string_view message)
	{
		if (!condition)
		{
			throw std::runtime_error(std::string(message));
		}
	}

	VulkanShaderStagePtr MakePushConstantStage(std::initializer_list<VkPushConstantRange> ranges)
	{
		return TRefPtr<PushConstantStageProbe>::Make(TVector<VkPushConstantRange>(ranges));
	}

	void TestShaderEntryPointIdentifiers()
	{
		auto first = VulkanShaderStagePtr::Make(VK_SHADER_STAGE_VERTEX_BIT, "main"_h, VulkanShaderModulePtr{});
		auto second = VulkanShaderStagePtr::Make(VK_SHADER_STAGE_FRAGMENT_BIT, "main"_h, VulkanShaderModulePtr{});
		Require(first->m_entryPointName == second->m_entryPointName &&
			first->m_entryPointName.ToString().data() == second->m_entryPointName.ToString().data(),
			"shader stages must share the registered entry-point name instead of copying text per stage");

		VulkanShaderStagePtr dynamic;
		{
			std::string source = "prefix:custom_entry:suffix";
			dynamic = VulkanShaderStagePtr::Make(VK_SHADER_STAGE_COMPUTE_BIT,
				StringHash::Runtime(std::string_view(source).substr(7, 12)), VulkanShaderModulePtr{});
		}
		Require(dynamic->m_entryPointName.ToString() == "custom_entry",
			"a dynamic entry point must own its registered text after the parser input is destroyed");
	}

	void TestRequiredDeviceFeatures()
	{
		VulkanDeviceFeatures features;
		features.m_apiVersion = VK_API_VERSION_1_2;
		features.m_base.features.samplerAnisotropy = VK_TRUE;
		features.m_base.features.drawIndirectFirstInstance = VK_TRUE;
		features.m_base.features.independentBlend = VK_TRUE;
		features.m_core12.runtimeDescriptorArray = VK_TRUE;
		features.m_core12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
		features.m_core12.descriptorBindingVariableDescriptorCount = VK_TRUE;
		features.m_core12.descriptorBindingPartiallyBound = VK_TRUE;
		features.m_rendering.dynamicRendering = VK_TRUE;
		Require(!features.GetMissingRequirement(), "Vulkan 1.2 with required rendering features must be accepted");
		for (uint32_t version : { VK_API_VERSION_1_0, VK_API_VERSION_1_1 })
		{
			features.m_apiVersion = version;
			Require(features.GetMissingRequirement(), "a successful instance must not imply an unsupported device API is usable");
		}
		features.m_apiVersion = VK_API_VERSION_1_4;
		Require(!features.GetMissingRequirement(), "core dynamic rendering must preserve the supported path");
		const std::pair<VkBool32*, const char*> required[] = {
			{ &features.m_base.features.samplerAnisotropy, "samplerAnisotropy" },
			{ &features.m_base.features.drawIndirectFirstInstance, "drawIndirectFirstInstance" },
			{ &features.m_base.features.independentBlend, "independentBlend" },
			{ &features.m_core12.runtimeDescriptorArray, "runtimeDescriptorArray" },
			{ &features.m_core12.shaderSampledImageArrayNonUniformIndexing, "shaderSampledImageArrayNonUniformIndexing" },
			{ &features.m_core12.descriptorBindingVariableDescriptorCount, "descriptorBindingVariableDescriptorCount" },
			{ &features.m_core12.descriptorBindingPartiallyBound, "descriptorBindingPartiallyBound" },
			{ &features.m_rendering.dynamicRendering, "dynamicRendering" }
		};
		for (const auto& [feature, name] : required)
		{
			*feature = VK_FALSE;
			const char* missing = features.GetMissingRequirement();
			Require(missing && std::string(missing) == name, "missing required features must produce a specific initialization error");
			*feature = VK_TRUE;
		}
		features.Enable();
		Require(!features.GetMissingRequirement(), "device enabling must preserve the required features");
		Require(!features.m_core12.samplerFilterMinmax && !features.m_core12.hostQueryReset && !features.m_core12.timelineSemaphore &&
			!features.m_core12.descriptorBindingUpdateUnusedWhilePending && !features.m_base.features.multiDrawIndirect,
			"optional features must not become required or enabled without support");
		features.m_core12.timelineSemaphore = VK_TRUE;
		features.Enable();
		Require(features.m_core12.timelineSemaphore && !features.GetMissingRequirement(),
			"supported timeline semaphores must stay enabled without becoming a device requirement");

		for (uint32_t version : { VK_API_VERSION_1_2, VK_API_VERSION_1_3, VK_API_VERSION_1_4 })
		{
			auto extensions = VulkanApi::GetRequiredDeviceExtensions(version, false);
			const auto requiresExtension = [&](const char* name)
			{
				return std::any_of(extensions.begin(), extensions.end(), [&](const char* value) { return std::strcmp(value, name) == 0; });
			};
			Require(requiresExtension(VK_KHR_SWAPCHAIN_EXTENSION_NAME), "all device paths require swapchain support");
			Require(requiresExtension(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) == (version < VK_API_VERSION_1_3),
				"only the Vulkan 1.2 path requires the KHR dynamic rendering extension name");
			Require(!requiresExtension(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) &&
				!requiresExtension(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME), "promoted core features must not require obsolete extension names");
			Require(!requiresExtension(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME) &&
				!requiresExtension(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME), "optional shader and submission extensions must stay optional");
#if defined(_WIN32)
			Require(!requiresExtension(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
				!requiresExtension(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME), "standalone games must not require Windows viewport interop");
			extensions = VulkanApi::GetRequiredDeviceExtensions(version, true);
			Require(requiresExtension(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
				requiresExtension(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME), "Windows viewport interop extensions must remain required");
#elif defined(__APPLE__)
			Require(requiresExtension(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME), "Apple device creation must retain portability support");
#endif
		}
	}

	void TestPushConstantRangesUseReflectedStagesAndDeviceLimit()
	{
		TVector<VkPushConstantRange> ranges;
		const auto requireRange = [&](const TVector<VulkanShaderStagePtr>& stages,
			VkShaderStageFlags flags, uint32_t offset, uint32_t size)
		{
			Require(VulkanPipelineLayout::BuildPushConstantRanges(stages, 128u, ranges),
				"a reflected range within the device limit must be accepted");
			Require(ranges.Num() == 1u && ranges[0].stageFlags == flags &&
				ranges[0].offset == offset && ranges[0].size == size,
				"one native span must cover exactly the declaring stages and their byte union");
		};
		requireRange({ MakePushConstantStage({ { VK_SHADER_STAGE_COMPUTE_BIT, 0u, 4u } }) },
			VK_SHADER_STAGE_COMPUTE_BIT, 0u, 4u);
		requireRange({ MakePushConstantStage({}),
			MakePushConstantStage({ { VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 4u } }) },
			VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 4u);
		requireRange({ MakePushConstantStage({ { VK_SHADER_STAGE_VERTEX_BIT, 16u, 16u } }),
			MakePushConstantStage({ { VK_SHADER_STAGE_FRAGMENT_BIT, 64u, 4u } }) },
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 16u, 52u);
		requireRange({ MakePushConstantStage({ { VK_SHADER_STAGE_VERTEX_BIT, 0u, 64u } }),
			MakePushConstantStage({ { VK_SHADER_STAGE_FRAGMENT_BIT, 16u, 4u } }) },
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 64u);
		requireRange({ MakePushConstantStage({ { VK_SHADER_STAGE_COMPUTE_BIT, 64u, 64u } }) },
			VK_SHADER_STAGE_COMPUTE_BIT, 64u, 64u);

		Require(!VulkanPipelineLayout::BuildPushConstantRanges(
			{ MakePushConstantStage({ { VK_SHADER_STAGE_COMPUTE_BIT, 64u, 68u } }) }, 128u, ranges) &&
			ranges.IsEmpty(), "a range ending at byte 132 must not create a layout on a 128-byte device");
		Require(!VulkanPipelineLayout::BuildPushConstantRanges(
			{ MakePushConstantStage({ { VK_SHADER_STAGE_COMPUTE_BIT, 2u, 4u } }) }, 128u, ranges) &&
			ranges.IsEmpty(), "native push constant ranges must be word aligned");
		Require(VulkanPipelineLayout::BuildPushConstantRanges(
			{ MakePushConstantStage({}), MakePushConstantStage({}) }, 128u, ranges) && ranges.IsEmpty(),
			"shaders without push constants must not reserve a native range");
	}

	void TestPushConstantUpdatesClipPaddingAndPreservePartialWrites()
	{
		auto layout = VulkanPipelineLayoutPtr::Make();
		layout->m_pushConstantRanges = { { VK_SHADER_STAGE_COMPUTE_BIT, 16u, 64u } };
		std::array<uint32_t, 24> source;
		for (uint32_t i = 0u; i < source.size(); ++i) source[i] = 100u + i;
		const void* data = source.data();
		VkPushConstantRange update;
		Require(layout->GetPushConstantUpdate(0u, sizeof(source), data, update) &&
			update.stageFlags == VK_SHADER_STAGE_COMPUTE_BIT && update.offset == 16u && update.size == 64u &&
			data == source.data() + 4u,
			"recording must skip leading bytes and trailing host padding outside the reflected block");

		std::array<uint32_t, 24> recorded{};
		for (const auto write : { std::pair<size_t, size_t>{ 20u, 8u }, { 76u, 16u } })
		{
			data = reinterpret_cast<const uint8_t*>(source.data()) + write.first;
			const void* originalData = data;
			Require(layout->GetPushConstantUpdate(write.first, write.second, data, update) &&
				data == originalData && update.offset == write.first &&
				update.size == (write.first == 20u ? 8u : 4u),
				"an in-range partial write must keep its pointer and clip only its end");
			std::memcpy(reinterpret_cast<uint8_t*>(recorded.data()) + update.offset, data, update.size);
		}
		for (size_t i = 0u; i < recorded.size(); ++i)
		{
			Require(recorded[i] == ((i == 5u || i == 6u || i == 19u) ? source[i] : 0u),
				"partial updates must leave every byte outside the requested writes untouched");
		}
		for (const auto write : { std::pair<size_t, size_t>{ 0u, 16u }, { 80u, 4u }, { 16u, 0u } })
		{
			data = source.data();
			Require(!layout->GetPushConstantUpdate(write.first, write.second, data, update) &&
				update.size == 0u && data == source.data(),
				"an empty intersection must not issue a native write or advance the pointer");
		}
		layout->m_pushConstantRanges = { { VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 4u } };
		data = source.data();
		Require(layout->GetPushConstantUpdate(0u, 4u, data, update) &&
			update.stageFlags == VK_SHADER_STAGE_FRAGMENT_BIT && update.offset == 0u && update.size == 4u,
			"a scalar fragment-only update must not add vertex or compute stages");
		layout->m_pushConstantRanges.Clear();
		Require(!layout->GetPushConstantUpdate(0u, 4u, data, update),
			"a shader without push constants must not record a write");
	}

	void TestComputePipelineKeyTracksShaderAndDescriptorCapacity()
	{
		using Key = VulkanGraphicsDriverProbe::ComputeCacheKey;
		const auto shader = RHI::RHIShaderPtr::Make(RHI::EShaderStage::Compute);
		const auto replacement = RHI::RHIShaderPtr::Make(RHI::EShaderStage::Compute);
		TVector<uint32_t> counts{ 1u, 32u };
		const Key original(shader, &counts);
		const Key same(shader, &counts);
		TMap<Key, uint32_t> cache;
		cache[original] = 7u;
		Require(original == same && original.GetHash() == same.GetHash() && cache[same] == 7u,
			"all updates of the same shader layout must reuse the same pipeline key");
		counts[1] = 64u;
		const Key largerDescriptors(shader, &counts);
		const Key reloaded(replacement, &counts);
		Require(!(original == largerDescriptors) && !(largerDescriptors == reloaded),
			"descriptor capacity and hot-reloaded shader identity must remain separate pipeline keys");
		cache[largerDescriptors] = 8u;
		cache[reloaded] = 9u;
		Require(cache.Num() == 3u && cache[original] == 7u,
			"changing the source capacity vector must not mutate an already captured key");
		const TVector<uint32_t> empty;
		const Key absentCounts(shader, nullptr);
		const Key emptyCounts(shader, &empty);
		Require(absentCounts == emptyCounts && absentCounts.GetHash() == emptyCounts.GetHash(),
			"absent and empty descriptor capacities describe the same layout");
	}

	void TestGraphicsLayoutKeyTracksShaderGenerationsAndDescriptorCapacity()
	{
		using Key = VulkanGraphicsDriverProbe::GraphicsLayoutKey;
		std::array<VulkanShaderStagePtr, 4> stages;
		for (auto& stage : stages)
		{
			stage = VulkanShaderStagePtr::Make();
		}
		TVector<uint32_t> counts{ 1u, 32u };
		const Key original{ stages, counts };
		const Key same{ stages, counts };
		TMap<Key, uint32_t> cache;
		cache[original] = 7u;
		Require(original == same && original.GetHash() == same.GetHash() && cache[same] == 7u,
			"materials with the same shader generations and descriptor capacities must share one layout key");
		counts[1] = 64u;
		const Key larger{ stages, counts };
		Require(!(original == larger), "variable descriptor capacity changes require a different layout");
		cache[larger] = 8u;
		for (size_t i = 0u; i < stages.size(); ++i)
		{
			auto replacement = stages;
			replacement[i] = VulkanShaderStagePtr::Make();
			const Key reloaded{ replacement, original.m_variableDescriptorCounts };
			Require(!(original == reloaded),
				"reloading either reflection or executable shader stage must invalidate layout reuse");
			cache[reloaded] = static_cast<uint32_t>(i);
		}
		Require(cache.Num() == 6u && cache[original] == 7u && cache[larger] == 8u,
			"captured shader generations and capacities must remain stable cache keys");
	}

	void TestStagingAllocationIdentityKeepsEveryRange()
	{
		using Allocation = Memory::TMemoryPtr<Memory::VulkanBufferMemoryPtr>;
		using Dependency = TPair<Allocation, TWeakPtr<VulkanBufferAllocator>>;
		// An uncompiled buffer provides real pointer identity without a GPU allocation.
		const auto buffer = VulkanBufferPtr::Make(VulkanDevicePtr{}, 65536u,
			VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE);
		const Memory::VulkanBufferMemoryPtr storage(buffer, 0u, 65536u);
		TSet<Dependency> dependencies;
		for (size_t index = 0u; index < 256u; ++index)
		{
			const Allocation range(index * 128u, 0u, 128u, storage, 0u);
			Require(dependencies.Insert(Dependency(range, {})),
				"every staging suballocation must be retained, including hash-bucket collisions");
		}
		Require(dependencies.Num() == 256u,
			"no live staging range may disappear from the command buffer release list");
		const Allocation first(0u, 0u, 128u, storage, 0u);
		Require(!dependencies.Insert(Dependency(first, {})),
			"the same staging allocation must be released exactly once");
		const Allocation aligned(0u, 16u, 112u, storage, 0u);
		Require(!Sailor::Equals(first, aligned),
			"alignment and range size are part of suballocation identity");
		const Allocation otherBlock(0u, 0u, 128u, storage, 1u);
		Require(!Sailor::Equals(first, otherBlock),
			"allocator block identity must not collapse to pointer validity");
		const Allocation shiftedStorage(0u, 0u, 128u,
			Memory::VulkanBufferMemoryPtr(buffer, 128u, 65408u), 0u);
		Require(!Sailor::Equals(first, shiftedStorage),
			"the underlying Vulkan buffer range is part of allocation identity");
		const auto otherBuffer = VulkanBufferPtr::Make(VulkanDevicePtr{}, 65536u,
			VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE);
		const Allocation differentBuffer(0u, 0u, 128u,
			Memory::VulkanBufferMemoryPtr(otherBuffer, 0u, 65536u), 0u);
		Require(!Sailor::Equals(first, differentBuffer),
			"equal offsets in different Vulkan buffers remain different allocations");
	}



	RHI::RHITexturePtr MakeTexture()
	{
		return RHI::RHITexturePtr::Make(
			RHI::ETextureFiltration::Linear,
			RHI::ETextureClamping::Repeat,
			false);
	}

	void SetTextureCount(
		RHI::RHIShaderBindingSetPtr bindings,
		uint32_t textureCount)
	{
		auto& textureBinding =
			bindings->GetOrAddShaderBinding("textureSamplers"_h);
		TVector<RHI::RHITexturePtr> textures;
		textures.Reserve(textureCount);
		for (uint32_t i = 0; i < textureCount; ++i)
		{
			textures.Add(MakeTexture());
		}

		textureBinding->SetTextureBindings(textures);
		bindings->RecalculateCompatibility();
	}

	void TestSsboElementAlignmentPreservesStd430Stride()
	{
		Require(SsboLayout::AlignSsboElementSize(112u) == 112u,
			"an already aligned PerInstanceData stride must not gain a phantom 16-byte gap");
		Require(SsboLayout::AlignSsboElementSize(96u) == 96u,
			"legacy aligned std430 strides must remain unchanged");
		Require(SsboLayout::AlignSsboElementSize(100u) == 112u,
			"an unaligned SSBO element size must round up to the next 16-byte boundary");

		SpvReflectTypeDescription reflectedType{};
		SpvReflectBlockVariable reflectedArray{};
		reflectedArray.type_description = &reflectedType;

		reflectedArray.array.stride = 112u;
		reflectedType.traits.array.stride = 144u;
		reflectedArray.padded_size = 132u;
		Require(SsboLayout::ResolveSsboArrayStride(reflectedArray) == 112u,
			"SPIR-V runtime-array stride must remain the authoritative SSBO instance stride");

		reflectedArray.array.stride = 0u;
		reflectedType.traits.array.stride = 112u;
		reflectedArray.padded_size = 112u;
		Require(SsboLayout::ResolveSsboArrayStride(reflectedArray) == 112u,
			"PerInstanceData must use its reflected type-array stride");

		reflectedType.traits.array.stride = 144u;
		reflectedArray.padded_size = 132u;
		Require(SsboLayout::ResolveSsboArrayStride(reflectedArray) == 144u,
			"MaterialData must use its reflected type-array stride instead of its unpadded member size");

		reflectedType.traits.array.stride = 0u;
		reflectedArray.padded_size = 112u;
		Require(SsboLayout::ResolveSsboArrayStride(reflectedArray) == 112u,
			"non-array storage blocks must fall back to their reflected padded size");
	}

	void TestSsboOffsetsRespectDeviceAlignmentAndStride()
	{
		using Allocation = Memory::TMemoryPtr<Memory::VulkanBufferMemoryPtr>;
		const Memory::VulkanBufferMemoryPtr storage({}, 0u, 65536u);
		for (const size_t stride : { 16u, 48u, 112u, 144u, 176u, 256u, 304u, 512u })
		{
			for (const size_t deviceAlignment : { 1u, 16u, 32u, 64u, 128u, 256u })
			{
				size_t expected = stride;
				while (expected % deviceAlignment != 0u)
				{
					expected += stride;
				}
				const size_t alignment = SsboLayout::ResolveSsboOffsetAlignment(stride, deviceAlignment);
				Require(alignment == expected,
					"SSBO alignment must be the smallest multiple of both element stride and device offset alignment");
				for (size_t offset = 0u; offset < 4096u; ++offset)
				{
					uint32_t padding = 0u;
					Require(Memory::Align(stride * 3u, alignment,
						Memory::Shift(storage, offset), storage.m_size - offset, padding),
						"the SSBO array must fit after aligning the suballocation");
					const Allocation allocation(offset, padding, stride * 3u, storage, 0u);
					const auto range = *allocation;
					Require(range.m_offset % stride == 0u && range.m_offset % deviceAlignment == 0u &&
						range.m_offset == (offset + expected - 1u) / expected * expected &&
						range.m_size == stride * 3u,
						"descriptor offsets must satisfy both alignments without changing array stride or size");
				}
			}
		}
	}

	void TestMaterialInstanceIndexIncludesAllocationPadding()
	{
		using Allocation = Memory::TMemoryPtr<Memory::VulkanBufferMemoryPtr>;
		const Memory::VulkanBufferMemoryPtr storage({}, 0u, 65536u);
		const Allocation glass(12960u, 64u, 176u, storage, 0u);
		Require(SsboLayout::ResolveInstanceIndex(glass, 176u) == 74u,
			"glass at byte 13024 must use material index 74, not the preceding record");

		for (const size_t stride : { 16u, 144u, 176u, 192u })
		{
			for (size_t offset = 0u; offset < 2048u; ++offset)
			{
				uint32_t padding = 0u;
				Require(Memory::Align(stride, stride,
					Memory::Shift(storage, offset), storage.m_size - offset, padding),
					"the material record must fit after alignment");
				const Allocation allocation(offset, padding, stride, storage, 0u);
				const uint32_t index = SsboLayout::ResolveInstanceIndex(allocation, stride);
				Require(static_cast<size_t>(index) * stride == (*allocation).m_offset,
					"shader indexing and buffer uploads must address the same aligned record");
				Require(index == (offset + stride - 1u) / stride,
					"mixed material strides must round the byte offset up, including already aligned records");
			}
		}
	}

	void TestDescriptorCacheKeyKeepsItsCompatibilitySnapshot()
	{
		using DescriptorCacheKey =
			VulkanGraphicsDriverProbe::DescriptorCacheKey;

		VulkanPipelineLayoutPtr layout = VulkanPipelineLayoutPtr::Make();
		RHI::RHIShaderBindingSetPtr bindings =
			RHI::RHIShaderBindingSetPtr::Make();
		SetTextureCount(bindings, 1);

		DescriptorCacheKey oldKey(layout, bindings);
		const DescriptorCacheKey oldKeyCopy = oldKey;
		const size_t oldHash = oldKey.GetHash();

		TConcurrentMap<DescriptorCacheKey, uint32_t> cache;
		cache.At_Lock(oldKey) = 7u;
		cache.Unlock(oldKey);
		Require(cache.Num() == 1,
			"the descriptor cache fixture must contain the original key");

		SetTextureCount(bindings, 2);
		Require(oldKey.IsExpired(),
			"a key must expire when its binding compatibility changes");
		Require(oldKey.GetHash() == oldHash &&
			oldKeyCopy.GetHash() == oldHash,
			"an expired key must retain its original hash");
		Require(oldKey == oldKeyCopy,
			"copies of an immutable key must remain equal after the binding changes");

		DescriptorCacheKey assignedKey;
		assignedKey = oldKey;
		Require(assignedKey.GetHash() == oldHash && assignedKey == oldKey,
			"copy assignment must preserve the captured compatibility value");

		const DescriptorCacheKey currentKey(layout, bindings);
		Require(!(currentKey == oldKey) && !(oldKey == currentKey),
			"keys captured before and after a compatibility change must differ symmetrically");

		Require(cache.Remove(oldKeyCopy),
			"an expired descriptor cache entry must remain removable by its immutable key");
		Require(cache.IsEmpty(),
			"removing the expired descriptor cache key must release its map entry");
	}

	void TestConcurrentMapConstFindDoesNotExposeEndIterator()
	{
		TConcurrentMap<std::string, uint32_t> values;
		values.At_Lock("present") = 7u;
		values.Unlock("present");

		const auto& constValues = values;
		const uint32_t* present = nullptr;
		Require(constValues.Find("present", present) && present && *present == 7u,
			"const Find must return the stored value for an existing key");

		const uint32_t* missing = nullptr;
		Require(!constValues.Find("missing", missing) && missing == nullptr,
			"const Find must not expose or dereference the end iterator for a missing key");
	}

	void TestDescriptorCacheKeyTracksDescriptorRevision()
	{
		using DescriptorCacheKey =
			VulkanGraphicsDriverProbe::DescriptorCacheKey;

		VulkanPipelineLayoutPtr layout = VulkanPipelineLayoutPtr::Make();
		RHI::RHIShaderBindingSetPtr bindings =
			RHI::RHIShaderBindingSetPtr::Make();
		SetTextureCount(bindings, 2);
		bindings->AdvanceDescriptorRevision();

		const DescriptorCacheKey oldKey(layout, bindings);
		const DescriptorCacheKey oldKeyCopy = oldKey;
		const size_t oldHash = oldKey.GetHash();

		bindings->AdvanceDescriptorRevision();
		Require(oldKey.IsExpired(),
			"a key must expire when descriptor contents get a new revision");
		Require(oldKey.GetHash() == oldHash && oldKeyCopy.GetHash() == oldHash,
			"an expired key must retain its captured descriptor revision");

		const DescriptorCacheKey currentKey(layout, bindings);
		Require(!(currentKey == oldKey) && !(oldKey == currentKey),
			"keys from different descriptor revisions must differ symmetrically");
	}

	void TestRenderSceneTextureCacheTracksRequestedSlotRevisions()
	{
		const TVector<uint64_t> cachedSlotRevisions{ 11u, 29u, 47u };
		const TVector<uint64_t> unchangedSlotRevisions = cachedSlotRevisions;
		const TVector<uint64_t> changedSlotRevisions{ 11u, 30u, 47u };
		const TVector<uint64_t> missingSlotRevision{ 11u, 29u };

		Require(Framegraph::Details::CanReuseRenderSceneTextureBindings(1, 1, true),
			"an unchanged source revision must be a direct texture cache hit");
		Require(!Framegraph::Details::CanReuseRenderSceneTextureBindings(1, 1, false),
			"a matching revision must not manufacture a missing cached binding");
		Require(!Framegraph::Details::CanReuseRenderSceneTextureBindings(1, 2, true),
			"a newer source revision without slot snapshots must require revalidation");
		Require(Framegraph::Details::CanReuseRenderSceneTextureBindings(
			1, 2, true, &cachedSlotRevisions, &unchangedSlotRevisions),
			"an unrelated global update must reuse bindings whose requested slots are unchanged");
		Require(!Framegraph::Details::CanReuseRenderSceneTextureBindings(
			1, 2, true, &cachedSlotRevisions, &changedSlotRevisions),
			"a changed requested slot must invalidate the local descriptor set");
		Require(!Framegraph::Details::CanReuseRenderSceneTextureBindings(
			1, 2, true, &cachedSlotRevisions, &missingSlotRevision),
			"a missing requested-slot revision must invalidate the local descriptor set");
		Require(!Framegraph::Details::CanReuseRenderSceneTextureBindings(
			1, 2, true, nullptr, &unchangedSlotRevisions),
			"both requested-slot snapshots are required for revision revalidation");
	}

	void TestRenderSceneTextureBindingsUseDenseLocalIndices()
	{
		const TVector<uint32_t> globalTextureIndices{
			0u,
			7u,
			42u,
			383u,
			42u };
		const TVector<uint32_t> remap =
			Framegraph::Details::BuildDenseTextureRemap(
				globalTextureIndices);

		Require(remap.Num() == 384u,
			"the remap must address the largest global texture index");
		Require(remap[0] == 0u &&
			remap[7] == 1u &&
			remap[42] == 2u &&
			remap[383] == 3u,
			"requested global texture indices must map to deterministic dense slots");
		Require(remap[1] == 0u && remap[382] == 0u,
			"unrequested global texture slots must resolve to the default local texture");

	}

	void TestTextureSamplerCapacityReservesDefaultSlot()
	{
		Require(TextureImporter::MaxTexturesInScene == 8192,
			"the bindless texture array must expose 8192 total slots");
		Require(TextureImporter::MaxUserTexturesInScene == 8191,
			"slot zero must leave exactly 8191 slots for imported textures");
		Require(!TextureImporter::IsUserTextureSamplerIndexValid(0),
			"slot zero must remain reserved for the default texture");
		Require(TextureImporter::IsUserTextureSamplerIndexValid(1) &&
			TextureImporter::IsUserTextureSamplerIndexValid(8191),
			"all user texture slots from one through 8191 must be valid");
		Require(!TextureImporter::IsUserTextureSamplerIndexValid(8192),
			"the first index past the full descriptor array must be rejected");

	}

	void TestDescriptorLayoutsIgnoreBindingOrder()
	{
		std::array<VkSampler, 2> samplers{};
		std::array<VkSampler, 2> otherSamplers{};
		const TVector<VkDescriptorSetLayoutBinding> bindings{
			{ 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
			{ 4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
			{ 13u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2u, VK_SHADER_STAGE_FRAGMENT_BIT, samplers.data() }
		};
		auto expected = VulkanDescriptorSetLayoutPtr::Make(VulkanDevicePtr{}, bindings, 13);
		std::array<size_t, 3> order{ 0u, 1u, 2u };
		do
		{
			auto layout = VulkanDescriptorSetLayoutPtr::Make(VulkanDevicePtr{},
				TVector<VkDescriptorSetLayoutBinding>{ bindings[order[0]], bindings[order[1]], bindings[order[2]] }, 13);
			Require(*layout == *expected && layout->GetHash() == expected->GetHash(),
				"permuting numbered bindings must preserve native layout equality and hash");
			Require(layout->GetVariableDescriptorBinding() == 13 && layout->m_descriptorSetLayoutBindings.Num() == 3u,
				"normalization must preserve the numeric variable binding and every sparse entry");
			for (size_t i = 0u; i < bindings.Num(); ++i)
			{
				const auto& actual = layout->m_descriptorSetLayoutBindings[i];
				const auto& binding = bindings[i];
				Require(actual.binding == binding.binding && actual.descriptorType == binding.descriptorType &&
					actual.descriptorCount == binding.descriptorCount && actual.stageFlags == binding.stageFlags &&
					actual.pImmutableSamplers == binding.pImmutableSamplers,
					"canonical bindings must keep type, count, stages and immutable samplers with their binding number");
			}
		} while (std::next_permutation(order.begin(), order.end()));

		for (uint32_t field = 0u; field < 5u; ++field)
		{
			auto different = bindings;
			switch (field)
			{
			case 0u: different[0].descriptorCount = 2u; break;
			case 1u: different[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; break;
			case 2u: different[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; break;
			case 3u: different[2].pImmutableSamplers = otherSamplers.data(); break;
			case 4u: different[1].binding = 5u; break;
			}
			auto layout = VulkanDescriptorSetLayoutPtr::Make(VulkanDevicePtr{}, std::move(different), 13);
			Require(!(*layout == *expected), "normalization must not ignore a changed layout field");
		}
		auto fixed = VulkanDescriptorSetLayoutPtr::Make(VulkanDevicePtr{}, bindings);
		Require(!(*fixed == *expected), "fixed and variable descriptor layouts must remain different");
		for (const auto& entries : { TVector<VkDescriptorSetLayoutBinding>{},
			TVector<VkDescriptorSetLayoutBinding>{ bindings[0] } })
		{
			auto first = VulkanDescriptorSetLayoutPtr::Make(VulkanDevicePtr{}, entries);
			auto second = VulkanDescriptorSetLayoutPtr::Make(VulkanDevicePtr{}, entries);
			Require(*first == *second && first->GetHash() == second->GetHash() &&
				first->m_descriptorSetLayoutBindings.Num() == entries.Num(),
				"empty and single-binding layouts must keep stable identity");
		}
	}

	void TestVariableDescriptorCompatibilityUsesItsFixedLayout()
	{
		const VkDescriptorSetLayoutBinding textureLayout =
			VulkanApi::CreateDescriptorSetLayoutBinding(
				0,
				VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
				static_cast<uint32_t>(TextureImporter::MaxTexturesInScene));

		VulkanDescriptorSetLayoutPtr descriptorLayout =
			VulkanDescriptorSetLayoutPtr::Make(
				VulkanDevicePtr{},
				TVector<VkDescriptorSetLayoutBinding>{ textureLayout },
				0);
		VulkanDescriptorSetLayoutPtr pipelineDescriptorLayout =
			VulkanDescriptorSetLayoutPtr::Make(
				VulkanDevicePtr{},
				TVector<VkDescriptorSetLayoutBinding>{ textureLayout },
				0);
		VulkanDescriptorSetPtr descriptorSet = VulkanDescriptorSetPtr::Make(
			VulkanDevicePtr{},
			VulkanDescriptorPoolPtr{},
			descriptorLayout,
			TVector<VulkanDescriptorPtr>{},
			static_cast<uint32_t>(TextureImporter::MaxTexturesInScene));
		VulkanPipelineLayoutPtr pipelineLayout = VulkanPipelineLayoutPtr::Make();
		pipelineLayout->m_descriptionSetLayouts.Add(pipelineDescriptorLayout);

		Require(VulkanApi::IsCompatible(pipelineLayout, descriptorSet, 0),
			"a fixed variable descriptor layout must be compatible without scanning populated texture slots");
	}

	void TestVariableDescriptorCompatibilityRejectsDifferentLayoutCapacity()
	{
		constexpr uint32_t LocalTextureCapacity = 4u;
		const VkDescriptorSetLayoutBinding localTextureLayout =
			VulkanApi::CreateDescriptorSetLayoutBinding(
				0,
				VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
				LocalTextureCapacity);
		const VkDescriptorSetLayoutBinding pipelineTextureLayout =
			VulkanApi::CreateDescriptorSetLayoutBinding(
				0,
				VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
				static_cast<uint32_t>(TextureImporter::MaxTexturesInScene));

		VulkanDescriptorSetLayoutPtr descriptorLayout =
			VulkanDescriptorSetLayoutPtr::Make(
				VulkanDevicePtr{},
				TVector<VkDescriptorSetLayoutBinding>{ localTextureLayout },
				0);
		VulkanDescriptorSetLayoutPtr pipelineDescriptorLayout =
			VulkanDescriptorSetLayoutPtr::Make(
				VulkanDevicePtr{},
				TVector<VkDescriptorSetLayoutBinding>{ pipelineTextureLayout },
				0);

		TVector<VulkanDescriptorPtr> localDescriptors;
		for (uint32_t index = 0; index < LocalTextureCapacity; ++index)
		{
			localDescriptors.Add(VulkanDescriptorPtr::Make(
				0,
				index,
				VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER));
		}

		VulkanDescriptorSetPtr descriptorSet = VulkanDescriptorSetPtr::Make(
			VulkanDevicePtr{},
			VulkanDescriptorPoolPtr{},
			descriptorLayout,
			std::move(localDescriptors),
			LocalTextureCapacity);
		VulkanPipelineLayoutPtr pipelineLayout = VulkanPipelineLayoutPtr::Make();
		pipelineLayout->m_descriptionSetLayouts.Add(pipelineDescriptorLayout);

		Require(!VulkanApi::IsCompatible(pipelineLayout, descriptorSet, 0),
			"a populated variable descriptor set must not bind against a pipeline layout with a different descriptorCount");
	}

	void TestDescriptorPoolsUseSmartOwnership()
	{
		Require((std::is_same_v<decltype(ThreadContext::m_descriptorPool), VulkanDescriptorPoolPtr>),
			"each Vulkan thread context must retain its descriptor pool through a smart pointer");
		Require((std::is_same_v<VulkanDescriptorSetOwnershipProbe::DescriptorPoolMemberType, VulkanDescriptorPoolPtr>),
			"descriptor allocation must receive smart descriptor-pool ownership");
		Require((std::is_same_v<VulkanDescriptorSetOwnershipProbe::DescriptorPoolPageMemberType, VulkanDescriptorPoolPagePtr>),
			"a descriptor set must retain its exact native pool page through a smart pointer");

	}
}

int main()
{
	const std::pair<const char*, std::function<void()>> tests[] = {
		{ "ShaderEntryPointIdentifiers", TestShaderEntryPointIdentifiers },
		{ "RequiredDeviceFeatures", TestRequiredDeviceFeatures },
		{ "PushConstantRangesUseReflectedStagesAndDeviceLimit",
			TestPushConstantRangesUseReflectedStagesAndDeviceLimit },
		{ "PushConstantUpdatesClipPaddingAndPreservePartialWrites",
			TestPushConstantUpdatesClipPaddingAndPreservePartialWrites },
		{ "ComputePipelineKeyTracksShaderAndDescriptorCapacity",
			TestComputePipelineKeyTracksShaderAndDescriptorCapacity },
		{ "GraphicsLayoutKeyTracksShaderGenerationsAndDescriptorCapacity",
			TestGraphicsLayoutKeyTracksShaderGenerationsAndDescriptorCapacity },
		{ "StagingAllocationIdentityKeepsEveryRange",
			TestStagingAllocationIdentityKeepsEveryRange },
		{ "SsboElementAlignmentPreservesStd430Stride",
			TestSsboElementAlignmentPreservesStd430Stride },
		{ "SsboOffsetsRespectDeviceAlignmentAndStride",
			TestSsboOffsetsRespectDeviceAlignmentAndStride },
		{ "MaterialInstanceIndexIncludesAllocationPadding",
			TestMaterialInstanceIndexIncludesAllocationPadding },
		{ "DescriptorCacheKeyKeepsItsCompatibilitySnapshot",
			TestDescriptorCacheKeyKeepsItsCompatibilitySnapshot },
		{ "ConcurrentMapConstFindDoesNotExposeEndIterator",
			TestConcurrentMapConstFindDoesNotExposeEndIterator },
		{ "DescriptorCacheKeyTracksDescriptorRevision",
			TestDescriptorCacheKeyTracksDescriptorRevision },
		{ "RenderSceneTextureCacheTracksRequestedSlotRevisions",
			TestRenderSceneTextureCacheTracksRequestedSlotRevisions },
		{ "RenderSceneTextureBindingsUseDenseLocalIndices",
			TestRenderSceneTextureBindingsUseDenseLocalIndices },
		{ "TextureSamplerCapacityReservesDefaultSlot",
			TestTextureSamplerCapacityReservesDefaultSlot },
		{ "DescriptorLayoutsIgnoreBindingOrder", TestDescriptorLayoutsIgnoreBindingOrder },
		{ "VariableDescriptorCompatibilityUsesItsFixedLayout",
			TestVariableDescriptorCompatibilityUsesItsFixedLayout },
		{ "VariableDescriptorCompatibilityRejectsDifferentLayoutCapacity",
			TestVariableDescriptorCompatibilityRejectsDifferentLayoutCapacity },
		{ "DescriptorPoolsUseSmartOwnership",
			TestDescriptorPoolsUseSmartOwnership },
	};

	for (const auto& test : tests)
	{
		try
		{
			test.second();
			std::cout << "[PASS] " << test.first << std::endl;
		}
		catch (const std::exception& error)
		{
			std::cerr << "[FAIL] " << test.first << ": "
				<< error.what() << std::endl;
			return 1;
		}
	}

	return 0;
}
