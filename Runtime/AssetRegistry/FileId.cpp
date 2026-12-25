#include "AssetRegistry/FileId.h"

#if defined(_WIN32)
#include <algorithm>
#include <combaseapi.h>
#else
#include <uuid/uuid.h>
#endif

#include "Core/IdHex.h"

using namespace Sailor;
using namespace nlohmann;

const FileId FileId::Invalid = FileId();

namespace
{
	bool ParseGuid(std::string_view value, std::array<uint8_t, 16>& bytes)
	{
		if (value.size() == 38 && value.front() == '{' && value.back() == '}')
		{
			value = value.substr(1, 36);
		}
		if (value.size() != 36)
		{
			return false;
		}

		size_t offset = 0;
		for (size_t i = 0; i < bytes.size(); ++i)
		{
			if (i == 4 || i == 6 || i == 8 || i == 10)
			{
				if (value[offset++] != '-')
				{
					return false;
				}
			}
			const int high = IdHex::Decode(value[offset++]);
			const int low = IdHex::Decode(value[offset++]);
			if (high < 0 || low < 0)
			{
				return false;
			}
			bytes[i] = static_cast<uint8_t>((high << 4) | low);
		}
		return true;
	}

	std::array<char, 36> FormatGuid(const std::array<uint8_t, 16>& bytes)
	{
		std::array<char, 36> text;
		size_t offset = 0;
		for (size_t i = 0; i < bytes.size(); ++i)
		{
			if (i == 4 || i == 6 || i == 8 || i == 10)
			{
				text[offset++] = '-';
			}
			text[offset++] = IdHex::Digits[bytes[i] >> 4];
			text[offset++] = IdHex::Digits[bytes[i] & 15];
		}
		return text;
	}
}

FileId::FileId(std::string_view value)
{
	Assign(value);
}

FileId FileId::FromReference(const YAML::Node& reference)
{
	if (!reference || reference.IsNull())
	{
		return {};
	}
	if (reference.IsMap())
	{
		return reference["fileId"].as<FileId>(Invalid);
	}
	// A scalar asset reference must be a GUID. Never resolve arbitrary text
	// (in particular malformed object references) through the asset registry.
	if (reference.IsScalar() && (reference.Scalar().empty() || reference.Scalar() == "NullFileId"))
	{
		return {};
	}
	Guid guid;
	if (!reference.IsScalar() || !ParseGuid(reference.Scalar(), guid))
	{
		throw YAML::BadConversion(reference.Mark());
	}
	FileId id;
	id.AssignGuid(guid);
	return id;
}

YAML::Node FileId::Serialize() const
{
	YAML::Node outData;
	outData = ToString();
	return outData;
}

void FileId::Deserialize(const YAML::Node& inData)
{
	if (inData.IsMap() && inData["fileId"].IsScalar())
	{
		Assign(inData["fileId"].Scalar());
		return;
	}
	if (!inData.IsScalar())
	{
		*this = FileId{};
		return;
	}
	Assign(inData.Scalar());
}

void FileId::Assign(std::string_view value)
{
	Guid guid;
	if (ParseGuid(value, guid))
	{
		AssignGuid(guid);
	}
	else
	{
		m_value = std::string(value);
		m_hash = HashString(value);
	}
}

void FileId::AssignGuid(const Guid& guid)
{
	m_value = guid;
	const auto text = FormatGuid(guid);
	m_hash = HashString({ text.data(), text.size() });
}

std::string FileId::ToString() const
{
	if (const auto* guid = std::get_if<Guid>(&m_value))
	{
		const auto text = FormatGuid(*guid);
		return std::string(text.data(), text.size());
	}
	return std::get<std::string>(m_value);
}

bool FileId::operator==(const FileId& rhs) const
{
	return m_hash == rhs.m_hash && m_value == rhs.m_value;
}

FileId FileId::CreateNewFileId()
{
	Guid bytes{};
#if defined(_WIN32)
	GUID guid{};
	if (FAILED(CoCreateGuid(&guid)))
	{
		return Invalid;
	}
	// Windows stores the first three fields in native byte order.
	bytes = { uint8_t(guid.Data1 >> 24), uint8_t(guid.Data1 >> 16), uint8_t(guid.Data1 >> 8), uint8_t(guid.Data1),
		uint8_t(guid.Data2 >> 8), uint8_t(guid.Data2), uint8_t(guid.Data3 >> 8), uint8_t(guid.Data3) };
	std::copy_n(guid.Data4, 8, bytes.begin() + 8);
#else
	uuid_generate(bytes.data());
#endif
	FileId id;
	id.AssignGuid(bytes);
	return id;
}
