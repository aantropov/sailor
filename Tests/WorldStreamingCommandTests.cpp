#include "WorldStreaming/WorldChunkStreamer.h"
#include "Math/Bounds.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "TextureCommandFixtures.h"
#include "Components/CameraComponent.h"
#include "Components/MeshRendererComponent.h"
#include "Components/WorldStreamingComponent.h"
#include "Engine/EngineLoop.h"
#include "Engine/GameObject.h"
#include "Submodules/Editor.h"
#include "ECS/TransformECS.h"
#include "RHI/Renderer.h"
#include "RHI/Buffer.h"
#include "RHI/Fence.h"
#include "Support/RendererReady.h"
#include "Support/ScopeExit.h"
#include <chrono>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace Sailor::Tests
{
	void RequirePendingMeshUpload(const std::function<void()>& load, const std::function<void()>& checkPending);
}

namespace
{
	using namespace Sailor;
	using namespace Sailor::WorldStreaming;

	void Require(bool value, const char* message)
	{
		if (!value)
		{
			throw std::runtime_error(message);
		}
	}

	void Drain()
	{
		auto* scheduler = App::GetSubmodule<Tasks::Scheduler>();
		scheduler->WaitIdle({ EThreadType::Worker, EThreadType::Render, EThreadType::RHI });
		scheduler->ProcessTasksOnMainThread();
		scheduler->WaitIdle({ EThreadType::Worker, EThreadType::Render, EThreadType::RHI });
		App::GetSubmodule<RHI::Renderer>()->WaitIdle();
		RHI::Renderer::GetDriver()->TrackResources_ThreadSafe();
	}

	class HoldWorkerQueue final
	{
	public:
		HoldWorkerQueue() : m_entered(TSharedPtr<std::atomic<uint32_t>>::Make(0))
		{
			m_count = App::GetSubmodule<Tasks::Scheduler>()->GetNumThreads(EThreadType::Worker);
			const auto release = m_release.get_future().share();
			for (uint32_t i = 0; i < m_count; ++i)
			{
				auto task = Tasks::CreateTask("Hold chunk material workers"_h,
					[entered = m_entered, release]()
					{
						entered->fetch_add(1);
						release.wait();
					}, EThreadType::Worker);
				task->Run();
			}
		}

		~HoldWorkerQueue()
		{
			Release();
		}

