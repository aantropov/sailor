#include "Engine/InstanceId.h"
#include "Core/IdHex.h"
#include <algorithm>
#include <array>
#include <cctype>

#ifdef _WIN32
#include <combaseapi.h>
#endif
#include <random>
#include <string_view>

using namespace Sailor;

namespace
{
	constexpr size_t LegacyGameObjectIdLength = 16;
	constexpr size_t CanonicalGameObjectIdLength = 20;
	constexpr size_t LegacyComponentIdLength = 16;
	constexpr size_t CanonicalComponentIdLength = 32;

	std::mt19937_64& GetInstanceIdGenerator()
	{
		// Seeding a fresh generator with one random_device result caps the ID entropy
		// at the width of that result, even when the formatted ID is longer.
		thread_local std::mt19937_64 generator = []
		{
			std::random_device randomDevice;
			std::array<std::random_device::result_type, 8> entropy;
			for (auto& word : entropy)
			{
				word = randomDevice();
			}
			std::seed_seq seed(entropy.begin(), entropy.end());
			return std::mt19937_64(seed);
		}();
		return generator;
	}

	bool IsHexString(std::string_view id)
	{
		return std::all_of(id.begin(), id.end(), [](unsigned char character)
			{
				return std::isxdigit(character) != 0;
			});
	}

	bool IsHexGameObjectId(std::string_view id)
	{
		return id.length() >= LegacyGameObjectIdLength &&
			id.length() <= CanonicalGameObjectIdLength &&
			IsHexString(id);
	}

	bool IsHexComponentId(std::string_view id)
	{
		return (id.length() == LegacyComponentIdLength || id.length() == CanonicalComponentIdLength) &&
			IsHexString(id);
	}

	bool SplitComponentInstanceId(
		std::string_view instanceId,
		std::string_view& outComponentId,
		std::string_view& outGameObjectId)
	{
		const size_t separator = instanceId.find('_');
		if (separator == std::string_view::npos ||
			instanceId.find('_', separator + 1) != std::string_view::npos)
		{
			return false;
		}

		outComponentId = instanceId.substr(0, separator);
		outGameObjectId = instanceId.substr(separator + 1);
		return IsHexComponentId(outComponentId) && IsHexGameObjectId(outGameObjectId);
	}

	// Canonical IDs use uppercase hex. Preserve other spellings as owned text.
	template<size_t N>
	bool Pack(std::string_view text, std::array<uint8_t, N>& bytes)
	{
		if (text.size() > N * 2)
		{
			return false;
		}
		for (size_t i = 0; i < text.size(); ++i)
		{
			const int digit = IdHex::Decode(text[i]);
			if (digit < 0 || text[i] != IdHex::Digits[digit])
			{
				return false;
			}
			bytes[i / 2] |= static_cast<uint8_t>(digit << (i % 2 ? 0 : 4));
		}
		return true;
	}

	void WriteNumber(uint8_t* bytes, uint64_t value)
	{
		for (size_t i = 0; i < 8; ++i)
		{
			bytes[i] = static_cast<uint8_t>(value >> (56 - i * 8));
		}
	}

	using IdBuffer = std::array<char, CanonicalComponentIdLength + 1 + CanonicalGameObjectIdLength>;

	std::string_view Format(const auto& parts, IdBuffer& buffer)
	{
		size_t offset = 0;
		auto append = [&](const auto& bytes, uint8_t length)
		{
			for (size_t i = 0; i < length; ++i)
			{
				buffer[offset++] = IdHex::Digits[(bytes[i / 2] >> (i % 2 ? 0 : 4)) & 15];
			}
		};
		append(parts.component, parts.componentLength);
		if (parts.componentLength && parts.objectLength)
		{
			buffer[offset++] = '_';
		}
		append(parts.object, parts.objectLength);
		return { buffer.data(), offset };
	}
}

const InstanceId InstanceId::Invalid = InstanceId();

InstanceId::InstanceId(std::string_view value)
{
	Assign(value);
}

YAML::Node InstanceId::Serialize() const
{
	YAML::Node outData;
	outData = ToString();
	return outData;
}

InstanceId::InstanceId(const InstanceId& inComponentId, const InstanceId& inGameObjectId)
{
	if (!inGameObjectId)
	{
		*this = inComponentId;
		return;
	}

	const auto* prefix = std::get_if<Parts>(&inComponentId.m_value);
	const auto* owner = std::get_if<Parts>(&inGameObjectId.m_value);
	if (owner && !owner->componentLength && prefix &&
		((!prefix->componentLength && prefix->objectLength == LegacyComponentIdLength) ||
		(!prefix->objectLength && prefix->componentLength == CanonicalComponentIdLength)))
	{
		Parts parts = *owner;
		if (prefix->objectLength)
		{
			std::copy_n(prefix->object.begin(), 8, parts.component.begin());
			parts.componentLength = LegacyComponentIdLength;
		}
		else
		{
			parts.component = prefix->component;
			parts.componentLength = CanonicalComponentIdLength;
		}
		*this = InstanceId(parts);
		return;
	}
	Assign(inComponentId.ToString() + "_" + inGameObjectId.ToString());
}

