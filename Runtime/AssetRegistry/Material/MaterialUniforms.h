#pragma once

#include "RHI/Material.h"
#include "RHI/Shader.h"
#include "RHI/Renderer.h"
#include <cstring>

namespace Sailor
{
	class Material;

	// One zero-initialized block per reflected binding, shared by cooked and live materials.
	class MaterialUniforms
	{
	public:
		explicit MaterialUniforms(RHI::RHIShaderBindingSetPtr bindings) : m_bindings(std::move(bindings)) {}

		template<typename T>
		void Set(StringHash parameter, const T& value)
		{
			StringHash binding, variable;
			RHI::RHIShaderBindingSet::ParseParameter(parameter, binding, variable);
			Write(binding, variable, value);
		}

		void Set(const Material& material);

		void SetSampler(StringHash name, uint32_t slot)
		{
			Write("material"_h, name, slot);
		}

		void Upload(RHI::RHICommandListPtr commands = {})
		{
			for (const auto& data : m_blocks)
			{
				RHI::Renderer::GetDriverCommands()->UpdateShaderBinding(commands,
					m_bindings->GetOrAddShaderBinding(data.m_first), data.m_second->GetData(), data.m_second->Num());
			}
		}

	private:
		template<typename T>
		void Write(StringHash name, StringHash variable, const T& value)
		{
			if (!m_bindings->HasParameter(name, variable))
			{
				return;
			}

			auto& binding = m_bindings->GetOrAddShaderBinding(name);
			RHI::ShaderLayoutBindingMember member;
			if (!binding->FindVariableInUniformBuffer(variable, member))
			{
				return;
			}

			const auto& layout = binding->GetLayout();
			const size_t size = (std::max)(layout.m_size, layout.m_paddedSize);
			if (sizeof(T) > member.m_size || member.m_absoluteOffset > size || sizeof(T) > size - member.m_absoluteOffset)
			{
				ensure(false, "Cannot pack material parameter %s.%s", name.ToString().c_str(), variable.ToString().c_str());
				return;
			}

			auto& block = m_blocks[name];
			if (block.IsEmpty())
			{
				block.Resize(size);
			}
			auto* bytes = block.GetData() + member.m_absoluteOffset;
			if constexpr (std::is_same_v<T, float>)
			{
				if (member.m_type == RHI::EShaderBindingMemberType::Int)
				{
					const auto integer = static_cast<int32_t>(value);
					std::memcpy(bytes, &integer, sizeof(integer));
					return;
				}
			}
			std::memcpy(bytes, &value, sizeof(T));
		}

		RHI::RHIShaderBindingSetPtr m_bindings;
		TMap<StringHash, TVector<uint8_t>> m_blocks;
	};
}
