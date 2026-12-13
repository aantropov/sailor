#include "Sailor.h"
#include "TextureCommandFixtures.h"
#include "AssetRegistry/AssetRegistry.h"
#include "Components/CameraComponent.h"
#include "ECS/LightingECS.h"
#include "RHI/RenderSubmission.h"
#include "Engine/World.h"
#include "Engine/GameObject.h"
#include "Support/ScopeExit.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "Raytracing/PathTracer.h"
#include "AssetRegistry/Texture/RenderTextureDescriptor.h"
#include "RHI/RenderTarget.h"
#include "RHI/Renderer.h"
#include "RHI/GraphicsDriver.h"
#include "RHI/CommandList.h"
#include "Workspace/WorkspaceContext.h"
#include "RHI/Texture.h"

#include <array>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <thread>
#include <utility>
#include <string>

using namespace Sailor;

namespace Sailor::Tests
{
	void RequireWorkerUploadRefusal(const std::function<void()>& load, VkResult error, bool transfer = false);
	void RequireTexturePixels(RHI::RHITexturePtr texture, const TVector<uint32_t>& expected);
	void RequireNoTransferSubmission(const std::function<void()>& record);
}

namespace
{
	void Require(bool condition, const char* message)
	{
		if (!condition) throw std::runtime_error(message);
	}

	using Tests::TextureFixture;
	using Tests::DecodeProbe;

	void TestTextureStreaming(const std::filesystem::path& workspace)
	{
		using namespace TextureStreaming;
		auto& importer = *App::GetSubmodule<TextureImporter>();
		auto control = TUniquePtr<Controller>::Make();
		auto& c = *control;
		auto previous = TextureImporterTestAccess::ExchangeStreaming(importer, std::move(control));
		auto drain = []()
			{
				App::GetSubmodule<Tasks::Scheduler>()->WaitIdle({ EThreadType::Worker, EThreadType::Render, EThreadType::RHI });
				App::GetSubmodule<RHI::Renderer>()->WaitIdle();
				RHI::Renderer::GetDriver()->TrackResources_ThreadSafe();
			};
		Tests::ScopeExit restore([&]()
			{
				drain();
				TextureImporterTestAccess::ExchangeStreaming(importer, std::move(previous));
			});
		c.m_stats.m_budgetBytes = 8u << 20u;
		c.m_stats.m_hysteresisBytes = 1u << 20u;
		TextureFixture fixture(workspace, "StreamedAlbedo");
		fixture.Write(255, 0, 1024, 256);
		DecodeProbe decode(fixture.m_id);
		auto metadata = fixture.m_info->Serialize();
		metadata["bShouldGenerateMips"] = true;
		fixture.m_info->Deserialize(metadata);
		TexturePtr texture;
		auto load = importer.LoadTexture(fixture.m_id, texture, true);
		load->Wait();
		drain();
		Require(load->GetResult() == texture && texture && texture->IsReady() &&
			texture->GetWidth() == 1024 && texture->GetHeight() == 256 &&
			texture->GetRHI()->GetExtent() == glm::ivec2(128, 32), "streamed texture must start at the preview");
		load.Clear();
		const auto slot = static_cast<uint32_t>(importer.GetTextureIndex(fixture.m_id));
		const auto previewBytes = texture->GetRHI()->GetSize();
		RHI::RHISceneProxyResource resource{};
		auto shadow = TSharedPtr<RHI::RHIShadowCasterProxy>::Make();
		shadow->m_meshes.Emplace();
		shadow->m_meshes[0].m_baseColorSampler = slot;
		resource.m_proxy.m_shadowCaster = shadow;
		RHI::RHISceneInstanceRecord record{};
		CSMLightState cached{};
		cached.m_lightMatrix = glm::mat4(1.0f);
		cached.m_submissionToken = RHI::RHISubmissionCompletionTokenPtr::Make();
		cached.m_submissionToken->Complete(true);
		cached.m_payloadCompletionToken = cached.m_submissionToken;
		cached.CaptureTextureSamplers({ RHI::RHIVisibleShadowCaster({}, record, resource) });
		auto reused = [&]()
			{
				return cached.CanReuse(0, cached.m_shadowType, cached.m_lightMatrix, 0, 0, {}, Math::Frustum{});
			};
		TextureFixture unrelated(workspace, "UnrelatedToShadows");
		TexturePtr other;
		Require(importer.LoadTexture_Immediate(unrelated.m_id, other) && reused(),
			"publishing an unrelated image must preserve the cached shadow");
		other.Clear();
		Require(importer.UnloadAssetForce(unrelated.m_id) && reused(),
			"unloading an unrelated image must preserve the cached shadow");
		c.m_demand.Resize(slot + 1u);
		auto step = [&](uint32_t pixels, double dt = 0.1)
			{
				c.m_time += dt;
				c.m_demand[slot] = pixels;
				c.m_bSampled = true;
				importer.CollectGarbage();
				drain();
				const auto snapshot = importer.GetTextureSamplersSnapshot({ slot });
				Require(importer.GetTextureIndex(fixture.m_id) == slot && texture->IsReady() &&
					texture->GetRHI() == snapshot.m_slots[0].m_texture &&
					texture->GetRHI() != RHI::Renderer::GetDriver()->GetDefaultTexture(),
					"a retained material slot must always contain a ready mip of the source texture");
				Require(reused(), "changing the resident image of a shadow mask must preserve the cached map");
				return texture->GetRHI()->GetExtent().x;
			};
		Require(step(1024) == 128 && c.m_stats.m_pendingBytes > 0 && step(1024) == 256 &&
			step(1024) == 512 && step(1024) == 1024 && c.m_stats.m_pending == 0,
			"upgrades must finish before publication and advance exactly one level");
		Require(c.m_stats.m_residentBytes > previewBytes && c.m_stats.m_promotions == 3,
			"resident GPU memory must follow the actual allocation");
		// Exactly the cold preview and mip zero decode the original. The two
		// intermediate levels must come from the on-disk mip chain.
		decode.CheckWorker(2);
		Require(step(0, 3.0) == 1024, "an invisible texture must stay warm when there is no pressure");
		c.m_stats.m_budgetBytes = 256u << 10u;
		c.m_stats.m_hysteresisBytes = 32u << 10u;
		step(128);
		Require(step(128) == 128 && c.m_stats.m_demotions == 1 && c.m_stats.m_residentBytes == previewBytes,
			"memory pressure must trim visible texture detail and release the larger allocation");
		RHI::RHISceneView shadowView;
		shadowView.m_deltaTime = 3.0f;
		shadowView.m_shadowTextureSamplers = cached.m_textureSamplers;
		importer.UpdateStreamingDemand(shadowView);
		importer.CollectGarbage();
		Require(c.m_stats.m_shadowOnly == 1 && c.m_stats.m_visible == 0 && c.m_stats.m_shadowOnlyBytes == previewBytes &&
			importer.GetTextureAssetBytes() == c.m_stats.m_pinnedBytes + previewBytes,
			"shadow-only masks must be tracked separately and counted once in the asset budget");
		Require(step(128) == 128 && c.m_stats.m_shadowOnly == 0 && c.m_stats.m_visible == 1,
			"camera and shadow use must share a single image");
		c.m_shadowDemand.Clear();
		c.m_stats.m_budgetBytes = 1u;
		c.m_stats.m_hysteresisBytes = 0;
		Require(step(0, 3.0) == 128 && step(0) == 1 && c.m_stats.m_evictions == 0 &&
			c.m_stats.m_residentBytes == texture->GetRHI()->GetSize(),
			"a retained image must keep its last mip even below the minimum allocation size");
		Tests::RequireTexturePixels(texture->GetRHI(), { 0xff0000ffu });
		c.m_stats.m_budgetBytes = 8u << 20u;
		Require(step(1024) == 1 && step(0) == 1 && c.m_stats.m_pending == 0,
			"rapid camera reversals must discard obsolete upgrades without blanking the slot");
		Require(step(1024) == 1 && step(1024) == 2, "returning textures must refine from the resident tail");
		c.m_stats.m_budgetBytes = 1u;
		Require(step(0, 3.0) == 2 && step(0) == 1, "the pending higher mip must yield to memory pressure");
		texture.Clear();
		c.m_bSampled = true;
		importer.CollectGarbage();
		auto reacquired = importer.LoadTexture(fixture.m_id, texture, true);
		Require(reacquired && reacquired->IsFinished() && reacquired->GetResult() == texture && step(0) == 1,
			"reacquiring a texture between marking and collection must preserve its image");
		reacquired.Clear();
		texture.Clear();
		importer.CollectGarbage();
		Require(!importer.GetLoadedTexture(fixture.m_id),
			"collection must release a cold texture after its last consumer leaves");
		Require(c.m_stats.m_evictions == 1 && reused(),
			"releasing the mask slot must count one eviction and preserve the cached shadow");
		c.m_stats.m_budgetBytes = 8u << 20u;
		c.m_bSampled = true;
		importer.CollectGarbage();
		load = importer.LoadTexture(fixture.m_id, texture, true);
		load->Wait();
		drain();
		Require(load->GetResult() == texture && step(1024) == 128,
			"loading a collected asset must republish its preview in the original slot");
		load.Clear();
		decode.CheckWorker(2);
		fixture.Write(0, 255, 512, 128);
		importer.OnUpdateAssetInfo(fixture.m_info, true);
		auto reload = importer.GetLoadPromise(fixture.m_id);
		Require(bool(reload), "source change must schedule a replacement");
		reload->Wait();
		drain();
		Require(reload->GetResult() == texture && texture->GetWidth() == 512 && step(1024) == 128,
			"a new revision must discard the previous in-flight mip and rebuild the preview");
		reload.Clear();
		decode.CheckWorker(3);
		TexturePtr direct;
		Require(importer.LoadTexture_Immediate(fixture.m_id, direct) && direct == texture,
			"direct consumers must be able to pin the source image");
		drain();
		Require(step(0, 3.0) == 512 && importer.GetStreamingStats().m_resident == 0,
			"direct bindings must supersede an in-flight refinement");
		Require(importer.GetStreamingStats().m_pinnedBytes >= texture->GetRHI()->GetSize(),
			"direct bindings must still count against the texture budget");
		direct.Clear();
		texture.Clear();
		Require(importer.UnloadAssetForce(fixture.m_id), "pinned texture must still support strict unload");
		std::cout << "Texture streaming GPU preview, resident mip, refinement, eviction, restoration and direct binding passed\n";
	}