void InstanceId::Deserialize(const YAML::Node& inData)
{
	if (!inData.IsScalar())
	{
		*this = InstanceId{};
		return;
	}
	Assign(inData.Scalar());
}

InstanceId::InstanceId(const Parts& parts) : m_value(parts)
{
	IdBuffer buffer;
	m_hash = HashString(Format(parts, buffer));
}

std::string InstanceId::ToString() const
{
	if (const auto* parts = std::get_if<Parts>(&m_value))
	{
		IdBuffer buffer;
		return std::string(Format(*parts, buffer));
	}
	return std::get<std::string>(m_value);
}

bool InstanceId::operator==(const InstanceId& rhs) const
{
	return m_hash == rhs.m_hash && m_value == rhs.m_value;
}

InstanceId InstanceId::GenerateNewInstanceId()
{
	auto& generator = GetInstanceIdGenerator();
	const uint64_t randomNumber = generator();
	const uint16_t randomSuffix = static_cast<uint16_t>(generator());
	return FromHash(randomNumber, randomSuffix);
}

InstanceId InstanceId::GenerateDeterministic(
	std::initializer_list<std::string_view> values,
	uint32_t variant)
{
	uint64_t hash = Fnv1aOffsetBasis;
	for (const std::string_view value : values)
	{
		HashString(hash, value);
		HashString(hash, "|");
	}
	HashString(hash, std::to_string(variant));

	uint64_t suffix = hash;
	HashString(suffix, "|suffix");
	return FromHash(hash, static_cast<uint16_t>(suffix));
}

InstanceId InstanceId::FromHash(uint64_t hash, uint16_t suffix)
{
	Parts parts;
	parts.objectLength = CanonicalGameObjectIdLength;
	WriteNumber(parts.object.data(), hash);
	parts.object[8] = static_cast<uint8_t>(suffix >> 8);
	parts.object[9] = static_cast<uint8_t>(suffix);
	return InstanceId(parts);
}

InstanceId InstanceId::GenerateNewComponentId(const InstanceId& gameObjectId)
{
	Parts prefix;
	prefix.objectLength = LegacyComponentIdLength;
#ifdef _WIN32
	GUID guid{};
	if (FAILED(CoCreateGuid(&guid)))
	{
		return Invalid;
	}
	WriteNumber(prefix.object.data(), (uint64_t(guid.Data1) << 32) | (uint64_t(guid.Data2) << 16) | guid.Data3);
#else
	WriteNumber(prefix.object.data(), GetInstanceIdGenerator()());
#endif
	return InstanceId(InstanceId(prefix), gameObjectId);
}

bool InstanceId::IsGameObjectId() const
{
	if (const auto* parts = std::get_if<Parts>(&m_value))
	{
		return !parts->componentLength && parts->objectLength;
	}
	return IsHexGameObjectId(std::get<std::string>(m_value));
}

InstanceId InstanceId::GameObjectId() const
{
	if (IsGameObjectId())
	{
		return *this;
	}
	if (const auto* parts = std::get_if<Parts>(&m_value))
	{
		if (parts->objectLength)
		{
			Parts owner;
			owner.object = parts->object;
			owner.objectLength = parts->objectLength;
			return InstanceId(owner);
		}
		return Invalid;
	}
	std::string_view component, object;
	return SplitComponentInstanceId(std::get<std::string>(m_value), component, object) ? InstanceId(object) : Invalid;
}

InstanceId InstanceId::ComponentId() const
{
	if (const auto* parts = std::get_if<Parts>(&m_value))
	{
		if (!parts->componentLength || !parts->objectLength)
		{
			return Invalid;
		}
		Parts prefix;
		if (parts->componentLength == LegacyComponentIdLength)
		{
			// A standalone 16-digit prefix is also a valid legacy object ID.
			std::copy_n(parts->component.begin(), 8, prefix.object.begin());
			prefix.objectLength = LegacyComponentIdLength;
		}
		else
		{
			prefix.component = parts->component;
			prefix.componentLength = CanonicalComponentIdLength;
		}
		return InstanceId(prefix);
	}
	std::string_view component, object;
	return SplitComponentInstanceId(std::get<std::string>(m_value), component, object) ? InstanceId(component) : Invalid;
}

void InstanceId::Assign(std::string_view value)
{
	Parts parts;
	std::string_view component, object;
	if (IsHexGameObjectId(value))
	{
		object = value;
	}
	else if (value.size() == CanonicalComponentIdLength && IsHexComponentId(value))
	{
		component = value;
	}
	else if (!SplitComponentInstanceId(value, component, object))
	{
		component = object = {};
	}

	if ((!component.empty() || !object.empty()) &&
		Pack(component, parts.component) && Pack(object, parts.object))
	{
		parts.componentLength = static_cast<uint8_t>(component.size());
		parts.objectLength = static_cast<uint8_t>(object.size());
		m_value = parts;
	}
	else
	{
		m_value = std::string(value);
	}
	m_hash = HashString(value);
}
