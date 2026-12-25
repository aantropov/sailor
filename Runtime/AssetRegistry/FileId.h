#pragma once
#include <string>
#include <string_view>
#include "Core/JsonSerializable.h"
#include "Core/YamlSerializable.h"
#include "Sailor.h"
#include "Containers/Hash.h"
#include <array>
#include <variant>

using namespace nlohmann;
namespace Sailor { class FileId; }

#if defined(_MSC_VER)
# pragma warning(push)
# pragma warning(disable: 4251)
#endif

namespace Sailor
{
	class SAILOR_SHARED_API FileId final : public IYamlSerializable
	{
	public:

		static const FileId Invalid;

		static FileId CreateNewFileId();
		static FileId FromReference(const YAML::Node& reference);
		std::string ToString() const;

		FileId() = default;
		explicit FileId(std::string_view value);
		FileId(const FileId& inFileId) = default;
		FileId(FileId&& inFileId) noexcept = default;

		FileId& operator=(const FileId& inFileId) = default;
		FileId& operator=(FileId&& inFileId) noexcept = default;

		bool operator==(const FileId& rhs) const;
		bool operator!=(const FileId& rhs) const { return !(rhs == *this); }

		explicit operator bool() const { return m_hash != 0 && m_hash != HashString("") && m_hash != HashString("NullFileId"); }

		~FileId() = default;

		virtual YAML::Node Serialize() const override;
		virtual void Deserialize(const YAML::Node& inData) override;

		size_t GetHash() const { return m_hash; }

	private:

		void Assign(std::string_view value);

		using Guid = std::array<uint8_t, 16>;
		void AssignGuid(const Guid& guid);
		std::variant<Guid, std::string> m_value{ "NullFileId" };
		uint64_t m_hash = HashString("NullFileId");
	};
}

#if defined(_MSC_VER)
# pragma warning(pop)
#endif
