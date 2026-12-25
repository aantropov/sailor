#include "Engine/InstanceId.h"
#include "AssetRegistry/FileId.h"
#include "Core/StringHash.h"
#include "Core/Reflection.h"
#include "Core/YamlUtils.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

using namespace Sailor;

namespace Sailor
{
	struct ComponentIdentityReflectionFixture
	{
		InstanceId m_instanceId;
	};
}

REFL_AUTO(
	type(Sailor::ComponentIdentityReflectionFixture),
	field(m_instanceId)
)

namespace
{
	void Require(bool condition, std::string_view message)
	{
		if (!condition)
		{
			throw std::runtime_error(std::string(message));
		}
	}

	InstanceId Parse(const std::string& value)
	{
		InstanceId result;
		result.Deserialize(YAML::Node(value));
		return result;
	}

	bool IsHexString(const std::string& value)
	{
		return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char character)
			{
				return std::isxdigit(character) != 0;
			});
	}

	ReflectedData MakeComponentReflection(const YAML::Node& properties)
	{
		return Reflection::CreateReflectedData(
			TypeInfo::Get<ComponentIdentityReflectionFixture>(),
			properties);
	}

	void TestIdentifiersRetainTextAndHashesWithoutInterning()
	{
		const auto baseline = StringHash::GetTableSizeForTests();
		for (size_t i = 0; i < 100000; ++i)
		{
			const FileId id = FileId::CreateNewFileId();
			Require(id && FileId(id.ToString()) == id, "generated GUIDs must round trip");
		}

		const std::string canonical = "01234567-89AB-CDEF-0123-456789ABCDEF";
		const FileId guid = FileId::FromReference(YAML::Node("{01234567-89ab-cdef-0123-456789abcdef}"));
		Require(guid == FileId(canonical) && guid.Serialize().Scalar() == canonical &&
			guid.GetHash() == size_t(HashString(canonical)), "GUID spelling and hashes must remain canonical");
		Require(!FileId{} && FileId{}.ToString() == "NullFileId" && !FileId(""), "invalid file IDs must remain stable");
		Require(!InstanceId{} && InstanceId{}.ToString() == "NullInstanceId" && !InstanceId(""),
			"invalid instance IDs must remain stable");

		const std::string custom = "legacy-identifier-longer-than-the-small-string-buffer";
		FileId file;
		file.Deserialize(YAML::Node(custom));
		Require(file.ToString() == custom && file.GetHash() == size_t(HashString(custom)), "legacy file ID ownership");
		Require(Parse(custom).ToString() == custom, "legacy instance ID ownership");

		for (const std::string owner : { "0123456789ABCDEFF", "0123456789abCDEFFFFF" })
		{
			for (const std::string prefix : { "0123456789ABCDEF", "FFF4417DA65649588B6B279D47D0EC3E" })
			{
				const std::string text = prefix + "_" + owner;
				const auto id = Parse(text);
				Require(id == InstanceId(InstanceId(prefix), InstanceId(owner)) &&
					id.GameObjectId().ToString() == owner && id.ComponentId().ToString() == prefix &&
					id.Serialize().Scalar() == text && id.GetHash() == size_t(HashString(text)),
					"composite IDs must retain spelling, ownership and hashes");
			}
		}
		Require(StringHash::GetTableSizeForTests() == baseline, "creating and parsing IDs must not intern strings");
	}

	void TestGeneratedGameObjectIdsUseCanonicalFormat()
	{
		for (uint32_t i = 0; i < 256; ++i)
		{
			const InstanceId id = InstanceId::GenerateNewInstanceId();
			Require(id.ToString().length() == 20, "generated game-object IDs must contain exactly 20 hex characters");
			Require(IsHexString(id.ToString()), "generated game-object IDs must contain only hex characters");
			Require(id.IsGameObjectId(), "generated game-object IDs must be recognized as game-object IDs");
			Require(id.GameObjectId() == id, "a generated direct ID must resolve to itself");
		}
	}

	void TestDeterministicIdsAreStableAndCanonical()
	{
		const InstanceId first = InstanceId::GenerateDeterministic(
			{ "prefab", "seed", "source-instance" },
			3);
		const InstanceId repeated = InstanceId::GenerateDeterministic(
			{ "prefab", "seed", "source-instance" },
			3);
		const InstanceId nextVariant = InstanceId::GenerateDeterministic(
			{ "prefab", "seed", "source-instance" },
			4);
		const InstanceId reordered = InstanceId::GenerateDeterministic(
			{ "seed", "prefab", "source-instance" },
			3);

		Require(first == repeated,
			"deterministic IDs must be repeatable for identical values and variants");
		Require(first.ToString() == "CFF187DA35C867E2C68F",
			"deterministic IDs must preserve the established linked-instance hash");
		Require(first != nextVariant,
			"deterministic ID variants must produce distinct collision candidates");
		Require(first != reordered,
			"deterministic ID hashing must preserve value order");
		Require(first.ToString().length() == 20 && IsHexString(first.ToString()),
			"deterministic IDs must use the canonical game-object ID format");
		Require(first.IsGameObjectId(),
			"deterministic IDs must be recognized as game-object IDs");
	}

	void TestLegacyDirectGameObjectIdsRemainReadable()
	{
		const std::string legacyIds[] = {
			"0123456789ABCDEF",
			"0123456789ABCDEFF",
			"0123456789ABCDEFFF",
			"0123456789ABCDEFFFF",
			"0123456789ABCDEFFFFF"
		};

		for (const std::string& value : legacyIds)
		{
			const InstanceId id = Parse(value);
			Require(id.IsGameObjectId(), "legacy 16-20 character game-object IDs must remain valid");
			Require(id.GameObjectId() == id, "legacy direct IDs must resolve to themselves");
		}
	}

	void TestMalformedDirectGameObjectIdsAreRejected()
	{
		const std::string malformedIds[] = {
			"0123456789ABCDE",
			"0123456789ABCDEFFFFF0",
			"0123456789ABCDEG",
			"0123456789ABCDEF_0123456789ABCDEF"
		};

		for (const std::string& value : malformedIds)
		{
			const InstanceId id = Parse(value);
			Require(!id.IsGameObjectId(), "malformed direct IDs must not be classified as game-object IDs");
		}
	}

	void TestComponentIdsResolveLegacyAndCanonicalParents()
	{
		const InstanceId legacyParent = Parse("0123456789ABCDEF");
		const InstanceId canonicalParent = Parse("0123456789ABCDEFFFFF");
		const InstanceId componentParts[] = {
			Parse("FEDCBA9876543210"),
			Parse("FFF4417DA65649588B6B279D47D0EC3E")
		};

		for (const InstanceId& componentPart : componentParts)
		{
			for (const InstanceId& parent : { legacyParent, canonicalParent })
			{
				const InstanceId component(componentPart, parent);
				Require(!component.IsGameObjectId(), "a component ID must not be classified as a direct game-object ID");
				Require(component.ComponentId() == componentPart, "component IDs must preserve legacy 16- or 32-character prefixes");
				Require(component.ComponentId().IsGameObjectId() == componentPart.IsGameObjectId(),
					"extracted component prefixes must preserve their standalone classification");
				Require(component.GameObjectId() == parent, "component IDs must resolve their legacy or canonical parent suffix");
			}
		}

		const InstanceId malformedSuffix = Parse("FEDCBA9876543210_not-a-game-object");
		Require(malformedSuffix.GameObjectId() == InstanceId::Invalid, "malformed component parent suffixes must be rejected");
	}

	void TestMalformedComponentIdsAreRejected()
	{
		const std::string malformedIds[] = {
			"FEDCBA987654321_0123456789ABCDEF",
			"FEDCBA98765432100_0123456789ABCDEF",
			"FEDCBA987654321G_0123456789ABCDEF",
			"FFF4417DA65649588B6B279D47D0EC3_0123456789ABCDEF",
			"0FFF4417DA65649588B6B279D47D0EC3E_0123456789ABCDEF",
			"FFF4417DA65649588B6B279D47D0EC3G_0123456789ABCDEF",
			"FEDCBA9876543210_0123456789ABCDE",
			"FEDCBA9876543210_0123456789ABCDEG",
			"FEDCBA9876543210_0123456789ABCDEF_extra"
		};

		for (const std::string& value : malformedIds)
		{
			const InstanceId id = Parse(value);
			Require(id.ComponentId() == InstanceId::Invalid,
				"malformed component prefixes and separators must be rejected");
			Require(id.GameObjectId() == InstanceId::Invalid,
				"a malformed component ID must not expose an otherwise valid parent suffix");
		}
	}

	void TestReflectedDataEqualityUsesSemanticYamlValues()
	{
		const std::string componentId =
			"FFF4417DA65649588B6B279D47D0EC3E_0123456789ABCDEFFFFF";
		const YAML::Node lhsProperties = YAML::Load(
			"{ instanceId: " + componentId +
			", settings: { enabled: true, values: [1, 2, 3] } }");
		YAML::Node equivalentProperties;
		equivalentProperties["settings"]["values"].push_back(1);
		equivalentProperties["settings"]["values"].push_back(2);
		equivalentProperties["settings"]["values"].push_back(3);
		equivalentProperties["settings"]["enabled"] = true;
		equivalentProperties["instanceId"] = componentId;
		const YAML::Node changedProperties = YAML::Load(
			"{ instanceId: " + componentId +
			", settings: { enabled: false, values: [1, 2, 3] } }");

		const ReflectedData lhs = MakeComponentReflection(lhsProperties);
		const ReflectedData equivalent =
			MakeComponentReflection(equivalentProperties);
		const ReflectedData changed =
			MakeComponentReflection(changedProperties);

		Require(lhs == equivalent,
			"reflected equality must compare YAML values instead of node identity");
		Require(!(lhs == changed),
			"reflected equality must reject changed YAML values");
		Require(lhs.DiffTo(equivalent).GetProperties().Num() == 0,
			"reflected diff must omit independently allocated equal YAML values");
		const ReflectedData changedDiff = lhs.DiffTo(changed);
		Require(changedDiff.GetProperties().Num() == 1 &&
				changedDiff.GetProperties().ContainsKey("settings"),
			"reflected diff must retain only structurally changed YAML values");
		Require(Utils::AreYamlNodesEqual(
				changedDiff.GetProperties()["settings"],
				lhs.GetProperties()["settings"]),
			"reflected diff must retain the changed property's YAML value");
	}

	void TestReflectedComponentIdentityUsesStrictSharedValidation()
	{
		const std::string validIdentity =
			"FFF4417DA65649588B6B279D47D0EC3E_0123456789ABCDEFFFFF";
		YAML::Node validProperties(YAML::NodeType::Map);
		validProperties["instanceId"] = validIdentity;

		InstanceId parsedIdentity = Parse("1111111111111111_10010010010010010000");
		std::string diagnostic = "stale diagnostic";
		Require(Utils::TryGetComponentInstanceId(
				MakeComponentReflection(validProperties),
				parsedIdentity,
				diagnostic),
			"a reflected component with valid component and owner IDs must be accepted");
		Require(parsedIdentity == Parse(validIdentity),
			"shared component identity parsing must preserve the complete instanceId");
		Require(diagnostic.empty(),
			"a successful component identity parse must clear stale diagnostics");

		const std::string malformedIdentities[] = {
			"0123456789ABCDEFFFFF",
			"FFF4417DA65649588B6B279D47D0EC3E_invalid-owner",
			"invalid-component_0123456789ABCDEFFFFF"
		};
		for (const std::string& malformedIdentity : malformedIdentities)
		{
			YAML::Node malformedProperties(YAML::NodeType::Map);
			malformedProperties["instanceId"] = malformedIdentity;
			parsedIdentity = Parse(validIdentity);
			diagnostic.clear();
			Require(!Utils::TryGetComponentInstanceId(
					MakeComponentReflection(malformedProperties),
					parsedIdentity,
					diagnostic),
				"a component identity must be rejected when either embedded ID is invalid");
			Require(parsedIdentity == InstanceId::Invalid,
				"a rejected reflected identity must not leak a partially valid InstanceId");
			Require(diagnostic.find("component and game-object IDs") != std::string::npos,
				"malformed embedded IDs must produce the shared structural diagnostic");
		}

		YAML::Node missingProperties(YAML::NodeType::Map);
		parsedIdentity = Parse(validIdentity);
		Require(!Utils::TryGetComponentInstanceId(
				MakeComponentReflection(missingProperties),
				parsedIdentity,
				diagnostic),
			"a reflected component without instanceId must be rejected");
		Require(diagnostic == "the reflected component has no instanceId",
			"a missing component identity must produce the shared diagnostic");
		Require(parsedIdentity == InstanceId::Invalid,
			"a missing reflected identity must clear the output InstanceId");

		YAML::Node invalidYamlProperties(YAML::NodeType::Map);
		invalidYamlProperties["instanceId"]["nested"] = true;
		parsedIdentity = Parse(validIdentity);
		Require(!Utils::TryGetComponentInstanceId(
				MakeComponentReflection(invalidYamlProperties),
				parsedIdentity,
				diagnostic),
			"a non-scalar component instanceId must be rejected through the YAML exception boundary");
		Require(diagnostic.find("the reflected component has an invalid instanceId") == 0,
			"a YAML conversion failure must produce the shared invalid-identity diagnostic");
		Require(parsedIdentity == InstanceId::Invalid,
			"a failed YAML conversion must clear the output InstanceId");

		ReflectedData invalidReflection;
		parsedIdentity = Parse(validIdentity);
		Require(!Utils::TryGetComponentInstanceId(
				invalidReflection,
				parsedIdentity,
				diagnostic),
			"an invalid reflected component must be rejected");
		Require(diagnostic == "the reflected component is invalid",
			"an invalid reflection must produce the shared diagnostic");
		Require(parsedIdentity == InstanceId::Invalid,
			"an invalid reflection must clear the output InstanceId");
	}
}

