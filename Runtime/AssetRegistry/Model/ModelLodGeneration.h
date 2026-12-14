#pragma once

#include "AssetRegistry/Model/ModelImporter.h"

namespace Sailor::ModelLodGeneration
{
	// Reuse the base vertex stream when only additional index ranges are needed.
	TVector<uint32_t> Simplify(const ModelImporter::MeshContext& mesh, float targetRatio);
	void Generate(TVector<ModelImporter::MeshContext>& meshes, uint32_t numLods, float reductionFactor);
	void Prepare(const ModelAssetInfo& assetInfo, TVector<ModelImporter::MeshContext>& meshes);
}
