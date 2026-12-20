#include "ShaderCompiler.h"

using namespace Sailor;

bool ShaderSet::IsReady() const
{
	return m_ready.load(std::memory_order_acquire);
}

void ShaderAsset::Deserialize(const YAML::Node& inData)
{
	DESERIALIZE_PROPERTY(inData, m_glslVertex);
	DESERIALIZE_PROPERTY(inData, m_glslFragment);
	DESERIALIZE_PROPERTY(inData, m_glslCompute);
	DESERIALIZE_PROPERTY(inData, m_glslCommon);
	DESERIALIZE_PROPERTY(inData, m_defines);
	DESERIALIZE_PROPERTY(inData, m_includes);
	DESERIALIZE_PROPERTY(inData, m_colorAttachments);
	DESERIALIZE_PROPERTY(inData, m_depthStencilAttachment);
	DESERIALIZE_PROPERTY(inData, m_defaultUniformsVec4);
	DESERIALIZE_PROPERTY(inData, m_defaultUniformsFloat);
}
