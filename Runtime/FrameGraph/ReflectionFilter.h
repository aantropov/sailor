#pragma once

#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "RHI/Types.h"

namespace Sailor::Framegraph
{
	struct ReflectionFilter
	{
		bool Prepare(bool bImmediate = false, bool includeSheen = true);
		bool Record(const RHI::RHICommandListPtr& command, const RHI::RHICubemapPtr& source,
			const RHI::RHICubemapPtr& specular, const RHI::RHICubemapPtr& sheen) const;

		ShaderSetPtr m_specular;
		ShaderSetPtr m_sheen;
	};
}
