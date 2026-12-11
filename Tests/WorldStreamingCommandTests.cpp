#include "WorldStreaming/WorldChunkStreamer.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "Components/CameraComponent.h"
#include "Components/MeshRendererComponent.h"
#include "Components/WorldStreamingComponent.h"
#include "Engine/EngineLoop.h"
#include "Engine/GameObject.h"
#include "ECS/TransformECS.h"
#include "RHI/Renderer.h"
#include "RHI/Buffer.h"
#include "RHI/Fence.h"
#include "Support/RendererReady.h"
#include "Support/ScopeExit.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>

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
		const TVector<FileId>& materials)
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
		result.m_models.push_back(modelId);
		for (const auto& id : materials)
		{
			result.m_materials.push_back(id);
		}
		const auto worldPath = workspace / "Content" / (prefix + ".world");
		YAML::Node document;
		document["name"] = prefix;
		document["prefabs"].push_back(MakePrefab(prefix, modelId));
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
		Require(SelectDetail(manifest, chunk, { 315, 9999, 30 }, EChunkDetail::Unloaded) == EChunkDetail::Full,
			"selection must use actual horizontal geometry bounds, independent of camera altitude");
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
		manifest.m_chunks.push_back(chunk);
		auto world = engine->CreateEmptyWorld("World streaming lifecycle", EngineLoop::DefaultWorldMask);
		WorldChunkStreamer streamer(world.GetRawPtr());
		streamer.SetManifest(manifest);
		ScopeExit cleanup([&]()
		{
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
		};
		const auto settle = [&](glm::vec3 observer, EChunkDetail detail)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			for (;;)
			{
				streamer.Update(observer);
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
		RequirePendingMeshUpload([&]()
		{
			streamer.Update({ 0, 0, 0 });
		}, [&]()
		{
			streamer.Update({ 0, 0, 0 });
			const auto stats = streamer.GetStatistics();
			Require(stats.m_fullChunks == 0 && stats.m_proxyChunks == 1 && stats.m_pendingChunks == 1 &&
				streamer.GetDiagnostic().empty(), "unfinished GPU upload must retain old proxy without a hole or failure retry");
			Require(!models->ReleaseUnusedModel(chunk.m_full.m_models[0]), "pending GPU payload must prevent cache eviction");
		});
		Drain();
		settle({ 0, 0, 0 }, EChunkDetail::Full);
		ModelPtr retained;
		auto retainedTask = models->LoadModel(chunk.m_full.m_models[0], retained);
		retainedTask->Wait();
		retainedTask = nullptr;
		Require(retained && retained->IsReady() && !models->ReleaseUnusedModel(chunk.m_full.m_models[0]),
			"active world and explicit consumers must prevent model eviction");
		auto oldMesh = retained->GetMeshes()[0];
		const size_t geometryBytes = oldMesh->m_vertexBuffer->GetSize() + oldMesh->m_indexBuffer->GetSize();
		Require(geometryBytes > 0 && oldMesh.NumRefs() > 1, "fixture must own real uploaded GPU geometry");
		retained.Clear();
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		settle({ 80, 0, 0 }, EChunkDetail::ProxyFar);
		settle({ 1000, 0, 0 }, EChunkDetail::Unloaded);
		for (uint32_t i = 0; i < 8; ++i)
		{
			streamer.Update({ 1000, 0, 0 });
			tick();
		}
		Require(streamer.GetStatistics().m_liveRoots == 0 && resident && world->GetGameObjects().Num() == 2,
			"unload must destroy chunk roots while preserving gameplay and camera actors");
		std::cout << "Unloaded native mesh references=" << oldMesh.NumRefs() << " accepted cache retirements="
			<< streamer.GetStatistics().m_evictedModels << '\n';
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
		Manifest badModel = manifest;
		badModel.m_chunks[0].m_full = MakeRepresentation(workspace, "Undeclared model world", source->GetDefaultMaterials());
		badModel.m_chunks[0].m_full.m_models = chunk.m_full.m_models;
		streamer.SetManifest(badModel);
		settle({ 30, 0, 0 }, EChunkDetail::Proxy);
		awaitFailure();
		Require(streamer.GetDiagnostic().find("undeclared model") != std::string::npos,
			"a world referring to an undeclared model must fail before publication");
		Manifest badMaterial = manifest;
		badMaterial.m_chunks[0].m_full.m_materials.clear();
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
		streamer.Clear();
		tick();
		const auto controllerManifest = ManifestDocument(manifest);
		Manifest parsed;
		std::string parsedDiagnostic;
		Require(ParseManifest(YAML::Dump(controllerManifest), parsed, parsedDiagnostic) && parsed.m_chunks.size() == 1 &&
			parsed.m_chunks[0].m_proxyFar.m_world == chunk.m_proxyFar.m_world,
			"shipping manifest schema must parse all three prepared representations");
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
		const auto settleController = [&](bool loaded)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			for (;;)
			{
				tick();
				const auto stats = controller->GetStatistics();
				if (stats.m_pendingChunks == 0 && stats.m_fullChunks == (loaded ? 1u : 0u) &&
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
		std::cout << "World streaming native lifecycle passed: full/proxy/unload/reload, pending GPU retention, stale-load cancellation; "
			<< geometryBytes << " uploaded geometry bytes detached; invalid dependencies and failed GPU initialization recovered; cache evictions="
			<< streamer.GetStatistics().m_evictedModels << '\n';
		std::cout << "Serialized WorldStreamingComponent: async manifest, reflected BeginPlay, active-camera unload/reload and EndPlay GPU release passed\n";
	}
}