	void TestLinearHeightPrecision(const std::filesystem::path& workspace)
	{
		const auto path = workspace / "Content" / "LinearHeightPrecision.png";
		// A two-pixel 16-bit grayscale PNG: samples 32768 and 32769.
		const uint8_t png[] = {
			0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
			0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01,
			0x10, 0x00, 0x00, 0x00, 0x00, 0x81, 0xd9, 0xfc, 0x15, 0x00, 0x00, 0x00,
			0x0d, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x6c, 0x60, 0x60, 0x60,
			0x04, 0x00, 0x02, 0x0b, 0x00, 0x83, 0x87, 0x7a, 0xe0, 0x55, 0x00, 0x00,
			0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
		};
		{
			std::ofstream out(path, std::ios::binary);
			out.write(reinterpret_cast<const char*>(png), sizeof(png));
		}
		TextureAssetInfo asset;
		auto metadata = asset.Serialize();
		const auto id = FileId::CreateNewFileId();
		metadata["fileId"] = id;
		metadata["filename"] = path.filename().string();
		metadata["format"] = "R32G32B32A32_SFLOAT";
		{
			std::ofstream out(path.string() + ".asset");
			out << metadata;
		}
		Require(App::GetSubmodule<AssetRegistry>()->GetOrLoadFile(path.string()) == id, "heightmap registration");
		const auto load = App::GetSubmodule<TextureImporter>()->LoadCpuTexture(id);
		Require(static_cast<bool>(load), "heightmap load must return a task");
		load->Wait();
		const auto& snapshot = load->GetResult();
		Require(snapshot.m_pixels && snapshot.m_width == 2 && snapshot.m_height == 1 &&
			snapshot.m_pixels->Num() == 8 * sizeof(float), "heightmap decoded extent");
		float rgba[8];
		memcpy(rgba, snapshot.m_pixels->GetData(), sizeof(rgba));
		Require(rgba[0] == 32768.0f / 65535.0f && rgba[4] == 32769.0f / 65535.0f &&
			rgba[3] == 1.0f && rgba[7] == 1.0f, "16-bit heightmap lost precision or applied color gamma");
	}

