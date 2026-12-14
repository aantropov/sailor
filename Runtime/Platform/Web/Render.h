#pragma once

#include "ECS/StaticMeshRendererECS.h"
#include "RHI/SceneView.h"
#include "Platform/Web/Landscape.h"
#include "Platform/Web/Overlay.h"
#include "Settings/GraphicsSettings.h"

namespace Sailor::Web
{
	struct Frame
	{
		World& world;
		const FrameState& time;
		const TVector<uint32_t>& sources;
		const TVector<glm::mat4>& transforms;
		const TVector<TerrainMesh>& terrain;
		const Overlay::Frame* ui;
	};

	void ValidateRenderer(FileId uid);
	void Initialize(World& world, const uint8_t* data, size_t length, const uint8_t* geometry, size_t bytes,
		const uint8_t* clouds, size_t cloudBytes);
	void Render(const Frame& frame);
}
