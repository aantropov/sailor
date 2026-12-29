#include "ModelImporter.h"
#include "Sailor.h"

#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Animation/AnimationAssetInfo.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Model/ModelLodGeneration.h"
#include "ModelAssetInfo.h"
#include "Memory/ObjectAllocator.hpp"
#include "RHI/Renderer.h"
#include "RHI/ModelVertex.h"
#include "RHI/VertexDescription.h"
#include "YamlExceptionBoundary.h"

#include <filesystem>
#include <limits>
#include <string>
#include <utility>


using namespace Sailor;

ModelImporter::ModelImporter(ModelAssetInfoHandler* infoHandler, Tasks::Scheduler* scheduler, AssetRegistry* assetRegistry) :
	m_scheduler(scheduler),
	m_assetRegistry(assetRegistry)
{
	SAILOR_PROFILE_FUNCTION();
	m_source = TUniquePtr<Source>::Make(*this, *infoHandler);
	m_allocator = Memory::ObjectAllocatorPtr::Make(Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
}

ModelImporter::~ModelImporter()
{
	m_source->Unsubscribe();
	for (auto& model : m_source->m_loadedModels)
	{
		model.m_second.DestroyObject(m_allocator);
	}
}

std::string ModelImporter::GetLodCacheFilename(const FileId& fileId, uint32_t lodLevel)
{
	if (!fileId || lodLevel == 0u)
	{
		return {};
	}

	const auto filename = Workspace::PathFromUtf8(fileId.ToString() + "_lod" + std::to_string(lodLevel) + ".bin");
	return filename == filename.filename() ? Workspace::PathToUtf8(filename) : std::string{};
}

void ModelImporter::GenerateLods(TVector<MeshContext>& meshes, uint32_t numLods, float reductionFactor)
{
	ModelLodGeneration::Generate(meshes, numLods, reductionFactor);
}

void ModelImporter::OnUpdateAssetInfo(AssetInfoPtr assetInfo, bool bWasExpired)
{
	SAILOR_PROFILE_FUNCTION();
	SAILOR_PROFILE_TEXT(assetInfo->GetAssetFilepath());
	if (ModelAssetInfoPtr modelAssetInfo = dynamic_cast<ModelAssetInfoPtr>(assetInfo))
	{
		UpdateGeneratedAssets(modelAssetInfo, bWasExpired);
	}
}

void ModelImporter::OnImportAsset(AssetInfoPtr assetInfo)
{
	if (ModelAssetInfoPtr modelAssetInfo = dynamic_cast<ModelAssetInfoPtr>(assetInfo))
	{
		UpdateGeneratedAssets(modelAssetInfo, true);
	}
}

bool ModelImporter::UpdateGeneratedAssets(ModelAssetInfoPtr assetInfo, bool bWasExpired)
{
	if (!assetInfo->IsWritable())
	{
		return true;
	}

	AssetRegistry& assetRegistry = *m_assetRegistry;
	auto areGeneratedAssetsValid = [&assetRegistry](const TVector<FileId>& fileIds, bool bRequireUniqueFileIds)
	{
		TSet<FileId> uniqueFileIds;
		for (const FileId& fileId : fileIds)
		{
			if (!fileId || (bRequireUniqueFileIds && uniqueFileIds.Contains(fileId)) ||
				assetRegistry.GetAssetInfoPtr(fileId) == nullptr)
			{
				return false;
			}
			uniqueFileIds.Insert(fileId);
		}
		return true;
	};

	const TVector<FileId>& materials = assetInfo->GetDefaultMaterials();
	const bool bMaterialsNeedRepair = !materials.IsEmpty() &&
		!areGeneratedAssetsValid(materials, false);
	const bool bGenerateMaterials = assetInfo->ShouldGenerateMaterials() &&
		(bWasExpired || bMaterialsNeedRepair);

	const TVector<FileId>& animations = assetInfo->GetAnimations();
	bool bAnimationsNeedRepair = !areGeneratedAssetsValid(animations, true);
	for (const FileId& fileId : animations)
	{
		const auto* animation = assetRegistry.GetAssetInfoPtr<AnimationAssetInfoPtr>(fileId);
		std::error_code error;
		bAnimationsNeedRepair |= animation == nullptr ||
			!std::filesystem::is_regular_file(Workspace::PathFromUtf8(animation->GetMetaFilepath()), error);
	}
	const bool bGenerateAnimations = bWasExpired || bAnimationsNeedRepair;
	if (!bGenerateMaterials && !bGenerateAnimations)
	{
		return true;
	}

	const auto token = assetRegistry.BeginAssetProcessing(assetInfo);
	if (!token)
	{
		return false;
	}

	TVector<FileId> previousMaterials = materials;
	TVector<FileId> previousAnimations = animations;
	bool bSucceeded = true;
	if (bGenerateMaterials)
	{
		bSucceeded = GenerateMaterialAssets(assetInfo);
	}
	bool bAnimationsChanged = false;
	if (bSucceeded && bGenerateAnimations)
	{
		bSucceeded = GenerateAnimationAssets(assetInfo, bAnimationsChanged);
	}
	if (bSucceeded && (previousMaterials != assetInfo->GetDefaultMaterials() || bAnimationsChanged))
	{
		bSucceeded = assetInfo->SaveMetaFile();
	}
	if (!bSucceeded)
	{
		assetInfo->GetDefaultMaterials() = std::move(previousMaterials);
		assetInfo->GetAnimations() = std::move(previousAnimations);
	}

	assetRegistry.CompleteAssetProcessing(token, bSucceeded);
	return bSucceeded;
}

Tasks::TaskPtr<ModelPtr> ModelImporter::LoadModel(FileId uid, ModelPtr& outModel)
{
	SAILOR_PROFILE_FUNCTION();
	ModelAssetInfoPtr pAssetInfo = m_assetRegistry->GetAssetInfoPtr<ModelAssetInfoPtr>(uid);

	// Check promises first
	auto& promise = m_source->m_promises.At_Lock(uid, nullptr);
	auto& loadedModel = m_source->m_loadedModels.At_Lock(uid, ModelPtr());

	if (promise && !promise->IsFinished())
	{
		// Loading tasks may still be writing the model, including its CPU meshes.
		outModel = loadedModel;
		auto result = promise;
		m_source->m_loadedModels.Unlock(uid);
		m_source->m_promises.Unlock(uid);
		return result;
	}
	if (promise && !promise->GetResult())
	{
		loadedModel = nullptr;
		promise = nullptr;
	}

	// Check loaded assets
	if (loadedModel)
	{
		const bool bNeedCpuBuffers = pAssetInfo && pAssetInfo->ShouldKeepCpuBuffers() && !loadedModel->HasCpuMeshes();
		if (bNeedCpuBuffers)
		{
			loadedModel = nullptr;
			promise = nullptr;
		}
		else
		{
			outModel = loadedModel;
			auto res = promise ? promise : Tasks::TaskPtr<ModelPtr>::Make(outModel);

			m_source->m_loadedModels.Unlock(uid);
			m_source->m_promises.Unlock(uid);

			return res;
		}
	}

	// There is no promise, we need to load model
	if (pAssetInfo)
	{
		SAILOR_PROFILE_TEXT(pAssetInfo->GetAssetFilepath());

		ModelPtr pModel = ModelPtr::Make(m_allocator, uid);

		promise = CreateModelTask(pModel, pAssetInfo, false);

		outModel = loadedModel = pModel;
		promise->Run();
		auto result = promise;

		m_source->m_loadedModels.Unlock(uid);
		m_source->m_promises.Unlock(uid);

		return result;
	}

	outModel = nullptr;
	m_source->m_loadedModels.Unlock(uid);
	m_source->m_promises.Unlock(uid);

	return Tasks::TaskPtr<ModelPtr>();
}

Tasks::TaskPtr<ModelPtr> ModelImporter::CreateTransientModel(FileId uid,
	const Memory::ObjectAllocatorPtr& allocator, ModelPtr& outModel)
{
	auto* info = m_assetRegistry->GetAssetInfoPtr<ModelAssetInfoPtr>(uid);
	if (!info || !allocator)
	{
		return {};
	}
	std::string metadata, diagnostic;
	YAML::Node document;
	auto settings = TSharedPtr<ModelAssetInfo>::Make();
	if (!AssetRegistry::ReadAllTextFile(info->GetMetaFilepath(), metadata) ||
		!External::TryLoadYaml(metadata, document, diagnostic) ||
		!External::GuardYamlExceptions([&]() { settings->Deserialize(document); }, diagnostic) ||
		settings->GetFileId() != uid)
	{
		return {};
	}
	outModel = ModelPtr::Make(allocator, uid);
	auto task = CreateModelTask(outModel, info, true, settings);
	task->Run();
	return task;
}

Tasks::TaskPtr<ModelPtr> ModelImporter::CreateModelTask(ModelPtr pModel, ModelAssetInfoPtr pAssetInfo, bool bTransient,
	const TSharedPtr<ModelAssetInfo>& settings)
{
	const auto* options = settings ? settings.GetRawPtr() : pAssetInfo;
	struct Data
	{
		TVector<MeshContext> m_parsedMeshes;
#if defined(SAILOR_IOS)
		struct MobileUpload
		{
			TVector<RHI::MobileModelVertex> m_vertices;
			TVector<uint32_t> m_lodOffsets;
			TVector<Math::AABB> m_indexBounds;

			explicit MobileUpload(MeshContext& mesh)
			{
				if (!mesh.HasGeometry())
				{
					return;
				}
				// Dense, street-sized rigid pieces can cross several city blocks.
				const glm::vec3 extents = mesh.bounds.GetExtents();
				if (mesh.lods.IsEmpty() && glm::any(glm::greaterThanEqual(extents, glm::vec3(6.0f))))
				{
					m_indexBounds = RHI::RHIMesh::BuildIndexBounds(mesh.outVertices, mesh.outIndices);
				}
				size_t count = mesh.outVertices.Num();
				for (const auto& lod : mesh.lods)
				{
					count += lod.m_vertices.Num();
				}
				m_vertices.Reserve(count);
				m_lodOffsets.Reserve(mesh.lods.Num());
				auto append = [this](auto& vertices)
				{
					for (const auto& vertex : vertices)
					{
						m_vertices.Emplace(vertex);
					}
					vertices.Clear();
				};
				append(mesh.outVertices);
				for (auto& lod : mesh.lods)
				{
					m_lodOffsets.Add(static_cast<uint32_t>(m_vertices.Num()));
					if (!lod.m_bHidden && !lod.m_indices.IsEmpty())
					{
						append(lod.m_vertices);
					}
				}
			}
		};
		TVector<MobileUpload> m_uploads;
#endif
		bool m_bIsImported = false;
	};

	auto loadDataTask = Tasks::CreateTask<TSharedPtr<Data>>("Load model"_h,
		[pAssetInfo, pModel, bTransient, sourcePath = pAssetInfo->GetAssetFilepath(),
			unitScale = options->GetUnitScale(), batchByMaterial = options->ShouldBatchByMaterial(),
			flipTexcoordY = options->ShouldFlipTexcoordY(),
			bPreparePicking = !bTransient && App::IsEditorMode(),
			bKeepCpuBuffers = !bTransient && pAssetInfo->ShouldKeepCpuBuffers(),
			bGenerateBLAS = !bTransient && pAssetInfo->ShouldGenerateBLAS()
#if defined(SAILOR_MODEL_IMPORT_TEST_HOOKS)
		, this
#endif
		]() mutable
		{
			TSharedPtr<Data> pData = TSharedPtr<Data>::Make();
			pData->m_bIsImported = ImportGeometry(sourcePath, unitScale, batchByMaterial, flipTexcoordY,
				*pModel, pData->m_parsedMeshes);
			if (!pData->m_bIsImported)
			{
				return pData;
			}

			if (!bTransient)
			{
				ModelLodGeneration::Prepare(*pAssetInfo, pData->m_parsedMeshes);
			}
#if defined(SAILOR_MODEL_IMPORT_TEST_HOOKS)
			if (m_beforeCpuPreparationForTests)
			{
				m_beforeCpuPreparationForTests();
			}
#endif
			if (bKeepCpuBuffers || bGenerateBLAS)
			{
				pModel->m_cpuMeshes.Reserve(pData->m_parsedMeshes.Num());
				for (const auto& mesh : pData->m_parsedMeshes)
				{
					if (!mesh.HasGeometry())
					{
						continue;
					}
					Model::MeshCpuData cpuMesh{};
					cpuMesh.m_vertices = mesh.outVertices;
					cpuMesh.m_indices = mesh.outIndices;
					cpuMesh.m_bounds = mesh.bounds;
					cpuMesh.m_materialIndex = static_cast<int32_t>(mesh.materialSlot);
					pModel->m_cpuMeshes.Add(std::move(cpuMesh));
				}
			}
			pModel->ProceedCpuMeshes(bGenerateBLAS, bKeepCpuBuffers);
			// Reuse the ray tracing acceleration structure when available. Otherwise
			// retain only indexed positions from the original LOD for editor clicks.
			if (bPreparePicking && !pModel->HasBLAS())
			{
				pModel->m_pickMeshes.Reserve(pData->m_parsedMeshes.Num());
				for (const auto& mesh : pData->m_parsedMeshes)
				{
					if (!mesh.HasGeometry())
					{
						continue;
					}
					Model::PickMesh pick{};
					pick.m_bounds = mesh.bounds;
					pick.m_indices = mesh.outIndices;
					pick.m_positions.Reserve(mesh.outVertices.Num());
					for (const auto& vertex : mesh.outVertices)
					{
						pick.m_positions.Add(vertex.m_position);
					}
					pModel->m_pickMeshes.Add(std::move(pick));
				}
			}
#if defined(SAILOR_IOS)
			// Pack on the importing worker after all full-precision consumers have finished.
			pData->m_uploads.Reserve(pData->m_parsedMeshes.Num());
			for (auto& mesh : pData->m_parsedMeshes)
			{
				pData->m_uploads.Emplace(mesh);
			}
#endif
			return pData;
		});

	return
		loadDataTask
			->Then<ModelPtr>(
				[pModel, bTransient](TSharedPtr<Data> pData) mutable
				{
					if (pData->m_bIsImported)
					{
						pModel->m_meshes.Reserve(pData->m_parsedMeshes.Num());

						for (size_t meshIndex = 0; meshIndex < pData->m_parsedMeshes.Num(); ++meshIndex)
						{
							auto& mesh = pData->m_parsedMeshes[meshIndex];
#if defined(SAILOR_IOS)
							auto& upload = pData->m_uploads[meshIndex];
							auto uploadVertices = std::move(upload.m_vertices);
#else
							auto uploadVertices = std::move(mesh.outVertices);
#endif
							if (uploadVertices.IsEmpty() || mesh.outIndices.IsEmpty())
							{
								continue;
							}

							RHI::RHIMeshPtr pMesh = RHI::Renderer::GetDriver()->CreateMesh();
							pMesh->m_vertexDescription =
								RHI::Renderer::GetDriver()
									->GetOrAddVertexDescription<RHI::ModelUploadVertex>();
							pMesh->m_bounds = mesh.bounds;
							if (bTransient && mesh.materialIndex < 0)
							{
								pMesh->m_materialIndex = (std::numeric_limits<uint32_t>::max)();
							}
							else
							{
								pMesh->m_materialIndex = mesh.materialSlot != (std::numeric_limits<uint32_t>::max)()
									? mesh.materialSlot : static_cast<uint32_t>(meshIndex);
							}
							pMesh->m_bakedVolumeScale = mesh.bakedVolumeScale;
							pMesh->m_indexCount = static_cast<uint32_t>(mesh.outIndices.Num());
#if defined(SAILOR_IOS)
							pMesh->m_indexBounds = std::move(upload.m_indexBounds);
#endif
							TVector<uint32_t> uploadIndices = std::move(mesh.outIndices);
							pMesh->m_firstIndex = 0u;
							pMesh->m_vertexOffset = 0u;
							pMesh->m_lods.Reserve(mesh.lods.Num());
							for (const auto& lodGeometry : mesh.lods)
							{
								RHI::RHIMeshPtr lodMesh = RHI::Renderer::GetDriver()->CreateMesh();
								lodMesh->m_vertexDescription = pMesh->m_vertexDescription;
								lodMesh->m_bounds = pMesh->m_bounds;
								lodMesh->m_materialIndex = pMesh->m_materialIndex;
								lodMesh->m_bakedVolumeScale = pMesh->m_bakedVolumeScale;
								if (lodGeometry.m_bHidden)
								{
									lodMesh->m_indexCount = 0;
								}
								else if (lodGeometry.m_indices.IsEmpty())
								{
									const auto& previous = pMesh->m_lods.IsEmpty() ? pMesh : *pMesh->m_lods.Last();
									lodMesh->m_indexCount = previous->m_indexCount;
									lodMesh->m_firstIndex = previous->m_firstIndex;
									lodMesh->m_vertexOffset = previous->m_vertexOffset;
								}
								else
								{
									lodMesh->m_indexCount = static_cast<uint32_t>(lodGeometry.m_indices.Num());
									lodMesh->m_firstIndex = static_cast<uint32_t>(uploadIndices.Num());
#if defined(SAILOR_IOS)
									lodMesh->m_vertexOffset = upload.m_lodOffsets[pMesh->m_lods.Num()];
#else
									lodMesh->m_vertexOffset = static_cast<uint32_t>(uploadVertices.Num());
									uploadVertices.AddRange(lodGeometry.m_vertices);
#endif
									uploadIndices.AddRange(lodGeometry.m_indices);
								}
								pMesh->m_lods.Add(std::move(lodMesh));
							}
							RHI::Renderer::GetDriver()->UpdateMesh(pMesh,
								uploadVertices.GetData(),
								sizeof(RHI::ModelUploadVertex) * uploadVertices.Num(),
								uploadIndices.GetData(),
								sizeof(uint32_t) * uploadIndices.Num());
							if (pMesh->HasInitializationFailed())
							{
								return ModelPtr{};
							}
							for (auto& lodMesh : pMesh->m_lods)
							{
								lodMesh->m_vertexBuffer = pMesh->m_vertexBuffer;
								lodMesh->m_indexBuffer = pMesh->m_indexBuffer;
							}

							pModel->m_meshes.Emplace(pMesh);
						}

						pModel->Flush();
					}
					return pModel->IsStructurallyReady() ? pModel : ModelPtr{};
				},
				"Update RHI Meshes"_h,
				EThreadType::RHI)
			->ToTaskWithResult();
}

void ModelImporter::CollectGarbage()
{
	m_source->m_promises.LockAll();
	auto ids = m_source->m_promises.GetKeys();
	m_source->m_promises.UnlockAll();

	for (const auto& id : ids)
	{
		auto& promise = m_source->m_promises.At_Lock(id);
		if (!promise || promise->IsFinished())
		{
			if (promise && !promise->GetResult())
			{
				m_source->m_loadedModels.Remove(id);
			}
			// Read and removal share the stripe, so a retry cannot replace this attempt in between.
			m_source->m_promises.ForcelyRemove(id);
		}
		m_source->m_promises.Unlock(id);
	}
	CollectPendingUnloads();
}

bool ModelImporter::TryUnloadAsset(FileId uid, bool bForce)
{
	if (bForce)
	{
		Tasks::TaskPtr<ModelPtr> task;
		if (m_source->m_promises.TryGet(uid, task) && task)
		{
			task->Wait();
		}
		ModelPtr model;
		if (m_source->m_loadedModels.TryGet(uid, model) && model && model->IsStructurallyReady() &&
			!model->IsReady() && !model->HasGpuInitializationFailed())
		{
			RHI::Renderer::GetDriver()->WaitIdle();
		}
	}
	ModelPtr retired;
	return TryUnloadCachedAsset(uid, bForce, m_source->m_promises, m_source->m_loadedModels,
		[](const ModelPtr& model)
		{
			return model.GetNumRetainedReferences() == 1 &&
				(!model->IsStructurallyReady() || model->IsReady() || model->HasGpuInitializationFailed());
		}, retired);
}