		void WaitUntilEntered()
		{
			Require(m_count > 0, "worker gate requires at least one Worker thread");
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (m_entered->load() != m_count)
			{
				Require(std::chrono::steady_clock::now() < deadline, "worker gate must occupy the Worker pool");
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		void Release()
		{
			if (!m_released)
			{
				m_released = true;
				m_release.set_value();
			}
		}

	private:
		TSharedPtr<std::atomic<uint32_t>> m_entered;
		std::promise<void> m_release;
		uint32_t m_count = 0;
		bool m_released = false;
	};

	struct MaterialInspection
	{
		bool m_failed = false;
		bool m_ready = false;
		RHI::RHIShaderBindingSetPtr m_bindings;
	};

	MaterialInspection InspectMaterial(MaterialPtr material)
	{
		auto task = Tasks::CreateTask<MaterialInspection>("Inspect streamed material"_h, [material]()
		{
			return MaterialInspection{ material->HasGpuInitializationFailed(),
				material->AreGpuDependenciesReady(), material->GetShaderBindings() };
		}, EThreadType::Render);
		task->Run();
		task->Wait();
		return task->GetResult();
	}

	YAML::Node MakePrefab(std::string_view name, FileId model)
	{
		YAML::Node prefab;
		YAML::Node owner;
		const auto id = InstanceId::GenerateNewInstanceId();
		owner["name"] = std::string(name);
		owner["mobilityType"] = "Static";
		owner["position"] = glm::vec4(0, 0, 0, 1);
		owner["rotation"] = glm::quat(1, 0, 0, 0);
		owner["scale"] = glm::vec4(1);
		owner["parentIndex"] = uint32_t(-1);
		owner["instanceId"] = id;
		owner["components"].push_back(0);
		prefab["gameObjects"].push_back(owner);
		YAML::Node component;
		component["typename"] = "Sailor::MeshRendererComponent";
		component["overrideProperties"]["fileId"] = FileId::Invalid;
		component["overrideProperties"]["instanceId"] = InstanceId::GenerateNewComponentId(id);
		component["overrideProperties"]["model"]["fileId"] = model;
		component["overrideProperties"]["model"]["instanceId"] = InstanceId::Invalid;
		prefab["components"].push_back(component);
		return prefab;
	}

	YAML::Node ManifestDocument(const Manifest& manifest)
	{
		YAML::Node document;
		document["version"] = 1;
		document["fullDistance"] = manifest.m_fullDistance;
		document["proxySwitchDistance"] = manifest.m_proxySwitchDistance;
		document["proxyDistance"] = manifest.m_proxyDistance;
		document["hysteresis"] = manifest.m_hysteresis;
		document["maxConcurrentLoads"] = manifest.m_maxConcurrentLoads;
		document["maxPublicationsPerFrame"] = manifest.m_maxPublicationsPerFrame;
		for (const auto& chunk : manifest.m_chunks)
		{
			YAML::Node node;
			node["name"] = chunk.m_name;
			node["min"] = chunk.m_min;
			node["max"] = chunk.m_max;
			const auto representation = [&](const char* name, const ChunkRepresentation& value)
			{
				node[name]["world"] = value.m_world;
				for (const auto& id : value.m_models)
				{
					node[name]["models"].push_back(id);
				}
				for (const auto& id : value.m_materials)
				{
					node[name]["materials"].push_back(id);
				}
			};
			representation("full", chunk.m_full);
			representation("proxy", chunk.m_proxy);
			representation("proxyFar", chunk.m_proxyFar);
			document["chunks"].push_back(node);
		}
		return document;
	}

	ChunkRepresentation MakeRepresentation(const std::filesystem::path& workspace, std::string_view name,
		const TVector<FileId>& materials, const char* mobility = "Static")
	{
		ChunkRepresentation result;
		auto* registry = App::GetSubmodule<AssetRegistry>();
		const std::string prefix(name);
		const auto path = workspace / "Content" / (prefix + ".gltf");
		std::filesystem::copy_file(workspace / "Content" / "Quad.gltf", path);
		const auto modelId = FileId::CreateNewFileId();
		ModelAssetInfo defaults;
		auto metadata = defaults.Serialize();
		metadata["fileId"] = modelId;
		metadata["filename"] = path.filename().string();
		metadata["bShouldGenerateMaterials"] = false;
		metadata["bShouldKeepCpuBuffers"] = false;
		metadata["bGenerateBLAS"] = false;
		metadata["bGenerateLods"] = false;
		metadata["unitScale"] = 1;
		metadata["materials"] = materials;
		std::ofstream(path.string() + ".asset") << metadata;
		Require(registry->GetOrLoadFile(Workspace::PathToUtf8(path)) == modelId,
			"chunk model must register with its own identity");
		result.m_models.Add(modelId);
		for (const auto& id : materials)
		{
			result.m_materials.Add(id);
		}
		const auto worldPath = workspace / "Content" / (prefix + ".world");
		YAML::Node document;
		document["name"] = prefix;
		auto prefab = MakePrefab(prefix, modelId);
		prefab["gameObjects"][0]["mobilityType"] = mobility;
		document["prefabs"].push_back(prefab);
		std::ofstream(worldPath) << document;
		WorldPrefabAssetInfo defaultsWorld;
		auto worldMetadata = defaultsWorld.Serialize();
		result.m_world = FileId::CreateNewFileId();
		worldMetadata["fileId"] = result.m_world;
		worldMetadata["filename"] = worldPath.filename().string();
		std::ofstream(worldPath.string() + ".asset") << worldMetadata;
		Require(registry->GetOrLoadFile(Workspace::PathToUtf8(worldPath)) == result.m_world,
			"chunk world must register with its own identity");
		return result;
	}

	FileId MakeMaterial(const std::filesystem::path& workspace, std::string_view name,
		FileId source, FileId texture = FileId::Invalid)
	{
		auto* importer = App::GetSubmodule<MaterialImporter>();
		auto asset = importer->LoadMaterialAsset(source);
		Require(static_cast<bool>(asset), "material dependency fixture requires the source material asset");
		MaterialAsset::Data data;
		data.m_shader = asset->GetShader();
		data.m_renderState = asset->GetRenderState();
		data.m_renderQueue = asset->GetRenderQueue();
		data.m_shaderDefines = asset->GetShaderDefines();
		data.m_samplers = asset->GetSamplers();
		data.m_uniformsVec4 = asset->GetUniformsVec4();
		data.m_uniformsFloat = asset->GetUniformsFloat();
		if (texture)
		{
			data.m_samplers["baseColorSampler"] = texture;
		}
		return importer->CreateMaterialAsset(Workspace::PathToUtf8(workspace / "Content" / (std::string(name) + ".mat")),
			std::move(data));
	}

	void TestPolicy()
	{
		Manifest manifest;
		manifest.m_fullDistance = 10;
		manifest.m_proxySwitchDistance = 50;
		manifest.m_proxyDistance = 100;
		manifest.m_hysteresis = 5;
		Chunk chunk;
		chunk.m_min = glm::vec3(300, 0, 20);
		chunk.m_max = glm::vec3(310, 10, 30);
		Require(DistanceToChunk(chunk, { 305, 5, 25 }) == 0.0f &&
			DistanceToChunk(chunk, { 313, 14, 30 }) == 5.0f &&
			DistanceToChunk(chunk, { 305, -6, 25 }) == 6.0f,
			"streaming distance must use the nearest point on the 3D bounds");
		Require(SelectDetail(manifest, chunk, { 305, 25, 25 }, EChunkDetail::Full) == EChunkDetail::Full &&
			SelectDetail(manifest, chunk, { 305, 26, 25 }, EChunkDetail::Full) == EChunkDetail::Proxy &&
			SelectDetail(manifest, chunk, { 305, 66, 25 }, EChunkDetail::Proxy) == EChunkDetail::ProxyFar &&
			SelectDetail(manifest, chunk, { 305, 116, 25 }, EChunkDetail::ProxyFar) == EChunkDetail::Unloaded,
			"vertical travel must apply all three detail thresholds and hysteresis");
		Require(SelectDetail(manifest, chunk, { 325, 0, 30 }, EChunkDetail::Full) == EChunkDetail::Full &&
			SelectDetail(manifest, chunk, { 326, 0, 30 }, EChunkDetail::Full) == EChunkDetail::Proxy,
			"full detail must retain its hysteresis until the release boundary");
		Require(SelectDetail(manifest, chunk, { 365, 0, 30 }, EChunkDetail::Proxy) == EChunkDetail::Proxy &&
			SelectDetail(manifest, chunk, { 366, 0, 30 }, EChunkDetail::Proxy) == EChunkDetail::ProxyFar,
			"first proxy must retain its hysteresis before selecting the second prepared HLOD");
		Require(SelectDetail(manifest, chunk, { 415, 0, 30 }, EChunkDetail::ProxyFar) == EChunkDetail::ProxyFar &&
			SelectDetail(manifest, chunk, { 416, 0, 30 }, EChunkDetail::Proxy) == EChunkDetail::Unloaded,
			"proxy detail must unload only outside its hysteresis boundary");
		Manifest parsed;
		std::string diagnostic;
		Require(!ParseManifest("version: 2", parsed, diagnostic) && !diagnostic.empty(),
			"unsupported manifests must fail before changing the world");
		Require(!ParseManifest("version: 1\nfullDistance: 10\nproxySwitchDistance: 50\nproxyDistance: 9\nhysteresis: 5\nchunks: []", parsed, diagnostic),
			"invalid distances must fail before changing the world");
		RHI::RHISceneSpatialIndex spatial(glm::ivec3(0), 1024, 4);
		RHI::RHISceneRecordRoot previous;
		auto page = TSharedPtr<RHI::RHISceneRecordPage>::Make();
		page->m_slots[0].m_bActive = true;
		page->m_slots[0].m_generation = 1;
		page->m_slots[0].m_record.m_mobility = EMobilityType::Static;
		page->m_slots[0].m_record.m_worldBounds = Math::AABB(glm::vec3(0), glm::vec3(1));
		previous.m_pages.Add(std::move(page));
		spatial.UpdatePartition(previous, nullptr, EMobilityType::Static, 0);
		Require(spatial.Num() == 1, "spatial removal regression must begin with an indexed record");
		TVector<TWeakPtr<const RHI::RHISceneRecordPage>> expired;
		{
			auto source = TSharedPtr<RHI::RHISceneRecordPage>::Make();
			expired.Add(TWeakPtr<const RHI::RHISceneRecordPage>(source));
		}
		RHI::RHISceneRecordRoot empty;
		spatial.UpdatePartition(empty, &previous, EMobilityType::Static, 0, &expired);
		Require(spatial.Num() == 0, "an expired weak source and removed page must remove old spatial entries");
	}
}

namespace Sailor::Tests
{
	void RunWorldStreamingCommandTests(const std::filesystem::path& workspace)
	{
		TestPolicy();
		auto* registry = App::GetSubmodule<AssetRegistry>();
		auto* models = App::GetSubmodule<ModelImporter>();
		auto* engine = App::GetSubmodule<EngineLoop>();
		auto* renderer = App::GetSubmodule<RHI::Renderer>();
		auto* editor = App::GetSubmodule<Editor>();
		Require(editor != nullptr, "the streaming fixture requires the editor viewport");
		editor->SetWorld(nullptr);
		for (const auto& initialWorld : engine->GetWorlds())
		{
			engine->ExitWorld(initialWorld.GetRawPtr());
		}
		engine->ProcessPendingWorldExits();
		const auto* source = registry->GetAssetInfoPtr<ModelAssetInfoPtr>(FileId("{00000000-0000-0000-0000-000000000121}"));
		Require(source && !source->GetDefaultMaterials().IsEmpty(), "source fixture must publish generated material assets");
		Manifest manifest;
		manifest.m_fullDistance = 10;
		manifest.m_proxySwitchDistance = 50;
		manifest.m_proxyDistance = 100;
		manifest.m_hysteresis = 5;
		Chunk chunk;
		chunk.m_name = "Lifecycle chunk";
		chunk.m_min = glm::vec3(-1);
		chunk.m_max = glm::vec3(1);
		chunk.m_full = MakeRepresentation(workspace, "Chunk full", source->GetDefaultMaterials());
		chunk.m_proxy = MakeRepresentation(workspace, "Chunk proxy", source->GetDefaultMaterials());
		chunk.m_proxyFar = MakeRepresentation(workspace, "Chunk far proxy", source->GetDefaultMaterials());
		manifest.m_chunks.Add(chunk);
		auto world = engine->CreateEmptyWorld("World streaming lifecycle", EngineLoop::DefaultWorldMask);
		WorldChunkStreamer streamer(world.GetRawPtr());
		streamer.SetManifest(manifest);
		ScopeExit cleanup([&]()
		{
			editor->SetWorld(nullptr);
			streamer.Clear();
			renderer->WaitIdle();
			engine->ExitWorld(world.GetRawPtr());
			engine->ProcessPendingWorldExits();
		});
		auto resident = world->Instantiate("Resident gameplay actor");
		resident->SetMobilityType(EMobilityType::Dynamic);
		auto camera = world->GetGameObjects()[0];
		camera->GetTransformComponent().SetPosition(glm::vec4(0, 0, 3, 1));
		Require(static_cast<bool>(camera->GetComponent<CameraComponent>()), "empty world must supply a camera");
		Require(WaitForRendererGraph(), "streaming lifecycle requires a native render graph");
		FrameState previous;
		uint32_t acceptedFrames = 0;
		const auto tick = [&]()
		{
			Require(engine->GetWorld() == world, "streaming fixture must own the active engine world");
			FrameState frame(world.GetRawPtr(), previous.GetTime() + 16, {}, { 32, 24 }, world->GetCurrentFrame() ? &previous : nullptr);
			engine->ProcessCpuFrame(frame);
			frame.GetDrawImGuiTask()->Wait();
			acceptedFrames += renderer->PushFrame(frame);
			Drain();
			previous = std::move(frame);
			models->CollectGarbage();
		};
		const auto settle = [&](glm::vec3 observer, EChunkDetail detail, const Math::Frustum* view = nullptr)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			for (;;)
			{
				streamer.Update(observer, view);
				tick();
				const auto stats = streamer.GetStatistics();
				if (acceptedFrames > 0 && stats.m_pendingChunks == 0 && stats.m_fullChunks == (detail == EChunkDetail::Full ? 1u : 0u) &&
					stats.m_proxyChunks == (detail == EChunkDetail::Proxy || detail == EChunkDetail::ProxyFar ? 1u : 0u) &&
					stats.m_farProxyChunks == (detail == EChunkDetail::ProxyFar ? 1u : 0u))
				{
					break;
				}
				Require(std::chrono::steady_clock::now() < deadline, "streaming fixture timed out before requested detail became resident");
				Require(streamer.GetDiagnostic().empty(), "streaming fixture must not silently retry a failed load");
			}
		};

		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		Require(streamer.GetStatistics().m_liveRoots == 1 && resident, "proxy must publish without replacing resident gameplay");
		{
			auto* materials = App::GetSubmodule<MaterialImporter>();
			const auto coldMaterial = MakeMaterial(workspace, "Cold chunk Worker material", source->GetDefaultMaterials()[0]);
			Require(!materials->GetLoadedMaterial(coldMaterial), "cold material must not be imported before the request");
			TVector<FileId> coldMaterials;
			coldMaterials.Add(coldMaterial);
			auto coldManifest = manifest;
			coldManifest.m_chunks[0].m_full = MakeRepresentation(workspace, "Cold chunk Worker request", coldMaterials);
			streamer.SetManifest(coldManifest);
			settle({ 30, 0, 0 }, EChunkDetail::Proxy);
			Drain();
			HoldWorkerQueue hold;
			hold.WaitUntilEntered();
			streamer.Update({ 0, 0, 0 });
			Require(!materials->GetLoadedMaterial(coldMaterial),
				"Main must enqueue cold material requests instead of reading material YAML while Worker is held");
			Require(streamer.GetStatistics().m_pendingChunks == 1 && streamer.GetStatistics().m_liveRoots == 1,
				"queued Worker material requests must retain the previous resident proxy without waiting");
			const auto publicationsBeforeClear = streamer.GetStatistics().m_publications;
			streamer.Clear();
			Require(streamer.GetStatistics().m_pendingChunks == 0 && streamer.GetStatistics().m_liveRoots == 0,
				"Clear must cancel a material request before its Worker task starts");
			hold.Release();
			Drain();
			Require(streamer.GetStatistics().m_publications == publicationsBeforeClear,
				"a detached material request must not publish into a cleared streamer");
			std::cout << "World streaming cold material requests queued on Worker; Main and Clear remain nonblocking\n";
		}
		streamer.SetManifest(manifest);
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		RequirePendingMeshUpload([&]()
		{
			streamer.Update({ 0, 0, 0 });
		}, [&]()
		{
			streamer.Update({ 0, 0, 0 });
			const auto stats = streamer.GetStatistics();
			Require(stats.m_fullChunks == 0 && stats.m_proxyChunks == 1 && stats.m_pendingChunks == 1 &&
				streamer.GetDiagnostic().empty(), "unfinished GPU upload must retain old proxy without a hole or failure retry");
			models->UnloadAsset(chunk.m_full.m_models[0]);
			models->CollectGarbage();
		});
		Drain();
		settle({ 0, 0, 0 }, EChunkDetail::Full);
		ModelPtr retained;
		auto retainedTask = models->LoadModel(chunk.m_full.m_models[0], retained);
		retainedTask->Wait();
		retainedTask = nullptr;
		Require(retained && retained->IsReady() && !models->UnloadAssetForce(chunk.m_full.m_models[0]),
			"active world and explicit consumers must prevent model eviction");
		auto oldMesh = retained->GetMeshes()[0];
		const size_t geometryBytes = oldMesh->m_vertexBuffer->GetSize() + oldMesh->m_indexBuffer->GetSize();
		Require(geometryBytes > 0 && oldMesh.NumRefs() > 1, "fixture must own real uploaded GPU geometry");
		retained.Clear();
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		settle({ 80, 0, 0 }, EChunkDetail::ProxyFar);
		const glm::vec3 distant(0, 0, 140);
		Math::Frustum view;
		auto pose = glm::translate(glm::mat4(1), distant);
		view.ExtractFrustumPlanes(pose, 1, 60, 0.1f, 300);
		settle(distant, EChunkDetail::ProxyFar, &view);
		pose = glm::rotate(pose, glm::radians(180.0f), glm::vec3(0, 1, 0));
		view.ExtractFrustumPlanes(pose, 1, 60, 0.1f, 300);
		settle(distant, EChunkDetail::Unloaded, &view);
		view.ExtractFrustumPlanes(glm::translate(glm::mat4(1), distant), 1, 60, 0.1f, 300);
		settle(distant, EChunkDetail::ProxyFar, &view);
		settle({ 1000, 0, 0 }, EChunkDetail::Unloaded);
		for (uint32_t i = 0; i < 8; ++i)
		{
			streamer.Update({ 1000, 0, 0 });
			tick();
		}
		Require(streamer.GetStatistics().m_liveRoots == 0 && resident && world->GetGameObjects().Num() == 2,
			"unload must destroy chunk roots while preserving gameplay and camera actors");
		std::cout << "Unloaded native mesh references=" << oldMesh.NumRefs() << '\n';
		Require(oldMesh.NumRefs() == 1, "unload must release all model and scene references to the native GPU mesh");
		const auto beforeCancelled = streamer.GetStatistics().m_publications;
		RequirePendingMeshUpload([&]()
		{
			streamer.Update({ 0, 0, 0 });
		}, [&]()
		{
			streamer.Update({ 1000, 0, 0 });
			Require(streamer.GetStatistics().m_liveRoots == 0 && streamer.GetStatistics().m_publications == beforeCancelled,
				"a completed stale load must not publish after observer moves away");
		});
		Drain();
		streamer.Update({ 1000, 0, 0 });
		settle({ 0, 0, 0 }, EChunkDetail::Full);
		auto reloadTask = models->LoadModel(chunk.m_full.m_models[0], retained);
		reloadTask->Wait();
		Require(retained && retained->IsReady() && retained->GetMeshes()[0] != oldMesh,
			"return travel must upload a new model after real cache eviction");
		Require(retained->GetMeshes()[0]->GetIndexCount() == oldMesh->GetIndexCount(),
			"reloaded geometry must retain its original topology");
		reloadTask = nullptr;
		retained.Clear();
		oldMesh.Clear();