int main()
{
	const std::pair<const char*, std::function<void()>> tests[] = {
		{ "IdentifiersRetainTextAndHashesWithoutInterning", TestIdentifiersRetainTextAndHashesWithoutInterning },
		{ "GeneratedGameObjectIdsUseCanonicalFormat", TestGeneratedGameObjectIdsUseCanonicalFormat },
		{ "DeterministicIdsAreStableAndCanonical", TestDeterministicIdsAreStableAndCanonical },
		{ "LegacyDirectGameObjectIdsRemainReadable", TestLegacyDirectGameObjectIdsRemainReadable },
		{ "MalformedDirectGameObjectIdsAreRejected", TestMalformedDirectGameObjectIdsAreRejected },
		{ "ComponentIdsResolveLegacyAndCanonicalParents", TestComponentIdsResolveLegacyAndCanonicalParents },
		{ "MalformedComponentIdsAreRejected", TestMalformedComponentIdsAreRejected },
		{ "ReflectedDataEqualityUsesSemanticYamlValues", TestReflectedDataEqualityUsesSemanticYamlValues },
		{ "ReflectedComponentIdentityUsesStrictSharedValidation", TestReflectedComponentIdentityUsesStrictSharedValidation },
	};

	for (const auto& test : tests)
	{
		try
		{
			test.second();
			std::cout << "[PASS] " << test.first << std::endl;
		}
		catch (const std::exception& error)
		{
			std::cerr << "[FAIL] " << test.first << ": " << error.what() << std::endl;
			return 1;
		}
	}

	return 0;
}
