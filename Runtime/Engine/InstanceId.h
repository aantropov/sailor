#pragma once
#include <initializer_list>
#include <string>
#include <string_view>
#include "Core/YamlSerializable.h"
#include "Containers/Hash.h"
#include <array>
#include <variant>
#include "Sailor.h"

namespace Sailor { class InstanceId; }

#if defined(_MSC_VER)
# pragma warning(push)
# pragma warning(disable: 4251)
#endif

namespace Sailor
{
	class SAILOR_SHARED_API InstanceId final : public IYamlSerializable
	{
	public:

		static const InstanceId Invalid;

		static InstanceId GenerateNewInstanceId();
		static InstanceId GenerateNewComponentId(const InstanceId& parentGameObjectId);
		static InstanceId GenerateDeterministic(
			std::initializer_list<std::string_view> values,
			uint32_t variant = 0);
		static InstanceId FromHash(uint64_t hash, uint16_t suffix);

		std::string ToString() const;

		InstanceId() = default;
		explicit InstanceId(std::string_view value);
		InstanceId(const InstanceId& inInstanceId) = default;
		InstanceId(InstanceId&& inInstanceId) = default;
		InstanceId(const InstanceId& inComponentId, const InstanceId& inGameObjectId);

		InstanceId& operator=(const InstanceId& inInstanceId) = default;
		InstanceId& operator=(InstanceId&& inInstanceId) = default;

		bool operator==(const InstanceId& rhs) const;
		bool operator!=(const InstanceId& rhs) const { return !(rhs == *this); }

		explicit operator bool() const { return m_hash != 0 && m_hash != HashString("") && m_hash != HashString("NullInstanceId"); }

		~InstanceId() = default;

		virtual YAML::Node Serialize() const override;
		virtual void Deserialize(const YAML::Node& inData) override;

		size_t GetHash() const { return m_hash; }

		bool IsGameObjectId() const;
		InstanceId GameObjectId() const;
		InstanceId ComponentId() const;

	private:

		void Assign(std::string_view value);

		struct Parts
		{
			std::array<uint8_t, 16> component{};
			std::array<uint8_t, 10> object{};
			uint8_t componentLength = 0;
			uint8_t objectLength = 0;
			bool operator==(const Parts&) const = default;
		};

		explicit InstanceId(const Parts& parts);
		std::variant<Parts, std::string> m_value{ "NullInstanceId" };
		uint64_t m_hash = HashString("NullInstanceId");
	};
}

#if defined(_MSC_VER)
# pragma warning(pop)
#endif

namespace std
{
	template<>
	struct hash<Sailor::InstanceId>
	{
		SAILOR_API std::size_t operator()(const Sailor::InstanceId& p) const
		{
			return p.GetHash();
		}
	};
}