	void TestCpuOnlyCache(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "CpuOnlyCache");
		DecodeProbe decode(fixture.m_id, true);
		auto* importer = App::GetSubmodule<TextureImporter>();
		const auto samplerCount = importer->GetTextureSamplersCount();
		Tests::RequireNoTransferSubmission([&]()
		{
			auto first = importer->LoadCpuTexture(fixture.m_id);
			Require(static_cast<bool>(first), "CPU-only requests must return a task");
			decode.WaitDecoded(1);
			std::array<Tasks::TaskPtr<TextureImporter::CpuTextureSnapshot>, 8> requests;
			std::array<std::jthread, 8> callers;
			std::barrier start(static_cast<ptrdiff_t>(callers.size()));
			for (size_t index = 0; index < callers.size(); ++index)
				callers[index] = std::jthread([&, index]()
				{
					start.arrive_and_wait();
					requests[index] = importer->LoadCpuTexture(fixture.m_id);
				});
			for (auto& caller : callers) caller.join();
			for (const auto& request : requests)
				Require(request == first, "concurrent CPU readers must share the pending decode for one source revision");
			decode.Release();
			first->Wait();
			const auto pixels = first->GetResult().m_pixels;
			Require(pixels && pixels->Num() == 4 && (*pixels)[0] == 255 && (*pixels)[2] == 0,
				"CPU-only decoding must publish the real RGBA pixels without a GPU texture");
			importer->CollectGarbage();
			Require(importer->LoadCpuTexture(fixture.m_id) == first,
				"collecting completed GPU promises must not discard the CPU image cache");
			fixture.Write(0, 255);
			auto changed = importer->LoadCpuTexture(fixture.m_id);
			changed->Wait();
			Require(changed != first && changed->GetResult().m_pixels != pixels &&
				(*changed->GetResult().m_pixels)[2] == 255 && (*pixels)[0] == 255,
				"a new source revision must not mutate retained pixels from the preceding revision");
			auto metadata = fixture.m_info->Serialize();
			metadata["format"] = RHI::ETextureFormat::R32G32B32A32_SFLOAT;
			fixture.m_info->Deserialize(metadata);
			auto floating = importer->LoadCpuTexture(fixture.m_id);
			floating->Wait();
			Require(floating != changed && floating->GetResult().m_source.m_bDecodeAsFloat && floating->GetResult().m_pixels &&
				floating->GetResult().m_pixels->Num() == 4 * sizeof(float),
				"decode settings must participate in the CPU cache key even when the file revision is unchanged");
			const auto lastWrite = std::filesystem::last_write_time(fixture.m_path);
			{
				std::ofstream output(fixture.m_path, std::ios::binary);
				output << "not an image";
			}
			std::filesystem::last_write_time(fixture.m_path, lastWrite + std::chrono::seconds(1));
			auto failed = importer->LoadCpuTexture(fixture.m_id);
			failed->Wait();
			Require(!failed->GetResult().m_pixels && importer->LoadCpuTexture(fixture.m_id) == failed,
				"failed CPU decodes must be cached for their revision instead of retried by every reader");
			fixture.Write(255, 0);
			auto repaired = importer->LoadCpuTexture(fixture.m_id);
			repaired->Wait();
			Require(repaired != failed && repaired->GetResult().m_pixels &&
				importer->GetTextureSamplersCount() == samplerCount && !importer->GetLoadedTexture(fixture.m_id),
				"a repaired revision must decode without registering a rendered texture or bindless sampler");
		});
		decode.CheckWorker(5);
	}

	void TestCpuOnlySourceChangesDuringDecode(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "CpuOnlyChangedWhilePending");
		DecodeProbe decode(fixture.m_id, true);
		auto* importer = App::GetSubmodule<TextureImporter>();
		auto first = importer->LoadCpuTexture(fixture.m_id);
		decode.WaitDecoded(1);
		fixture.Write(0, 255);
		auto changed = importer->LoadCpuTexture(fixture.m_id);
		changed->Wait();
		Require(changed != first && changed->GetResult().m_pixels && !first->IsFinished(),
			"the new CPU source must decode independently of a superseded pending request");
		decode.Release();
		first->Wait();
		Require(!first->GetResult().m_pixels && importer->LoadCpuTexture(fixture.m_id) == changed,
			"a stale completion must neither publish pixels nor replace the current cached request");
		decode.CheckWorker(2);
	}

	void TestCpuEnrichment(const std::filesystem::path& workspace, bool collectPromises)
	{
		TextureFixture fixture(workspace, collectPromises ? "CpuAfterGc" : "CpuBeforeGc");
		DecodeProbe decode(fixture.m_id);
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture) && texture && texture->GetRHI(),
			"fixture must load a real GPU texture");
		Require(!texture->HasCpuData(), "cold load must honor disabled CPU retention");
		const auto rhi = texture->GetRHI();
		const auto slot = importer->GetTextureIndex(fixture.m_id);
		const auto slots = importer->GetTextureSamplersCount();
		const auto bindings = importer->GetTextureSamplersSnapshot({ static_cast<uint32_t>(slot) });
		if (collectPromises) importer->CollectGarbage();

		fixture.KeepCpu(true);
		TexturePtr upgraded;
		auto load = importer->LoadTexture(fixture.m_id, upgraded);
		Require(load.IsValid(), "CPU enrichment must produce a task");
		load->Wait();
		const bool identity = upgraded == texture && load->GetResult() == texture &&
			importer->GetLoadedTexture(fixture.m_id) == texture && texture->GetRHI() == rhi &&
			importer->GetTextureIndex(fixture.m_id) == slot && importer->GetTextureSamplersCount() == slots;
		Require(identity, "CPU enrichment must retain Texture, GPU image and sampler slot identity");
		Require(texture->HasCpuData() && texture->GetDecodedData().Num() == 4 &&
			texture->GetDecodedData()[0] == 255 && texture->GetDecodedData()[2] == 0,
			"CPU enrichment must complete even while the finished cold-load promise is cached");
		const auto enriched = importer->GetTextureSamplersSnapshot({ static_cast<uint32_t>(slot) });
		Require(enriched.m_descriptorRevision == bindings.m_descriptorRevision &&
			enriched.m_slots[0].m_contentRevision == bindings.m_slots[0].m_contentRevision,
			"CPU enrichment must not update descriptors");
		importer->CollectGarbage();
		TexturePtr repeated;
		Require(importer->LoadTexture_Immediate(fixture.m_id, repeated) && repeated == texture &&
			importer->GetTextureSamplersCount() == slots && repeated->GetRHI() == rhi,
			"repeated CPU requests must reuse the enriched texture");
		decode.CheckWorker(2);
	}

	void TestPendingCpuRequest(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "CpuDuringLoad");
		auto* importer = App::GetSubmodule<TextureImporter>();
		DecodeProbe decode(fixture.m_id, true);
		const auto slots = importer->GetTextureSamplersCount();
		TexturePtr texture;
		auto cold = importer->LoadTexture(fixture.m_id, texture);
		decode.WaitDecoded(1);
		fixture.KeepCpu(true);
		TexturePtr enriched, repeated;
		auto upgrade = importer->LoadTexture(fixture.m_id, enriched);
		auto duplicate = importer->LoadTexture(fixture.m_id, repeated);
		Require(upgrade != cold && duplicate == upgrade && enriched == texture && repeated == texture,
			"a late CPU request must chain after cold load and coalesce subsequent requests");
		importer->CollectGarbage();
		Require(importer->GetLoadPromise(fixture.m_id) == upgrade && !texture->HasCpuData(),
			"GC must retain the pending CPU publication; readers must not see a partial buffer");
		decode.Release();
		upgrade->Wait();
		Require(upgrade->GetResult() == texture && texture->HasCpuData() &&
			texture->GetDecodedData()[0] == 255 && importer->GetTextureSamplersCount() == slots + 1,
			"pending cold load plus CPU request must publish one texture and one slot");
		decode.CheckWorker(2);
	}

	void TestReloadOrdering(const std::filesystem::path& workspace, bool missingMiddle)
	{
		TextureFixture fixture(workspace, missingMiddle ? "MissingMiddle" : "ReloadOrder");
		fixture.KeepCpu(true);
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture), "ordering fixture must load");
		const auto slot = importer->GetTextureIndex(fixture.m_id);
		const auto slots = importer->GetTextureSamplersCount();
		DecodeProbe decode(fixture.m_id, true);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto first = importer->GetLoadPromise(fixture.m_id);
		decode.WaitDecoded(1);
		Tasks::TaskPtr<TexturePtr> missing;
		if (missingMiddle)
		{
			const auto saved = fixture.m_path.string() + ".saved";
			std::filesystem::rename(fixture.m_path, saved);
			importer->OnUpdateAssetInfo(fixture.m_info, true);
			missing = importer->GetLoadPromise(fixture.m_id);
			Require(missing && missing != first && !missing->IsFinished(),
				"a rejected reload must remain ordered after the held previous publication");
			std::filesystem::rename(saved, fixture.m_path);
		}
		fixture.Clamp(RHI::ETextureClamping::Clamp);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto latest = importer->GetLoadPromise(fixture.m_id);
		const uint32_t requests = 2;
		if (App::GetSubmodule<Tasks::Scheduler>()->GetNumThreads(EThreadType::Worker) > 1)
		{
			decode.WaitDecoded(requests);
			std::this_thread::sleep_for(std::chrono::milliseconds(30));
		}
		const bool stayedPending = latest != first && !latest->IsFinished();
		Require(App::GetSubmodule<AssetRegistry>()->IsAssetExpired(fixture.m_info),
			"a held texture publication must not be acknowledged by an earlier request");
		decode.Release();
		latest->Wait();
		first->Wait();
		App::GetSubmodule<Tasks::Scheduler>()->WaitIdle(
			{ EThreadType::Worker, EThreadType::Render, EThreadType::RHI });
		Require(stayedPending && latest->GetResult() == texture &&
			texture->GetRHI()->GetClamping() == RHI::ETextureClamping::Clamp &&
			texture->HasCpuData() && importer->GetTextureIndex(fixture.m_id) == slot &&
			importer->GetTextureSamplersCount() == slots,
			"reload publication must follow request order even when newer decoding finishes first");
		if (missing) Require(!missing->GetResult(), "a missing source must fail without breaking the publication chain");
		Require(!App::GetSubmodule<AssetRegistry>()->IsAssetExpired(fixture.m_info),
			"the latest successful reload must acknowledge its source despite superseded failures");
		decode.CheckWorker(requests);
	}

	void TestSourceChangedBeforePublication(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "SourceChangedBeforePublication");
		fixture.KeepCpu(true);
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture), "publication fixture must load");
		const auto image = texture->GetRHI();
		const auto slot = static_cast<uint32_t>(importer->GetTextureIndex(fixture.m_id));
		const auto bindings = importer->GetTextureSamplersSnapshot({ slot });
		DecodeProbe decode(fixture.m_id, true);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto first = importer->GetLoadPromise(fixture.m_id);
		decode.WaitDecoded(1);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto latest = importer->GetLoadPromise(fixture.m_id);
		if (App::GetSubmodule<Tasks::Scheduler>()->GetNumThreads(EThreadType::Worker) > 1)
		{
			decode.WaitDecoded(2);
		}
		fixture.Write(0, 255);
		decode.Release();
		latest->Wait();
		const auto unchanged = importer->GetTextureSamplersSnapshot({ slot });
		Require(!first->GetResult() && !latest->GetResult() && texture->GetRHI() == image &&
			texture->GetDecodedData()[0] == 255 && unchanged.m_descriptorRevision == bindings.m_descriptorRevision &&
			unchanged.m_slots[0].m_contentRevision == bindings.m_slots[0].m_contentRevision,
			"a source change while publication is queued must retain the last good pixels and descriptors");
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto retry = importer->GetLoadPromise(fixture.m_id);
		retry->Wait();
		Require(retry->GetResult() == texture && texture->GetDecodedData()[2] == 255 &&
			importer->GetTextureIndex(fixture.m_id) == slot,
			"the changed source must remain reloadable in the same sampler slot");
		decode.CheckWorker(3);
	}

	void TestEnrichmentAndReload(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "CpuAndReload");
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture), "overlap fixture must load");
		const auto slot = importer->GetTextureIndex(fixture.m_id);
		const auto slots = importer->GetTextureSamplersCount();
		fixture.KeepCpu(true);
		DecodeProbe decode(fixture.m_id, true);
		TexturePtr enriched;
		auto old = importer->LoadTexture(fixture.m_id, enriched);
		decode.WaitDecoded(1);
		fixture.Write(0, 255);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto latest = importer->GetLoadPromise(fixture.m_id);
		decode.Release();
		latest->Wait();
		Require(!old->GetResult() && latest->GetResult() == texture && enriched == texture &&
			texture->HasCpuData() && texture->GetDecodedData()[0] == 0 && texture->GetDecodedData()[2] == 255 &&
			importer->GetTextureIndex(fixture.m_id) == slot && importer->GetTextureSamplersCount() == slots,
			"an obsolete CPU decode must not overwrite a newer hot reload");
		decode.CheckWorker(2);
	}

	void TestNativeUploadFailure(const std::filesystem::path& workspace)
	{
		auto* importer = App::GetSubmodule<TextureImporter>();
		auto* registry = App::GetSubmodule<AssetRegistry>();
		for (auto error : { VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY })
		{
			TextureFixture fixture(workspace, "NativeUploadFailure" + std::to_string(error));
			fixture.KeepCpu(true);
			fixture.SaveMetadata();
			const auto slots = importer->GetTextureSamplersCount();
			TexturePtr texture;
			Tests::RequireWorkerUploadRefusal([&]()
			{
				Require(!importer->LoadTexture_Immediate(fixture.m_id, texture), "native upload refusal must fail the actual cold texture task");
			}, error);
			Require(texture && !texture->GetRHI() && !texture->HasCpuData() && importer->GetTextureSamplersCount() == slots,
				"refused cold upload must not publish GPU/CPU data or reserve a sampler slot");
			const auto retained = texture;
			Require(importer->LoadTexture_Immediate(fixture.m_id, texture) && texture == retained && texture->HasCpuData() &&
				importer->GetTextureSamplersCount() == slots + 1, "unchanged cold input must retry on the same Texture object");
			const auto image = texture->GetRHI();
			Tests::RequireTexturePixels(image, { 0xff0000ffu });
			const auto slot = static_cast<uint32_t>(importer->GetTextureIndex(fixture.m_id));
			const auto before = importer->GetTextureSamplersSnapshot({ slot });
			const auto cpuPixels = texture->GetDecodedData().GetData();
			fixture.Write(0, 255, 3);
			Tests::RequireWorkerUploadRefusal([&]()
			{
				Require(!App::UpdateAsset(fixture.m_id.ToString().c_str()), "native upload refusal must fail the actual registry reload");
			}, error);
			const auto failed = importer->GetTextureSamplersSnapshot({ slot });
			Require(texture->GetRHI() == image && texture->GetDecodedData().GetData() == cpuPixels && texture->GetWidth() == 1 &&
				importer->GetTextureIndex(fixture.m_id) == slot && importer->GetTextureSamplersCount() == slots + 1 &&
				failed.m_descriptorRevision == before.m_descriptorRevision &&
				failed.m_slots[0].m_contentRevision == before.m_slots[0].m_contentRevision && registry->IsAssetExpired(fixture.m_info),
				"refused reload must retain CPU/GPU pixels, dimensions, slot and descriptor revisions without acknowledging the source");
			Tests::RequireTexturePixels(image, { 0xff0000ffu });
			Require(App::UpdateAsset(fixture.m_id.ToString().c_str()) && importer->GetLoadedTexture(fixture.m_id) == texture &&
				texture->GetRHI() != image && texture->GetWidth() == 3 && texture->GetDecodedData().Num() == 12 &&
				texture->GetDecodedData()[2] == 255 && !registry->IsAssetExpired(fixture.m_info),
				"unchanged reload input must publish the replacement and acknowledge it only after successful native initialization");
			Tests::RequireTexturePixels(texture->GetRHI(), TVector<uint32_t>(3, 0xffff0000u));
			Tests::RequireTexturePixels(image, { 0xff0000ffu });
			TexturePtr warm;
			Require(importer->LoadTexture_Immediate(fixture.m_id, warm) && warm == texture &&
				importer->GetTextureIndex(fixture.m_id) == slot && importer->GetTextureSamplersCount() == slots + 1,
				"warm loads must reuse the accepted Texture object and sampler slot");
		}
		std::cout << "Texture importer native initialization: cold/reload refusal, retained CPU/GPU/descriptors, same-source retry and all pixels passed\n";
	}

	void TestColdFailureRetry(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "ColdFailure");
		auto* importer = App::GetSubmodule<TextureImporter>();
		{
			std::ofstream invalid(fixture.m_path, std::ios::binary);
			invalid << "not an image";
		}
		const auto slots = importer->GetTextureSamplersCount();
		DecodeProbe decode(fixture.m_id);
		TexturePtr texture;
		Require(!importer->LoadTexture_Immediate(fixture.m_id, texture) && texture &&
			!texture->GetRHI() && !texture->HasCpuData() && importer->GetTextureSamplersCount() == slots,
			"failed cold decode must not report success or reserve a texture slot");
		const auto failedTexture = texture;
		fixture.Write(255, 0);
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture) && texture == failedTexture &&
			texture->GetRHI() && importer->GetTextureSamplersCount() == slots + 1,
			"cold loading must retry a completed failure without changing object identity");
		decode.CheckWorker(2);
	}

	void TestFirstCpuPublication(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "CpuPublication");
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture), "CPU publication fixture must load");
		fixture.KeepCpu(true);
		DecodeProbe decode(fixture.m_id, true);
		TexturePtr enriched;
		auto task = importer->LoadTexture(fixture.m_id, enriched);
		decode.WaitDecoded(1);
		std::atomic<bool> completePixels{ false };
		std::jthread read([&](std::stop_token stop)
			{
				while (!texture->HasCpuData() && !stop.stop_requested()) std::this_thread::yield();
				if (texture->HasCpuData())
				{
					const auto& pixels = texture->GetDecodedData();
					completePixels = pixels.Num() == 4 && pixels[0] == 255 && pixels[1] == 0 &&
						pixels[2] == 0 && pixels[3] == 255;
				}
			});
		decode.Release();
		task->Wait();
		read.request_stop();
		read.join();
		Require(task->GetResult() == texture && completePixels.load(),
			"first CPU readiness must publish the complete pixel vector to an existing reader");
		decode.CheckWorker(1);
	}

	void TestSourceMismatchAndFailure(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "SourceMismatch");
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture), "mismatch fixture must load");
		const auto originalRhi = texture->GetRHI();
		const auto slot = static_cast<uint32_t>(importer->GetTextureIndex(fixture.m_id));
		const auto slots = importer->GetTextureSamplersCount();
		const auto descriptor = importer->GetTextureSamplersSnapshot({ slot }).m_descriptorRevision;
		fixture.Write(0, 255);
		fixture.KeepCpu(true);
		DecodeProbe decode(fixture.m_id);
		TexturePtr enriched;
		auto mismatch = importer->LoadTexture(fixture.m_id, enriched);
		mismatch->Wait();
		Require(!mismatch->GetResult() && enriched == texture && !texture->HasCpuData() &&
			texture->GetRHI() == originalRhi && importer->GetTextureSamplersSnapshot({ slot }).m_descriptorRevision == descriptor,
			"CPU enrichment must not combine new source pixels with an older GPU image");
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto updated = importer->GetLoadPromise(fixture.m_id);
		updated->Wait();
		Require(updated->GetResult() == texture && texture->HasCpuData() && texture->GetDecodedData()[2] == 255,
			"explicit reload must recover the mismatched CPU source");
		const auto goodRhi = texture->GetRHI();
		const auto goodRevision = importer->GetTextureSamplersSnapshot({ slot }).m_descriptorRevision;
		{
			std::ofstream invalid(fixture.m_path, std::ios::binary);
			invalid << "not an image";
		}
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto failed = importer->GetLoadPromise(fixture.m_id);
		failed->Wait();
		Require(!failed->GetResult() && texture->GetRHI() == goodRhi && texture->GetDecodedData()[2] == 255 &&
			importer->GetTextureSamplersSnapshot({ slot }).m_descriptorRevision == goodRevision,
			"failed reload must preserve the last good GPU texture, descriptors and CPU pixels");
		importer->CollectGarbage();
		fixture.Write(255, 0);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto retry = importer->GetLoadPromise(fixture.m_id);
		retry->Wait();
		Require(retry->GetResult() == texture && texture->GetDecodedData()[0] == 255 &&
			importer->GetTextureIndex(fixture.m_id) == slot && importer->GetTextureSamplersCount() == slots,
			"reload must retry successfully after failure and promise collection");
		decode.CheckWorker(4);
	}

	void TestRegistryReloadFailure(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "RegistryTextureRetry");
		fixture.KeepCpu(true);
		fixture.SaveMetadata();
		auto* registry = App::GetSubmodule<AssetRegistry>();
		auto* importer = App::GetSubmodule<TextureImporter>();
		Require(App::UpdateAsset(fixture.m_id.ToString().c_str()), "texture metadata must become current");
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture) && texture->HasCpuData(),
			"registry retry fixture must load retained CPU pixels and a GPU image");
		const auto rhi = texture->GetRHI();
		const auto slot = static_cast<uint32_t>(importer->GetTextureIndex(fixture.m_id));
		const auto slots = importer->GetTextureSamplersCount();
		const auto bindings = importer->GetTextureSamplersSnapshot({ slot });
		auto capture = importer->CaptureCpuTextures({ texture });
		capture->Wait();
		const auto previous = capture->GetResult()[0];
		DecodeProbe decode(fixture.m_id);
		{
			std::ofstream invalid(fixture.m_path, std::ios::binary);
			invalid << "not an image";
		}
		const bool updated = App::UpdateAsset(fixture.m_id.ToString().c_str());
		const auto failed = importer->GetLoadPromise(fixture.m_id);
		Require(failed && failed->IsFinished() && !failed->GetResult() && texture->GetRHI() == rhi &&
			texture->GetDecodedData().GetData() == previous.m_pixels->GetData() &&
			importer->GetTextureSamplersSnapshot({ slot }).m_descriptorRevision == bindings.m_descriptorRevision,
			"a failed targeted texture reload must retain the GPU image, descriptor and CPU pixels");
		Require(!updated && registry->IsAssetExpired(fixture.m_info),
			"a failed texture publication must not acknowledge the source revision in the asset cache");
		const auto failedTime = std::filesystem::last_write_time(fixture.m_path);
		const auto failedSize = std::filesystem::file_size(fixture.m_path);
		Require(registry->GetOrLoadFile(fixture.m_path.string()) == fixture.m_id,
			"retrying LoadFile must preserve the registered texture ID");
		const auto repeated = importer->GetLoadPromise(fixture.m_id);
		Require(repeated && repeated != failed && repeated->IsFinished() && !repeated->GetResult() &&
			registry->IsAssetExpired(fixture.m_info) &&
			std::filesystem::last_write_time(fixture.m_path) == failedTime &&
			std::filesystem::file_size(fixture.m_path) == failedSize,
			"the same failed texture file must be retried without an external edit");
		fixture.Write(0, 255, 3);
		Require(App::UpdateAsset(fixture.m_id.ToString().c_str()) && !registry->IsAssetExpired(fixture.m_info),
			"successful texture publication must acknowledge its repaired source");
		Require(importer->GetLoadedTexture(fixture.m_id) == texture && texture->GetRHI() != rhi &&
			texture->GetWidth() == 3 && texture->GetDecodedData().Num() == 12 &&
			texture->GetDecodedData()[2] == 255 && (*previous.m_pixels)[0] == 255 &&
			importer->GetTextureIndex(fixture.m_id) == slot && importer->GetTextureSamplersCount() == slots,
			"texture retry must preserve object and slot identity without overwriting retained snapshots");
		const auto repaired = texture->GetRHI();
		Require(registry->GetOrLoadFile(fixture.m_path.string()) == fixture.m_id && texture->GetRHI() == repaired,
			"an acknowledged texture must not reload again without a change");
		const auto sourceTime = std::filesystem::last_write_time(fixture.m_path);
		const auto sourceSize = std::filesystem::file_size(fixture.m_path);
		fixture.Clamp(RHI::ETextureClamping::Clamp);
		fixture.SaveMetadata();
		Require(App::UpdateAsset(fixture.m_id.ToString().c_str()) && !registry->IsAssetExpired(fixture.m_info) &&
			texture->GetRHI()->GetClamping() == RHI::ETextureClamping::Clamp &&
			texture->GetDecodedData()[2] == 255 &&
			std::filesystem::last_write_time(fixture.m_path) == sourceTime &&
			std::filesystem::file_size(fixture.m_path) == sourceSize,
			"metadata-only texture reload must acknowledge the new sampler without changing the image source");
		decode.CheckWorker(4);
		std::cout << "Texture registry reload: failed/metadata-only revisions, unchanged-source retry and retained resources passed\n";
	}

	void TestTextureScanFailure(const std::filesystem::path& workspace)
	{
		TextureFixture failing(workspace, "TextureScanFailing"), independent(workspace, "TextureScanIndependent");
		for (auto* fixture : { &failing, &independent })
		{
			fixture->KeepCpu(true);
			fixture->SaveMetadata();
		}
		auto* registry = App::GetSubmodule<AssetRegistry>();
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture, other;
		Require(importer->LoadTexture_Immediate(failing.m_id, texture) &&
			importer->LoadTexture_Immediate(independent.m_id, other), "scan fixtures must load");
		const auto slot = static_cast<uint32_t>(importer->GetTextureIndex(failing.m_id));
		auto scan = [&]()
		{
			auto* scheduler = App::GetSubmodule<Tasks::Scheduler>();
			scheduler->WaitIdle({ EThreadType::Worker, EThreadType::Render, EThreadType::RHI });
			const bool scanned = registry->ScanContentFolder();
			scheduler->WaitIdle({ EThreadType::Worker, EThreadType::Render, EThreadType::RHI });
			const bool completed = registry->CompleteScanProcessing();
			failing.m_info = registry->GetAssetInfoPtr<TextureAssetInfoPtr>(failing.m_id);
			independent.m_info = registry->GetAssetInfoPtr<TextureAssetInfoPtr>(independent.m_id);
			return scanned && completed;
		};
		struct RestoreLazyLoading
		{
			bool m_previous = g_bUseLazyAssetInfoLoading;
			~RestoreLazyLoading() { g_bUseLazyAssetInfoLoading = m_previous; }
		} restoreLazyLoading;
		uint8_t blue = 32;
		for (bool lazy : { false, true })
		{
			g_bUseLazyAssetInfoLoading = lazy;
			Require(scan(), "texture scan fixture must start from an acknowledged registry");
			const auto goodRhi = texture->GetRHI();
			const auto slotRevision = importer->GetTextureSamplersSnapshot({ slot }).m_slots[0].m_contentRevision;
			auto capture = importer->CaptureCpuTextures({ texture });
			capture->Wait();
			const auto pixels = capture->GetResult()[0].m_pixels;
			{
				std::ofstream invalid(failing.m_path, std::ios::binary);
				invalid << "not an image";
			}
			independent.Write(0, blue);
			Require(!scan(), "one failed texture publication must fail scan completion");
			Require(failing.m_info && independent.m_info && registry->IsAssetExpired(failing.m_info) &&
				!registry->IsAssetExpired(independent.m_info) && other->GetDecodedData()[2] == blue &&
				texture->GetRHI() == goodRhi && texture->GetDecodedData().GetData() == pixels->GetData() &&
				importer->GetTextureSamplersSnapshot({ slot }).m_slots[0].m_contentRevision == slotRevision,
				"failed scans must preserve old texture state and acknowledge independent successful textures");
			const auto otherRhi = other->GetRHI();
			failing.Write(0, blue, 2);
			Require(scan() && !registry->IsAssetExpired(failing.m_info) && texture->GetWidth() == 2 &&
				texture->GetDecodedData()[2] == blue && other->GetRHI() == otherRhi &&
				importer->GetTextureIndex(failing.m_id) == slot,
				"repair scan must retry the failed texture without rebuilding the successful one");
			blue += 32;
		}
		std::cout << "Texture scan reload: eager/lazy failure, independent acknowledgement and repair passed\n";
	}

	void TestCpuSnapshotDuringReload(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "SnapshotDuringReload");
		fixture.KeepCpu(true);
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture), "snapshot fixture must load");
		DecodeProbe decode(fixture.m_id, true);
		fixture.Write(0, 255, 2);
		fixture.Clamp(RHI::ETextureClamping::Clamp);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto reload = importer->GetLoadPromise(fixture.m_id);
		decode.WaitDecoded(1);

		auto allocator = App::GetSubmodule<MaterialImporter>()->GetAllocator();
		auto material = MaterialPtr::Make(allocator, FileId{});
		material->SetSampler("baseColorSampler"_h, texture);
		Raytracing::PathTracer::MaterialSnapshots snapshots;
		std::atomic<bool> captured{ false };
		std::jthread capture([&]()
			{
				snapshots = Raytracing::PathTracer::CaptureMaterials({ material });
				captured = true;
			});
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (!captured && TextureImporterTestAccess::GetLastAccess(*importer, fixture.m_id) == reload &&
			std::chrono::steady_clock::now() < until) std::this_thread::yield();
		const bool capturedBeforePublication = captured;
		const auto registeredCapture = TextureImporterTestAccess::GetLastAccess(*importer, fixture.m_id);
		decode.Release();
		capture.join();
		reload->Wait();
		material.DestroyObject(allocator);
		Require(registeredCapture && registeredCapture != reload && !capturedBeforePublication,
			"CPU texture capture must join the preceding reload publication");
		Require(snapshots.Num() == 1 && snapshots[0]->m_samplers.Num() == 1,
			"actual material capture must retain its sampler");
		const auto& sampler = snapshots[0]->m_samplers[0].m_second;
		Require(sampler.m_clamping == RHI::ETextureClamping::Clamp &&
			sampler.m_texture->m_width == 2 && sampler.m_texture->m_height == 1 &&
			sampler.m_texture->m_data && sampler.m_texture->m_data->Num() == 8 && (*sampler.m_texture->m_data)[2] == 255,
			"capture must observe one completed texture state, including pixels and clamping");
		Require(sampler.m_texture->m_data->GetData() == texture->GetDecodedData().GetData(),
			"capturing resident pixels must retain the immutable buffer without copying it");
		fixture.Write(255, 0);
		fixture.Clamp(RHI::ETextureClamping::Repeat);
		importer->OnUpdateAssetInfo(fixture.m_info, true);
		auto next = importer->GetLoadPromise(fixture.m_id);
		next->Wait();
		Require(next->GetResult() == texture && texture->GetDecodedData()[0] == 255 &&
			texture->GetWidth() == 1 && sampler.m_texture->m_width == 2 &&
			(*sampler.m_texture->m_data)[2] == 255 && sampler.m_clamping == RHI::ETextureClamping::Clamp,
			"later reloads must not change already captured texture pixels or sampler state");
		std::cout << "Texture CPU capture: ordered reload, coherent pixels/clamping and retained snapshot passed\n";
	}

	void TestCpuSnapshotBatchOrdering(const std::filesystem::path& workspace)
	{
		TextureFixture first(workspace, "SnapshotBatchFirst"), second(workspace, "SnapshotBatchSecond");
		first.KeepCpu(true);
		second.KeepCpu(true);
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr firstTexture, secondTexture;
		Require(importer->LoadTexture_Immediate(first.m_id, firstTexture) &&
			importer->LoadTexture_Immediate(second.m_id, secondTexture), "batch fixtures must load");
		DecodeProbe decode(second.m_id, true);
		second.Write(0, 255, 2);
		second.Clamp(RHI::ETextureClamping::Clamp);
		importer->OnUpdateAssetInfo(second.m_info, true);
		auto secondReload = importer->GetLoadPromise(second.m_id);
		decode.WaitDecoded(1);
		auto captured = importer->CaptureCpuTextures({ firstTexture, secondTexture, firstTexture, {} });
		importer->CollectGarbage();
		Require(!captured->IsFinished() && !importer->GetLoadPromise(first.m_id) &&
			importer->GetLoadPromise(second.m_id) == secondReload,
			"pending captures must survive GC without replacing typed load results");

		first.Write(0, 255);
		importer->OnUpdateAssetInfo(first.m_info, true);
		auto firstReload = importer->GetLoadPromise(first.m_id);
		auto later = importer->CaptureCpuTextures({ firstTexture, secondTexture });
		if (App::GetSubmodule<Tasks::Scheduler>()->GetNumThreads(EThreadType::Worker) > 1)
		{
			decode.WaitOtherDecoded();
		}
		decode.Release();
		later->Wait();
		const auto& before = captured->GetResult();
		const auto& after = later->GetResult();
		Require(before.Num() == 4 && before[0].m_pixels && (*before[0].m_pixels)[0] == 255 &&
			before[0].m_clamping == RHI::ETextureClamping::Repeat &&
			before[1].m_pixels && (*before[1].m_pixels)[2] == 255 && before[1].m_width == 2 &&
			before[1].m_clamping == RHI::ETextureClamping::Clamp &&
			before[2].m_pixels == before[0].m_pixels && !before[3].m_pixels,
			"one batch must follow earlier writes and precede later writes for every selected texture");
		Require(after.Num() == 2 && after[0].m_pixels && (*after[0].m_pixels)[2] == 255 &&
			after[1].m_pixels == before[1].m_pixels && firstReload->GetResult() == firstTexture &&
			secondReload->GetResult() == secondTexture,
			"a subsequent capture must observe the next publication without changing the first snapshot");
		importer->CollectGarbage();
		auto empty = importer->CaptureCpuTextures({});
		Require(empty->IsFinished() && empty->GetResult().IsEmpty(), "an empty capture must be ready without queue work");
		std::cout << "Texture CPU capture: batched read/write ordering, GC, duplicate and empty slots passed\n";
	}

	void TestReloadGcStress(const std::filesystem::path& workspace)
	{
		TextureFixture fixture(workspace, "ReloadGcStress");
		auto* importer = App::GetSubmodule<TextureImporter>();
		TexturePtr texture;
		Require(importer->LoadTexture_Immediate(fixture.m_id, texture), "GC fixture must load");
		const auto slots = importer->GetTextureSamplersCount();
		DecodeProbe decode(fixture.m_id, true);
		std::jthread collect([&](std::stop_token stop)
			{
				while (!stop.stop_requested())
				{
					importer->CollectGarbage();
					std::this_thread::yield();
				}
			});
		for (uint32_t i = 0; i < 24; ++i)
		{
			fixture.Clamp(i % 2 ? RHI::ETextureClamping::Clamp : RHI::ETextureClamping::Repeat);
			importer->OnUpdateAssetInfo(fixture.m_info, true);
		}
		auto last = importer->GetLoadPromise(fixture.m_id);
		Require(last.IsValid() && !last->IsFinished(), "GC must retain the latest pending reload");
		collect.request_stop();
		collect.join();
		decode.Release();
		last->Wait();
		Require(last->GetResult() == texture && texture->GetRHI()->GetClamping() == RHI::ETextureClamping::Clamp &&
			importer->GetTextureSamplersCount() == slots, "concurrent promise GC must preserve reload order and slot ownership");
		decode.CheckWorker(24);
	}
	void TestRenderTextureAsset(const std::filesystem::path& workspace)
	{
		const std::string utf8Name = "Render Texture \xC3\xA9\xE6\xB8\xAC\xE8\xAF\x95";
		const auto contentDir = workspace / "Content";
		std::filesystem::create_directories(contentDir);
		const auto rtPath = contentDir / Workspace::PathFromUtf8(utf8Name + ".rendertexture");

		RenderTextureDescriptor desc;
		desc.m_version = 1;
		desc.m_width = 4;
		desc.m_height = 3;
		desc.m_format = RHI::ETextureFormat::R8G8B8A8_UNORM;

		auto writeDocument = [&](const std::string_view yaml)
		{
			const bool existed = std::filesystem::exists(rtPath);
			const auto prevTime = existed ? std::filesystem::last_write_time(rtPath) : std::filesystem::file_time_type{};
			std::ofstream out(rtPath, std::ios::binary);
			out.write(yaml.data(), static_cast<std::streamsize>(yaml.size()));
			out.close();
			Require(static_cast<bool>(out), "write must succeed");
			if (existed && std::filesystem::last_write_time(rtPath) <= prevTime)
			{
				std::filesystem::last_write_time(rtPath, prevTime + std::chrono::seconds(1));
			}
		};

		writeDocument(YAML::Dump(desc.Serialize()));

		const auto fileId = FileId::CreateNewFileId();
		TextureAssetInfo assetInfo;
		auto meta = assetInfo.Serialize();
		meta["fileId"] = fileId;
		meta["filename"] = Workspace::PathToUtf8(rtPath.filename());
		meta["bShouldKeepCpuBuffers"] = true;
		meta["bShouldGenerateMips"] = false;
		{
			auto metaPath = rtPath;
			metaPath += ".asset";
			std::ofstream out(metaPath);
			out << meta;
			Require(static_cast<bool>(out), "asset sidecar must be written");
		}

		auto* registry = App::GetSubmodule<AssetRegistry>();
		Require(registry->GetOrLoadFile(Workspace::PathToUtf8(rtPath)) == fileId,
			"rendertexture must register");
		auto info = registry->GetAssetInfoPtr<TextureAssetInfoPtr>(fileId);
		Require(info != nullptr, "asset info must resolve");

		auto* importer = App::GetSubmodule<TextureImporter>();
		const uint32_t slotsBefore = importer->GetTextureSamplersCount();

		TexturePtr texture{};
		Require(importer->LoadTexture_Immediate(fileId, texture), "rendertexture must load");
		Require(static_cast<bool>(texture), "texture ptr must be valid");

		auto rhi = texture->GetRHI();
		Require(static_cast<bool>(rhi), "GPU image must exist");
		auto rt = rhi.DynamicCast<RHI::RHIRenderTarget>();
		Require(static_cast<bool>(rt), "GPU image must be render target");

		const auto extent = rt->GetExtent();
		Require(extent.x == 4 && extent.y == 3, "extent must be 4x3");
		Require(rt->GetMsaaSamples() == RHI::EMsaaSamples::Samples_1, "MSAA must be 1");
		Require(rt->GetFormat() == RHI::ETextureFormat::R8G8B8A8_UNORM, "format must be RGBA8");
		Require(!texture->HasCpuData(), "rendertexture must have no CPU data");
		Require(texture->GetMipLevels() == 1, "mip levels must be 1");

		const uint32_t slot = importer->GetTextureIndex(fileId);
		Require(TextureImporter::IsUserTextureSamplerIndexValid(slot), "slot index must be valid");
		Require(importer->GetTextureSamplersCount() == slotsBefore + 1, "slot count must increment");

		auto snap = importer->GetTextureSamplersSnapshot({static_cast<uint32_t>(slot)});
		Require(snap.m_slots.Num() == 1, "snapshot must have one slot");
		Require(snap.m_slots[0].m_texture == rhi, "slot texture must match GPU ref");
		const auto revBefore = snap.m_slots[0].m_contentRevision;

		auto& driver = *RHI::Renderer::GetDriver();
		auto commands = RHI::Renderer::GetDriverCommands();
		auto cmd = driver.CreateCommandList(false, RHI::ECommandListQueue::Graphics);
		commands->BeginCommandList(cmd, true);
		commands->ImageMemoryBarrier(cmd, rhi, RHI::EImageLayout::TransferDstOptimal);
		commands->ClearImage(cmd, rhi, glm::vec4(1.0f, 0.0f, 0.0f, 1.0f));
		commands->ImageMemoryBarrier(cmd, rhi, RHI::EImageLayout::ShaderReadOnlyOptimal);
		commands->EndCommandList(cmd);
		Require(driver.SubmitCommandList_Immediate(cmd), "submit must succeed");

		Tests::RequireTexturePixels(rhi, TVector<uint32_t>(12, 0xff0000ffu));

		Require(!importer->LoadCpuTexture(fileId), "CPU load must be rejected for RT");
		TextureImporter::ByteCode cpuBytes;
		int32_t cw = 0, ch = 0;
		uint32_t cm = 0;
		Require(!TextureImporter::DecodeTextureCpu(fileId, cpuBytes, cw, ch, cm),
			"CPU decode must be rejected for RT");

		TexturePtr texture2{};
		Require(importer->LoadTexture_Immediate(fileId, texture2), "repeated load must succeed");
		Require(texture2 == texture, "repeated load must return same object");
		Require(importer->GetTextureSamplersCount() == slotsBefore + 1, "slot count unchanged on repeat");

		desc.m_width = 2;
		desc.m_height = 3;
		writeDocument(YAML::Dump(desc.Serialize()));

		importer->OnUpdateAssetInfo(info, true);
		auto promise = importer->GetLoadPromise(fileId);
		Require(promise.IsValid(), "reload promise must exist");
		promise->Wait();

		Require(promise->GetResult() == texture, "reload must reuse same Texture object");
		auto rhi2 = texture->GetRHI();
		Require(static_cast<bool>(rhi2) && rhi2 != rhi, "new GPU ref must differ");
		Require(rhi2->GetExtent().x == 2 && rhi2->GetExtent().y == 3, "reloaded extent must be 2x3");
		Require(importer->GetTextureIndex(fileId) == slot, "slot index must be stable");
		Require(importer->GetTextureSamplersCount() == slotsBefore + 1, "sampler count stable");

		auto snap2 = importer->GetTextureSamplersSnapshot({static_cast<uint32_t>(slot)});
		Require(snap2.m_slots[0].m_contentRevision > revBefore, "content revision must advance");
		Require(rhi->GetExtent().x == 4 && rhi->GetExtent().y == 3, "old RHI extent 4x3 remains valid");

		{
			RenderTextureDescriptor badDesc;
			badDesc.m_version = 1;
			badDesc.m_width = 0;
			badDesc.m_height = 3;
			badDesc.m_format = RHI::ETextureFormat::R8G8B8A8_UNORM;
			writeDocument("width: 0\nheight: 3\nformat: R8G8B8A8_UNORM\nversion: 1\n");
		}

		importer->OnUpdateAssetInfo(info, true);
		auto badPromise = importer->GetLoadPromise(fileId);
		Require(badPromise.IsValid(), "invalid reload promise must exist");
		badPromise->Wait();

		Require(!badPromise->GetResult(), "invalid reload must fail");
		Require(texture->GetRHI() == rhi2, "invalid reload must keep last good GPU ref");
		Require(importer->GetTextureIndex(fileId) == slot, "invalid reload keeps slot index");
		auto snap3 = importer->GetTextureSamplersSnapshot({static_cast<uint32_t>(slot)});
		Require(snap3.m_slots[0].m_texture == rhi2, "invalid reload keeps sampler texture");
		Require(snap3.m_slots[0].m_contentRevision == snap2.m_slots[0].m_contentRevision, "invalid reload keeps revision");
		Require(importer->GetTextureSamplersCount() == slotsBefore + 1, "invalid reload keeps sampler count");

		desc.m_width = 2;
		desc.m_height = 3;
		writeDocument(YAML::Dump(desc.Serialize()));

		importer->OnUpdateAssetInfo(info, true);
		auto restorePromise = importer->GetLoadPromise(fileId);
		Require(restorePromise.IsValid(), "restore promise must exist");
		restorePromise->Wait();
		Require(restorePromise->GetResult() == texture, "restore must reuse same Texture object");
	}

	void TestCameraRenderTargetSnapshot(const std::filesystem::path& workspace)
	{
		const std::string utf8Name = "Camera RT Snapshot \xC3\xA9";
		const auto contentDir = workspace / "Content";
		std::filesystem::create_directories(contentDir);
		const auto rtPath = contentDir / Workspace::PathFromUtf8(utf8Name + ".rendertexture");

		RenderTextureDescriptor desc;
		desc.m_version = 1;
		desc.m_width = 6;
		desc.m_height = 3;
		desc.m_format = RHI::ETextureFormat::R8G8B8A8_UNORM;

		auto writeDocument = [&](const std::string_view yaml)
		{
			const bool existed = std::filesystem::exists(rtPath);
			const auto prevTime = existed ? std::filesystem::last_write_time(rtPath) : std::filesystem::file_time_type{};
			std::ofstream out(rtPath, std::ios::binary);
			out.write(yaml.data(), static_cast<std::streamsize>(yaml.size()));
			out.close();
			Require(static_cast<bool>(out), "write must succeed");
			if (existed && std::filesystem::last_write_time(rtPath) <= prevTime)
			{
				std::filesystem::last_write_time(rtPath, prevTime + std::chrono::seconds(1));
			}
		};

		writeDocument(YAML::Dump(desc.Serialize()));

		const auto fileId = FileId::CreateNewFileId();
		TextureAssetInfo assetInfo;
		auto meta = assetInfo.Serialize();
		meta["fileId"] = fileId;
		meta["filename"] = Workspace::PathToUtf8(rtPath.filename());
		meta["bShouldKeepCpuBuffers"] = true;
		meta["bShouldGenerateMips"] = false;
		{
			auto metaPath = rtPath;
			metaPath += ".asset";
			std::ofstream out(metaPath);
			out << meta;
			Require(static_cast<bool>(out), "asset sidecar must be written");
		}

		auto* registry = App::GetSubmodule<AssetRegistry>();
		Require(registry->GetOrLoadFile(Workspace::PathToUtf8(rtPath)) == fileId,
			"rendertexture must register");
		auto info = registry->GetAssetInfoPtr<TextureAssetInfoPtr>(fileId);
		Require(info != nullptr, "asset info must resolve");

		auto* importer = App::GetSubmodule<TextureImporter>();

		TexturePtr texture{};
		Require(importer->LoadTexture_Immediate(fileId, texture), "rendertexture must load");
		Require(static_cast<bool>(texture), "texture ptr must be valid");

		auto rhi = texture->GetRHI();
		Require(static_cast<bool>(rhi), "GPU image must exist");

		World world("Camera snapshots", 0);
		Tests::ScopeExit cleanup([&world]()
		{
			world.Clear();
		});

		auto object = world.Instantiate("SnapshotCamera");
		Require(static_cast<bool>(object), "instantiate must succeed");
		auto camera = object->AddComponent<CameraComponent>();
		Require(static_cast<bool>(camera), "camera component must be created");

		camera->SetRenderTarget(texture);
		camera->Tick(0.0f);

		CameraData before = camera->GetData();
		Require(before.GetResolvedRenderTarget() == rhi, "resolved target must match loaded RHI");
		Require(before.GetResolvedRevision() != 0ull, "revision must be nonzero");
		Require(before.GetAspect() == 2.0f, "aspect must be 2.0 for 6x3");
		Require(before.GetRenderTarget() == texture, "authored target must match");
		Require(before.GetInstanceId() == camera->GetInstanceId(), "instance id must match");

		desc.m_width = 3;
		desc.m_height = 6;
		writeDocument(YAML::Dump(desc.Serialize()));

		importer->OnUpdateAssetInfo(info, true);
		auto promise = importer->GetLoadPromise(fileId);
		Require(promise.IsValid(), "reload promise must exist");
		promise->Wait();
		Require(static_cast<bool>(promise->GetResult()), "reload must succeed");

		camera->Tick(0.0f);

		CameraData after = camera->GetData();
		auto rhi2 = after.GetResolvedRenderTarget();
		Require(static_cast<bool>(rhi2), "new resolved target must exist");
		Require(rhi2 != rhi, "new RHI must differ from old");
		Require(after.GetResolvedRevision() > before.GetResolvedRevision(), "revision must advance");
		Require(after.GetAspect() == 0.5f, "aspect must be 0.5 for 3x6");

		Require(before.GetResolvedRenderTarget() == rhi, "saved copy must still own old RHI");
		Require(before.GetResolvedRevision() != after.GetResolvedRevision(), "saved copy revision must differ");

		camera->SetRenderTarget(TexturePtr{});
		camera->Tick(0.0f);

		CameraData cleared = camera->GetData();
		Require(!cleared.GetRenderTarget(), "authored target must be empty");
		Require(!cleared.GetResolvedRenderTarget(), "resolved target must be empty");

		Tests::TextureFixture fixture(workspace, "SnapshotOrdinary");
		TexturePtr ordinary{};
		Require(importer->LoadTexture_Immediate(fixture.m_id, ordinary), "ordinary texture must load");
		Require(static_cast<bool>(ordinary), "ordinary texture ptr must be valid");

		camera->SetRenderTarget(ordinary);
		camera->Tick(0.0f);

		CameraData ordinaryData = camera->GetData();
		Require(static_cast<bool>(ordinaryData.GetRenderTarget()), "authored target must be nonempty");
		Require(!ordinaryData.GetResolvedRenderTarget(), "resolved target must be empty for ordinary image");
	}

}

