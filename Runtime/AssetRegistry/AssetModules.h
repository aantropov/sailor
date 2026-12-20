#pragma once

#include "Sailor.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Animation/AnimationControllerImporter.h"
#include "AssetRegistry/Animation/AnimationImporter.h"
#include "AssetRegistry/Audio/AudioImporter.h"
#include "AssetRegistry/FrameGraph/FrameGraphImporter.h"
#include "AssetRegistry/Landscape/LandscapeVegetationAsset.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Prefab/PrefabImporter.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "ECS/ECS.h"
#include "FrameGraph/FrameGraphNode.h"

namespace Sailor
{
	inline AssetRegistry* RegisterAssetModules(bool bCpuOnly, FrameGraphImporter::PrepareSamplers prepare = nullptr)
	{
		auto* registry = App::AddSubmodule(TSubmodule<AssetRegistry>::Make());
		App::AddSubmodule(TSubmodule<DefaultAssetInfoHandler>::Make(registry));
		App::AddSubmodule(TSubmodule<LandscapeVegetationAssetInfoHandler>::Make(registry));

		auto* textures = App::AddSubmodule(TSubmodule<TextureAssetInfoHandler>::Make(registry));
		auto* shaders = App::AddSubmodule(TSubmodule<ShaderAssetInfoHandler>::Make(registry));
		auto* models = App::AddSubmodule(TSubmodule<ModelAssetInfoHandler>::Make(registry));
		auto* animations = App::AddSubmodule(TSubmodule<AnimationAssetInfoHandler>::Make(registry));
		auto* controllers = App::AddSubmodule(TSubmodule<AnimationControllerAssetInfoHandler>::Make(registry));
		auto* sets = App::AddSubmodule(TSubmodule<AnimationSetAssetInfoHandler>::Make(registry));
		auto* audio = App::AddSubmodule(TSubmodule<AudioAssetInfoHandler>::Make(registry));
		auto* materials = App::AddSubmodule(TSubmodule<MaterialAssetInfoHandler>::Make(registry));
		auto* graphs = App::AddSubmodule(TSubmodule<FrameGraphAssetInfoHandler>::Make(registry));
		auto* prefabs = App::AddSubmodule(TSubmodule<PrefabAssetInfoHandler>::Make(registry));
		auto* worlds = App::AddSubmodule(TSubmodule<WorldPrefabAssetInfoHandler>::Make(registry));

		App::AddSubmodule(TSubmodule<ModelImporter>::Make(models, App::GetSubmodule<Tasks::Scheduler>(), registry));
		if (!bCpuOnly)
		{
			App::AddSubmodule(TSubmodule<TextureImporter>::Make(textures));
			App::AddSubmodule(TSubmodule<ShaderCompiler>::Make(shaders));
			App::AddSubmodule(TSubmodule<AnimationImporter>::Make(animations));
			App::AddSubmodule(TSubmodule<AnimationControllerImporter>::Make(controllers, sets));
			App::AddSubmodule(TSubmodule<AudioImporter>::Make(audio));
			App::AddSubmodule(TSubmodule<MaterialImporter>::Make(materials));
			App::AddSubmodule(TSubmodule<FrameGraphImporter>::Make(graphs, prepare));
			App::AddSubmodule(TSubmodule<ECS::ECSFactory>::Make());
			App::AddSubmodule(TSubmodule<Framegraph::FrameGraphBuilder>::Make());
			App::AddSubmodule(TSubmodule<PrefabImporter>::Make(prefabs));
			App::AddSubmodule(TSubmodule<WorldPrefabImporter>::Make(worlds));
		}
		return registry;
	}
}