		const auto awaitFailure = [&]()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (streamer.GetDiagnostic().empty())
			{
				streamer.Update({ 0, 0, 0 });
				tick();
				Require(std::chrono::steady_clock::now() < deadline, "invalid chunk dependency must report a failure");
			}
			Require(streamer.GetStatistics().m_fullChunks == 0 && streamer.GetStatistics().m_proxyChunks == 1 &&
				streamer.GetStatistics().m_liveRoots == 1, "invalid replacement must preserve the old proxy");
		};
		Manifest dynamicChunk = manifest;
		dynamicChunk.m_chunks[0].m_full = MakeRepresentation(workspace, "Dynamic mesh", source->GetDefaultMaterials(), "Dynamic");
		streamer.SetManifest(dynamicChunk);
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		awaitFailure();
		Require(streamer.GetDiagnostic().find("independent static mesh roots") != std::string::npos,
			"a dynamic mesh must never enter the world through a manually edited chunk");
		Manifest badModel = manifest;
		badModel.m_chunks[0].m_full = MakeRepresentation(workspace, "Undeclared model world", source->GetDefaultMaterials());
		badModel.m_chunks[0].m_full.m_models = chunk.m_full.m_models;
		streamer.SetManifest(badModel);
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		awaitFailure();
		Require(streamer.GetDiagnostic().find("undeclared model") != std::string::npos,
			"a world referring to an undeclared model must fail before publication");
		Manifest badMaterial = manifest;
		badMaterial.m_chunks[0].m_full.m_materials.Clear();
		streamer.SetManifest(badMaterial);
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		awaitFailure();
		Require(streamer.GetDiagnostic().find("undeclared material") != std::string::npos,
			"a world referring to an undeclared material must fail before publication");

