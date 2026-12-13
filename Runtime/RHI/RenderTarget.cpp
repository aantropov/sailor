#include "RenderTarget.h"
#include "Texture.h"
#include "Types.h"

using namespace Sailor;
using namespace Sailor::RHI;

RHITexturePtr RHIRenderTarget::GetMipLayer(uint32_t layer) const
{
	check(layer < m_mipLayers.Num());
	return m_mipLayers[layer];
}