namespace Sailor::Tests
{
	void RunTextureImporterCommandTests(const std::filesystem::path& workspace)
	{
		std::string failures;
		auto run = [&](const char* name, auto test)
		{
			try { test(); }
			catch (const std::exception& error) { failures += std::string(name) + ": " + error.what() + '\n'; }
		};
		for (bool collectPromises : { false, true })
		{
			try { TestCpuEnrichment(workspace, collectPromises); }
			catch (const std::exception& error)
			{
				failures += std::string(collectPromises ? "CPU after GC: " : "CPU before GC: ") + error.what() + '\n';
			}
		}
		run("Pending CPU request", [&]() { TestPendingCpuRequest(workspace); });
		run("Linear height precision", [&]() { TestLinearHeightPrecision(workspace); });
		run("Texture streaming", [&]() { TestTextureStreaming(workspace); });
		run("CPU-only cache", [&]() { TestCpuOnlyCache(workspace); });
		run("CPU source changed during decode", [&]() { TestCpuOnlySourceChangesDuringDecode(workspace); });
		run("Reload ordering", [&]() { TestReloadOrdering(workspace, false); });
		run("Missing source ordering", [&]() { TestReloadOrdering(workspace, true); });
		run("Source changed before publication", [&]() { TestSourceChangedBeforePublication(workspace); });
		run("Enrichment and reload", [&]() { TestEnrichmentAndReload(workspace); });
		run("Cold failure retry", [&]() { TestColdFailureRetry(workspace); });
		run("Native upload failure", [&]() { TestNativeUploadFailure(workspace); });
		run("First CPU publication", [&]() { TestFirstCpuPublication(workspace); });
		run("Source mismatch and failure", [&]() { TestSourceMismatchAndFailure(workspace); });
		run("Registry texture reload failure", [&]() { TestRegistryReloadFailure(workspace); });
		run("CPU snapshot during reload", [&]() { TestCpuSnapshotDuringReload(workspace); });
		run("CPU snapshot batch ordering", [&]() { TestCpuSnapshotBatchOrdering(workspace); });
		run("Reload GC stress", [&]() { TestReloadGcStress(workspace); });
		run("Texture scan failure", [&]() { TestTextureScanFailure(workspace); });
		run("RenderTexture asset", [&]() { TestRenderTextureAsset(workspace); });
		run("Camera RT snapshot", [&]() { TestCameraRenderTargetSnapshot(workspace); });
		if (!failures.empty()) throw std::runtime_error(failures);
		std::cout << "Texture importer CPU enrichment, Worker decode, ordered reload and failure tests passed\n";
	}
}