		Manifest failedGpu = manifest;
		failedGpu.m_chunks[0].m_full = MakeRepresentation(workspace, "GPU completion failure", source->GetDefaultMaterials());
		streamer.SetManifest(failedGpu);
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		RequirePendingMeshUpload([&]()
		{
			streamer.Update({ 0, 0, 0 });
		}, [&]()
		{
			ModelPtr failedModel;
			auto failureTask = models->LoadModel(failedGpu.m_chunks[0].m_full.m_models[0], failedModel);
			Require(failureTask && failureTask->IsFinished() && failedModel && !failedModel->IsReady(),
				"failure fixture must retain its accepted but unfinished GPU upload");
			// Exercise the real dependency-failure propagation without pretending
			// a fence query OOM proves completion, or poisoning the native device.
			auto failure = RHI::RHIFencePtr::Make();
			RHI::Renderer::GetDriver()->TrackDelayedInitialization(failedModel->GetMeshes()[0].GetRawPtr(), failure);
			failure->MarkSubmissionFailed();
			Require(failedModel->HasGpuInitializationFailed(), "terminal GPU dependency failure must reach the imported model");
			failureTask = nullptr;
			failedModel.Clear();
			streamer.Update({ 0, 0, 0 });
			Require(streamer.GetStatistics().m_pendingChunks == 0 && streamer.GetStatistics().m_proxyChunks == 1 &&
				streamer.GetDiagnostic().find("GPU upload failed") != std::string::npos,
				"failed GPU initialization must retain old proxy, release the load slot and report a retryable failure");
		});
		Drain();
		for (uint32_t i = 0; i < 125; ++i)
		{
			streamer.Update({ 0, 0, 0 });
			tick();
		}
		settle({ 0, 0, 0 }, EChunkDetail::Full);
		Require(streamer.GetDiagnostic().empty(), "retry must recover with fresh GPU geometry after a completion failure");
		const auto testMaterialFailure = [&](bool textureFailure)
		{
			auto* materials = App::GetSubmodule<MaterialImporter>();
			auto* textures = App::GetSubmodule<TextureImporter>();
			TUniquePtr<TextureFixture> textureFixture;
			TexturePtr texture;
			RHI::RHITexturePtr originalTexture;
			size_t samplerIndex = 0;
			if (textureFailure)
			{
				textureFixture = TUniquePtr<TextureFixture>::Make(workspace, "ChunkTextureFailure");
				auto task = textures->LoadTexture(textureFixture->m_id, texture);
				task->Wait();
				Drain();
				Require(texture && texture->IsReady(), "sampler fixture must initially own a ready uploaded texture");
				originalTexture = texture->GetRHI();
				samplerIndex = textures->GetTextureIndex(textureFixture->m_id);
			}
			const std::string name = textureFailure ? "Chunk sampler failure" : "Chunk uniform failure";
			const auto materialId = MakeMaterial(workspace, name, source->GetDefaultMaterials()[0],
				textureFixture ? textureFixture->m_id : FileId::Invalid);
			Manifest faulty = manifest;
			faulty.m_chunks[0].m_full = MakeRepresentation(workspace, name, TVector<FileId>{ materialId });
			ModelPtr warm;
			auto warmTask = models->LoadModel(faulty.m_chunks[0].m_full.m_models[0], warm);
			warmTask->Wait();
			Drain();
			warmTask = nullptr;
			warm.Clear();
			streamer.SetManifest(faulty);
			settle({ 30, 0, 0 }, EChunkDetail::Proxy);
			MaterialPtr observed;
			RHI::RHIShaderBindingSetPtr failedBindings;
			RequirePendingMeshUpload([&]()
			{
				streamer.Update({ 0, 0, 0 });
			}, [&]()
			{
				observed = materials->GetLoadedMaterial(materialId);
				const auto pendingInspection = InspectMaterial(observed);
				Require(observed && pendingInspection.m_bindings && !pendingInspection.m_ready,
					"material must publish before its own uniform-upload completion");
				failedBindings = pendingInspection.m_bindings;
				auto failure = RHI::RHIFencePtr::Make();
				if (textureFailure)
				{
					RHI::Renderer::GetDriver()->TrackDelayedInitialization(originalTexture.GetRawPtr(), failure);
				}
				else
				{
					RHI::Renderer::GetDriver()->TrackDelayedInitialization(failedBindings.GetRawPtr(), failure);
				}
				failure->MarkSubmissionFailed();
				Require(InspectMaterial(observed).m_failed, "material must expose terminal binding or sampler initialization failure");
				for (uint32_t attempt = 0; attempt < 8 && streamer.GetStatistics().m_pendingChunks != 0; ++attempt)
				{
					App::GetSubmodule<Tasks::Scheduler>()->WaitIdle(EThreadType::Render);
					streamer.Update({ 0, 0, 0 });
				}
				Require(streamer.GetStatistics().m_pendingChunks == 0 && streamer.GetStatistics().m_proxyChunks == 1 &&
					streamer.GetDiagnostic().find("material GPU initialization failed") != std::string::npos,
					"failed material dependencies must release the load slot and retain the old proxy");
			});
			Drain();
			for (uint32_t i = 0; i < 125; ++i)
			{
				streamer.Update({ 0, 0, 0 });
				tick();
			}
			settle({ 0, 0, 0 }, EChunkDetail::Full);
			const auto recoveredInspection = InspectMaterial(observed);
			Require(materials->GetLoadedMaterial(materialId) == observed && recoveredInspection.m_bindings != failedBindings &&
				recoveredInspection.m_ready && !recoveredInspection.m_failed,
				"material retry must preserve asset identity and publish fresh complete GPU bindings");
			if (textureFailure)
			{
				TexturePtr reloaded;
				auto task = textures->LoadTexture(textureFixture->m_id, reloaded);
				task->Wait();
				Require(reloaded == texture && reloaded->GetRHI() != originalTexture && reloaded->IsReady() &&
					textures->GetTextureIndex(textureFixture->m_id) == samplerIndex,
					"sampler retry must replace failed GPU storage while preserving texture object and sampler slot identities");
			}
			// A completed readiness probe must be invalidated immediately when a
			// dependency reload queues its Render publication, before that task runs.
			settle({ 30, 0, 0 }, EChunkDetail::Proxy);
			streamer.Update({ 0, 0, 0 });
			Drain();
			streamer.Update({ 0, 0, 0 });
			Drain();
			std::promise<void> entered;
			std::promise<void> release;
			auto released = release.get_future().share();
			auto enteredFuture = entered.get_future();
			auto gate = Tasks::CreateTask("Hold material publication"_h, [&entered, released]()
			{
				entered.set_value();
				released.wait();
			}, EThreadType::Render);
			gate->Run();
			ScopeExit releaseGate([&]() { release.set_value(); gate->Wait(); });
			Require(enteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
				"controlled Render gate must start");
			if (textureFailure)
			{
				const auto beforeSlot = textures->GetTextureSamplersSnapshot({ static_cast<uint32_t>(samplerIndex) });
				textureFixture->Clamp(RHI::ETextureClamping::Clamp);
				textures->OnUpdateAssetInfo(textureFixture->m_info, true);
				auto textureReload = textures->GetLoadPromise(textureFixture->m_id);
				Require(static_cast<bool>(textureReload), "RHI texture reload must expose its publication task");
				textureReload->Wait();
				const auto afterSlot = textures->GetTextureSamplersSnapshot({ static_cast<uint32_t>(samplerIndex) });
				Require(beforeSlot.m_slots[0].m_texture != afterSlot.m_slots[0].m_texture &&
					beforeSlot.m_slots[0].m_contentRevision != afterSlot.m_slots[0].m_contentRevision,
					"RHI publication must replace the retained used-slot snapshot while Render is held");
			}
			const auto revision = observed->GetContentRevision();
			auto reload = observed->OnHotReload();
			reload->Run();
			const auto queuedRevision = observed->GetContentRevision();
			Require(observed->GetContentRevision() != revision && observed->IsDirty(),
				"queued dependency reload must invalidate completed probes before Render publication");
			MaterialPtr cached;
			auto cachedTask = materials->LoadMaterial(materialId, cached);
			Require(cached == observed && cachedTask && cachedTask->IsFinished(),
				"Main cache lookup during standalone dependency reload must use published atomics");
			streamer.Update({ 0, 0, 0 });
			Require(streamer.GetStatistics().m_fullChunks == 0 && streamer.GetStatistics().m_proxyChunks == 1,
				"stale ready result must retain the old proxy while reload is queued");
			const auto beforeFrame = world->GetCurrentFrame();
			FrameState cpuFrame(world.GetRawPtr(), previous.GetTime() + 16, {}, { 32, 24 }, &previous);
			engine->ProcessCpuFrame(cpuFrame);
			cpuFrame.GetDrawImGuiTask()->Wait();
			Require(world->GetCurrentFrame() > beforeFrame,
				"Main world simulation must advance while Render readiness probe is queued");
			previous = std::move(cpuFrame);
			releaseGate.Run();
			Drain();
			Require(observed->GetContentRevision() > queuedRevision,
				"Render publication must advance revision again for consumers of the queued state");
			settle({ 0, 0, 0 }, EChunkDetail::Full);
			Require(InspectMaterial(observed).m_ready,
				"queued dependency reload must recover to a ready published chunk");
			std::cout << "World streaming queued material reload kept Main simulation live and rejected stale probe\n";

			std::cout << "World streaming material failure recovered: " << (textureFailure ? "sampler texture" : "uniform bindings") << '\n';
		};
		{
			auto* textures = App::GetSubmodule<TextureImporter>();
			auto* materials = App::GetSubmodule<MaterialImporter>();
			TextureFixture fixture(workspace, "Chunk unload texture");
			const auto id = MakeMaterial(workspace, "Chunk unload material", source->GetDefaultMaterials()[0], fixture.m_id);
			MaterialPtr material;
			auto materialTask = materials->LoadMaterial(id, material);
			materialTask->Wait();
			materialTask.Clear();
			Drain();
			const auto index = textures->GetTextureIndex(fixture.m_id);
			Require(index > 0, "unload fixture must publish a real texture slot");
			Require(materials->UnloadAsset(id), "soft material unload must enqueue the request");
			materials->CollectGarbage();
			Require(materials->GetLoadedMaterial(id) == material, "soft collection must preserve a material with a consumer");
			material.Clear();
			Require(materials->UnloadAssetForce(id), "Force must retire the unused material and its hot-reload subscriptions");
			textures->CollectGarbage();
			Require(!textures->GetLoadedTexture(fixture.m_id), "collecting a material must allow its texture to be retired");
			TVector<uint32_t> slots{ static_cast<uint32_t>(index) };
			Require(textures->GetTextureSamplersSnapshot(slots).m_slots[0].m_texture == RHI::Renderer::GetDriver()->GetDefaultTexture(),
				"texture eviction must release its sampler slot's GPU reference");
			TexturePtr texture;
			auto textureTask = textures->LoadTexture(fixture.m_id, texture);
			textureTask->Wait();
			textureTask.Clear();
			Drain();
			Require(texture && texture->IsReady() && textures->GetTextureIndex(fixture.m_id) == index,
				"reloading a texture must publish it back to the stable sampler slot");
			Require(!textures->UnloadAssetForce(fixture.m_id), "Force must preserve a texture with a consumer");
			texture.Clear();
			Require(textures->UnloadAssetForce(fixture.m_id), "Force must retire the texture after its last consumer releases it");
			std::cout << "World streaming material and texture cache retirement and sampler reuse passed\n";
		}
		testMaterialFailure(false);
		testMaterialFailure(true);
		streamer.Clear();
		tick();
		// A load for the old viewpoint occupies the only slot when the observer moves.
		// Its replacement is now farther away than the newly visible full-detail cell.
		{
			auto travel = manifest;
			travel.m_maxConcurrentLoads = 1;
			auto destination = chunk;
			destination.m_name = "Destination";
			destination.m_min.x += 30;
			destination.m_max.x += 30;
			destination.m_full = MakeRepresentation(workspace, "Destination full", source->GetDefaultMaterials());
			travel.m_chunks.Add(destination);
			streamer.SetManifest(std::move(travel));
			streamer.Update({ 0, 0, 0 });
			Drain();
			const auto departure = streamer.GetStatistics();
			Require(departure.m_pendingChunks == 1, "departure must occupy the only load slot");
			Require(departure.m_queuedChunks == 2 && departure.m_queuedFullChunks == 1,
				"only the full-detail chunk must block startup");
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!streamer.GetStatistics().m_liveRoots)
			{
				streamer.Update({ 30, 0, 0 });
				tick();
				Require(streamer.GetDiagnostic().empty() && std::chrono::steady_clock::now() < deadline,
					"waiting for the first publication after moving the observer");
			}
			const auto arrival = streamer.GetStatistics();
			Require(arrival.m_fullChunks == 1 && !arrival.m_proxyChunks,
				"the nearest chunk must get the first free load slot after the observer moves");
			Require(arrival.m_queuedFullChunks == 0 && arrival.m_queuedChunks == 1,
				"the remaining proxy must not block startup after full detail publishes");
			streamer.Clear();
			tick();
		}
		const auto controllerManifest = ManifestDocument(manifest);
		Manifest parsed;
		std::string parsedDiagnostic;
		Require(ParseManifest(YAML::Dump(controllerManifest), parsed, parsedDiagnostic) && parsed.m_chunks.Num() == 1 &&
			parsed.m_gridCellSize == 0 && parsed.m_chunks[0].m_proxyFar.m_world == chunk.m_proxyFar.m_world,
			"shipping manifest schema must parse all three prepared representations");
		{
			auto grid = ManifestDocument(manifest);
			grid["hysteresis"] = 8;
			for (const auto* invalid : { "0", "-1", "16", "15", ".inf", ".nan", "invalid" })
			{
				grid["gridCellSize"] = invalid;
				Require(!ParseManifest(YAML::Dump(grid), parsed, parsedDiagnostic) && !parsedDiagnostic.empty(),
					"an explicit grid size must be finite, positive and greater than twice the hysteresis");
			}
			grid["gridCellSize"] = 32;
			grid["hysteresis"] = 2;
			grid["chunks"][0]["min"] = glm::vec3(-128, -1, -3);
			grid["chunks"][0]["max"] = glm::vec3(128, 1, 5);
			Require(ParseManifest(YAML::Dump(grid), parsed, parsedDiagnostic), "32 metre grid must parse");
			const auto& wide = parsed.m_chunks[0];
			const auto detail = [&](float x, float z)
			{
				return SelectDetail(parsed, wide, { x, 0, z }, EChunkDetail::Unloaded);
			};
			Require(detail(-160, 32) == EChunkDetail::Full && detail(159, -32) == EChunkDetail::Full &&
				detail(-161, 0) == EChunkDetail::ProxyFar && detail(160, 0) == EChunkDetail::ProxyFar &&
				detail(191, -64) == EChunkDetail::ProxyFar && detail(192, 0) == EChunkDetail::Unloaded &&
				detail(-193, 0) == EChunkDetail::Unloaded && detail(0, -65) == EChunkDetail::Unloaded,
				"wide layers must use the nearest occupied cell, with an exclusive maximum and a single owner on the narrow axis");
			parsed.m_bUseNeighborProxies = true;
			Require(detail(-128, 0) == EChunkDetail::Full && detail(127, 0) == EChunkDetail::Full &&
				detail(-129, -1) == EChunkDetail::Proxy && detail(128, 32) == EChunkDetail::Proxy &&
				detail(160, 32) == EChunkDetail::ProxyFar && detail(192, 0) == EChunkDetail::Unloaded,
				"a wide mesh must remain full throughout its footprint and use both HLODs outside it");
			grid["hysteresis"] = 8;
			// The centre (-1, 130) belongs to (-1, 1). Neither AABB corner occupies that cell.
			grid["gridCellSize"] = 128;
			grid["chunks"][0]["min"] = glm::vec3(-12, -1, 116);
			grid["chunks"][0]["max"] = glm::vec3(10, 1, 144);
			Require(ParseManifest(YAML::Dump(grid), parsed, parsedDiagnostic) && parsed.m_gridCellSize == 128 &&
				parsed.m_hysteresis == 8, "version 1 must support a grid alongside distance settings");
			const auto& cell = parsed.m_chunks[0];
			Require(SelectDetail(parsed, cell, { 127, 9000, 0 }, EChunkDetail::Unloaded) == EChunkDetail::Full &&
				SelectDetail(parsed, cell, { 128, 0, -1 }, EChunkDetail::Full) == EChunkDetail::ProxyFar &&
				SelectDetail(parsed, cell, { 256, 0, 0 }, EChunkDetail::ProxyFar) == EChunkDetail::Unloaded,
				"stateless grid selection must floor XZ and use square rings regardless of altitude or resident detail");
			streamer.SetManifest(parsed);
			const auto beforeGrid = streamer.GetStatistics();
			settle({ 0, 0, 0 }, EChunkDetail::Full);
			settle({ 135.75f, 9000, -8 }, EChunkDetail::Full);
			const auto inside = streamer.GetStatistics();
			Require(inside.m_liveRoots == 1 && inside.m_publications == beforeGrid.m_publications + 1 &&
				inside.m_unloads == beforeGrid.m_unloads && !inside.m_queuedChunks,
				"altitude and motion inside the expanded cell must not churn a published full-detail root");
			// Crossing +X must not also move Z, even while Z is just below zero.
			settle({ 136, 0, -1 }, EChunkDetail::ProxyFar);
			settle({ 120, 0, -1 }, EChunkDetail::ProxyFar);
			settle({ 119.75f, 0, -1 }, EChunkDetail::Full);
			settle({ 0, 0, -8.25f }, EChunkDetail::ProxyFar);
			settle({ 0, 0, 8 }, EChunkDetail::Full);

			grid.remove("fullDistance");
			grid.remove("proxySwitchDistance");
			grid.remove("proxyDistance");
			grid["chunks"][0]["min"] = glm::vec3(116, -1, -12);
			grid["chunks"][0]["max"] = glm::vec3(144, 1, 10);
			Require(ParseManifest(YAML::Dump(grid), parsed, parsedDiagnostic),
				"grid manifests must not require distance thresholds");
			streamer.SetManifest(parsed);
			// First observation must floor -1 to cell -1, not retain the previous manifest's cell 0.
			settle({ -1, 0, 0 }, EChunkDetail::ProxyFar);
			settle({ 8, 0, 0 }, EChunkDetail::Full);
			settle({ -8, 0, 135.75f }, EChunkDetail::Full);
			settle({ -8.25f, 0, 0 }, EChunkDetail::ProxyFar);
			settle({ -8.25f, 0, 136 }, EChunkDetail::ProxyFar);
			settle({ 8, 0, 136 }, EChunkDetail::ProxyFar);
			settle({ 8, 0, 119.75f }, EChunkDetail::Full);
			const auto beforeJump = streamer.GetStatistics();
			const glm::vec3 jump(130, 0, 400);
			Math::Frustum gridView;
			gridView.ExtractFrustumPlanes(glm::translate(glm::mat4(1), jump), 1, 60, 0.1f, 700);
			Require(gridView.ContainsPoint({ 130, 0, -1 }), "the distant grid cell must be visible to this camera");
			streamer.Update(jump, &gridView);
			const auto afterJump = streamer.GetStatistics();
			Require(afterJump.m_unloads == beforeJump.m_unloads + 1 && afterJump.m_publications == beforeJump.m_publications &&
				!afterJump.m_liveRoots && !afterJump.m_queuedChunks && !afterJump.m_pendingChunks &&
				!afterJump.m_fullChunks && !afterJump.m_proxyChunks && !afterJump.m_farProxyChunks,
				"jumping several cells must immediately evict even a visible chunk beyond the second ring");
			streamer.Clear();
			tick();

			grid["gridCellSize"] = 64;
			grid["hysteresis"] = 4;
			grid["chunks"][0]["min"] = glm::vec3(-64, -1, 0);
			grid["chunks"][0]["max"] = glm::vec3(0, 1, 64);
			Require(ParseManifest(YAML::Dump(grid), parsed, parsedDiagnostic), "64 metre grid must parse");
			parsed.m_bUseNeighborProxies = true;
			for (int x = -3; x <= 3; ++x)
			{
				for (int z = -3; z <= 3; ++z)
				{
					const auto ring = (std::max)(std::abs(x), std::abs(z));
					const EChunkDetail expected[] = { EChunkDetail::Full, EChunkDetail::Proxy,
						EChunkDetail::ProxyFar, EChunkDetail::Unloaded };
					const glm::vec3 observer(x * 64 - 32, 1000, z * 64 + 32);
					Require(SelectDetail(parsed, parsed.m_chunks[0], observer, EChunkDetail::Full) == expected[ring],
						"only the observer cell may select full detail, including across negative coordinates and corners");
				}
			}
			streamer.SetManifest(parsed);
			settle({ -32, 0, 32 }, EChunkDetail::Full);
			const auto initial = streamer.GetStatistics();
			settle({ 3.75f, 0, 67.75f }, EChunkDetail::Full);
			Require(streamer.GetStatistics().m_publications == initial.m_publications,
				"sub-margin diagonal movement must not reload the cell");
			settle({ 4, 0, 68 }, EChunkDetail::Proxy);
			settle({ -4, 0, 60 }, EChunkDetail::Proxy);
			settle({ 68, 0, 68 }, EChunkDetail::ProxyFar);
			settle({ 59.75f, 0, 32 }, EChunkDetail::Proxy);
			settle({ -4.25f, 0, 32 }, EChunkDetail::Full);
			Require(streamer.GetStatistics().m_publications == initial.m_publications + 4 &&
				streamer.GetStatistics().m_liveRoots == 1 && resident,
				"only actual ring transitions may replace a streamed root, preserving resident gameplay");
			streamer.Clear();
			tick();
		}
		std::ofstream(workspace / "Content" / "ControllerChunks.yaml") << controllerManifest;
		Require(registry->ScanContentFolder() && registry->CompleteScanProcessing(),
			"shipping manifest must be discoverable through the real Content resolver");
		Drain();
		auto controllerDocument = MakePrefab("Serialized world chunk controller", chunk.m_full.m_models[0]);
		controllerDocument["gameObjects"][0]["mobilityType"] = "Stationary";
		controllerDocument["components"][0]["typename"] = "Sailor::WorldStreamingComponent";
		auto controllerProperties = controllerDocument["components"][0]["overrideProperties"];
		controllerProperties.remove("model");
		controllerProperties["manifestPath"] = "ControllerChunks.yaml";
		auto controllerPrefab = App::GetSubmodule<PrefabImporter>()->Create();
		controllerPrefab->Deserialize(controllerDocument);
		auto controllerOwner = world->Instantiate(controllerPrefab);
		Require(static_cast<bool>(controllerOwner), "serialized streaming controller must instantiate through reflection");
		auto controller = controllerOwner->GetComponent<WorldStreamingComponent>();
		Require(controller && controller->GetManifestPath() == "ControllerChunks.yaml",
			"serialized controller properties must reach the shipping component");
		Require(!controller->GetStatistics().m_bHasObserver, "a new component has not evaluated visibility yet");
		const auto settleController = [&](bool loaded)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			for (;;)
			{
				tick();
				const auto stats = controller->GetStatistics();
				Require(!stats.m_bFailed && stats.m_queuedChunks >= stats.m_pendingChunks,
					"the warmup queue must include in-flight requests");
				if (stats.m_bHasObserver && stats.m_queuedChunks == 0 && stats.m_fullChunks == (loaded ? 1u : 0u) &&
					stats.m_proxyChunks == 0 && (loaded || stats.m_unloads > 0))
				{
					break;
				}
				Require(std::chrono::steady_clock::now() < deadline,
					"serialized controller must load its manifest and follow the active camera");
			}
		};
		settleController(true);
		camera->GetTransformComponent().SetPosition(glm::vec4(1000, 0, 0, 1));
		settleController(false);
		camera->GetTransformComponent().SetPosition(glm::vec4(0, 0, 3, 1));
		settleController(true);
		ModelPtr controllerModel;
		auto controllerModelTask = models->LoadModel(chunk.m_full.m_models[0], controllerModel);
		controllerModelTask->Wait();
		auto controllerMesh = controllerModel->GetMeshes()[0];
		controllerModelTask = nullptr;
		controllerModel.Clear();
		world->Destroy(controllerOwner);
		for (uint32_t i = 0; i < 8; ++i)
		{
			tick();
			models->CollectGarbage();
		}
		Require(!controller && world->GetGameObjects().Num() == 2 && controllerMesh.NumRefs() == 1,
			"controller EndPlay must remove loaded roots and retire GPU geometry through the importer collector");
		controllerMesh.Clear();
		engine->ExitWorld(world.GetRawPtr());
		engine->ProcessPendingWorldExits();
		world = engine->CreateEmptyWorld("Streaming preview", EngineLoop::EditorWorldMask);
		editor->SetWorld(world.GetRawPtr());
		previous = FrameState{};
		auto authoredCamera = world->GetGameObjects()[0];
		auto editorCamera = world->GetGameObjects()[1];
		Require(editorCamera->GetComponent<CameraComponent>()->GetEditorRole(),
			"the preview must follow the independent editor camera");
		authoredCamera->GetTransformComponent().SetPosition(glm::vec4(1000, 0, 0, 1));
		editorCamera->GetTransformComponent().SetPosition(glm::vec4(0, 0, 3, 1));
		controllerOwner = world->Instantiate(controllerPrefab);
		controller = controllerOwner->GetComponent<WorldStreamingComponent>();
		const auto authored = WorldPrefab::FromWorld(world.GetRawPtr());
		Require(authored && authored->IsReady() && authored->GetGameObjects().Num() == 2,
			"the editor document must contain only its authored camera and controller");
		settleController(true);
		const auto previewObjects = world->GetGameObjects();
		Require(!controller->IsValid() && previewObjects.Num() == 4 && previewObjects[3]->IsStreamed(),
			"editor preview must add geometry without running gameplay");
		const auto preview = WorldPrefab::FromWorld(world.GetRawPtr());
		Require(preview && preview->IsReady() && YAML::Dump(preview->Serialize()) == YAML::Dump(authored->Serialize()),
			"streamed preview geometry must never enter the saved world or the Play snapshot");
		editorCamera->GetTransformComponent().SetPosition(glm::vec4(1000, 0, 0, 1));
		settleController(false);
		controller->SetObserver(authoredCamera);
		authoredCamera->GetTransformComponent().SetPosition(glm::vec4(0, 0, 3, 1));
		settleController(true);
		controller->SetManifestPath("");
		tick();
		Require(world->GetGameObjects().Num() == 3 && controller->GetStatistics().m_liveRoots == 0,
			"clearing the manifest in the inspector must retire the preview");
		controller->SetManifestPath("ControllerChunks.yaml");
		settleController(true);
		std::cout << "Editor streaming preview passed: editor camera, explicit observer, manifest edits and clean world snapshot\n";
		std::cout << "World streaming native lifecycle passed: full/proxy/unload/reload, pending GPU retention, stale-load cancellation; "
			<< geometryBytes << " uploaded geometry bytes detached; invalid dependencies and failed GPU initialization recovered\n";
		std::cout << "Serialized WorldStreamingComponent: async manifest, reflected BeginPlay, active-camera unload/reload and EndPlay GPU release passed\n";
	}
}
