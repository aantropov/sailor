#include "ReflectionFilter.h"
#include "RHI/CommandList.h"
#include "RHI/Cubemap.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

bool ReflectionFilter::Prepare(bool bImmediate, bool includeSheen)
{
	for (const auto& [path, shader] : { std::pair("Shaders/ComputeEnvMap_IBL.shader", &m_specular),
		std::pair("Shaders/ComputeSheenEnvMap.shader", &m_sheen) })
	{
		if (*shader || (!includeSheen && shader == &m_sheen))
		{
			continue;
		}
		if (auto info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(path))
		{
			auto compiler = App::GetSubmodule<ShaderCompiler>();
			if (bImmediate)
			{
				compiler->LoadShader_Immediate(info->GetFileId(), *shader);
			}
			else
			{
				compiler->LoadShader(info->GetFileId(), *shader);
			}
		}
	}
	return m_specular && m_specular->IsReady() && (!includeSheen || (m_sheen && m_sheen->IsReady()));
}

bool ReflectionFilter::Record(const RHICommandListPtr& command, const RHICubemapPtr& source,
	const RHICubemapPtr& specular, const RHICubemapPtr& sheen) const
{
	auto& driver = Renderer::GetDriver();
	auto commands = Renderer::GetDriverCommands();

	// GGX uses an unfiltered base level. Charlie filters the entire chain.
	const auto src = source->GetExtent();
	const auto dst = specular->GetExtent();
	commands->ImageMemoryBarrier(command, source, EImageLayout::TransferSrcOptimal);
	commands->ImageMemoryBarrier(command, specular, EImageLayout::TransferDstOptimal);
	if (!commands->BlitImage(command, source, specular, glm::ivec4(0, 0, src), glm::ivec4(0, 0, dst)))
	{
		return false;
	}
	commands->ImageMemoryBarrier(command, source, EImageLayout::ShaderReadOnlyOptimal);

	const auto filter = [&](const RHICubemapPtr& target, const RHIShaderPtr& shader, uint32_t first)
	{
		const uint32_t size = target->GetExtent().x;
		const uint32_t levels = target->GetMipLevels();
		commands->ImageMemoryBarrier(command, target, EImageLayout::ComputeWrite);
		for (uint32_t level = first; level < levels; ++level)
		{
			// Bind only the mip written by this dispatch. No descriptor array or shader index is needed.
			auto bindings = driver->CreateShaderBindings();
			if (!bindings || !driver->AddSamplerToShaderBindings(bindings, "rawEnvMap"_h, source, 0u) ||
				!driver->AddStorageImageToShaderBindings(bindings, "envMap"_h, target->GetMipLevel(level), 1u))
			{
				return false;
			}
			bindings->RecalculateCompatibility();
			const float roughness = levels > 1u ? float(level) / float(levels - 1u) : 0.0f;
			const uint32_t groups = EnvironmentGroupCount(size >> level);
			const uint32_t before = command->GetNumRecordedCommands();
			commands->Dispatch(command, shader, groups, groups, 6u, { bindings }, &roughness, sizeof(roughness));
			if (command->GetNumRecordedCommands() == before)
			{
				return false;
			}
		}
		commands->ImageMemoryBarrier(command, target, EImageLayout::ShaderReadOnlyOptimal);
		return true;
	};

	commands->BeginDebugRegion(command, "Compute pre-filtered specular environment map"_h, DebugContext::Color_CmdCompute);
	const bool specularReady = filter(specular, m_specular->GetComputeShaderRHI(), 1u);
	commands->EndDebugRegion(command);
	if (!specularReady || !sheen)
	{
		return specularReady;
	}
	commands->BeginDebugRegion(command, "Compute Charlie pre-filtered sheen environment map"_h, DebugContext::Color_CmdCompute);
	const bool sheenReady = filter(sheen, m_sheen->GetComputeShaderRHI(), 0u);
	commands->EndDebugRegion(command);
	return sheenReady;
}
