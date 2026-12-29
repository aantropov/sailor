#include "Workspace/WorkspaceContext.h"
#include "Containers/Containers.h"
#include "Core/Utils.h"
#include "Core/YamlUtils.h"
#include "Workspace/WorkspacePathEncoding.h"
#include "Workspace/WorkspacePackage.h"
#include "YamlExceptionBoundary.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <format>
#include <limits>
#include <utility>
#include <yaml-cpp/yaml.h>

namespace
{
	using Sailor::TVector;
	using namespace Sailor::Workspace;

	constexpr uint32_t SupportedManifestVersion = 1;
	constexpr uintmax_t MaxManifestSize = 1024 * 1024;
	constexpr std::string_view DefaultContentPath = "Content";
	constexpr std::string_view DefaultCachePath = "Cache";
	constexpr std::string_view DefaultSourcePath = "Source";
	constexpr std::string_view DefaultGeneratedPath = "Generated";
	constexpr std::string_view DefaultBuildPath = "Cache/Build";
	constexpr std::string_view DefaultLogicOutputPath = "Binaries";
	constexpr std::string_view DefaultModuleName = "SailorGame";

	struct ManifestFields
	{
		std::string m_workspaceId;
		std::string m_workspaceName;
		std::string m_enginePath;
		std::string m_engineReferenceKind = "source";
		std::string m_content{ DefaultContentPath };
		std::string m_cache{ DefaultCachePath };
		std::string m_source{ DefaultSourcePath };
		std::string m_generated{ DefaultGeneratedPath };
		std::string m_build{ DefaultBuildPath };
		std::string m_logicOutput{ DefaultLogicOutputPath };
		std::string m_moduleName{ DefaultModuleName };
		uint32_t m_manifestVersion = 0;
	};

	class CreatedDirectoriesRollback final
	{
	public:
		~CreatedDirectoriesRollback() noexcept
		{
			if (m_bCommitted)
			{
				return;
			}

			for (size_t index = m_directories.Num(); index > 0; --index)
			{
				std::error_code removeError;
				std::filesystem::remove(m_directories[index - 1], removeError);
			}
		}

		void Track(TVector<std::filesystem::path>&& directories)
		{
			m_directories.AddRange(std::move(directories));
		}

		void Commit() noexcept { m_bCommitted = true; }

	private:
		TVector<std::filesystem::path> m_directories;
		bool m_bCommitted = false;
	};

	WorkspaceContextResolveResult Fail(
		EWorkspaceContextResolveStatus status,
		std::string message) noexcept
	{
		WorkspaceContextResolveResult result;
		result.m_status = status;
		result.m_message = std::move(message);
		return result;
	}

	bool IsCIdentifier(std::string_view value)
	{
		if (value.empty())
		{
			return false;
		}

		auto isIdentifierStart = [](char character)
		{
			return character == '_' ||
				(character >= 'A' && character <= 'Z') ||
				(character >= 'a' && character <= 'z');
		};

		if (!isIdentifierStart(value.front()))
		{
			return false;
		}

		return std::all_of(value.begin() + 1, value.end(), [&](char character)
			{
				return isIdentifierStart(character) ||
					(character >= '0' && character <= '9');
			});
	}

	bool HasSailorExtension(const std::filesystem::path& path)
	{
		std::string extension = PathToUtf8(path.extension());
		std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character)
			{
				return static_cast<char>(std::tolower(character));
			});
		return extension == ".sailor";
	}

	bool IsDefaultContentPath(std::string_view path)
	{
#if defined(_WIN32)
		return path.size() == DefaultContentPath.size() &&
			std::equal(path.begin(), path.end(), DefaultContentPath.begin(), [](unsigned char left, unsigned char right)
				{
					return std::tolower(left) == std::tolower(right);
				});
#else
		return path == DefaultContentPath;
#endif
	}


	bool ValidateManifestMap(const YAML::Node& document, std::string& outError)
	{
		const Sailor::Utils::YamlMapValidationResult validation =
			Sailor::Utils::ValidateYamlMap(document);
		if (validation.m_error ==
			Sailor::Utils::EYamlMapValidationError::ExpectedMap)
		{
			outError = "Workspace manifest must contain a YAML map.";
			return false;
		}

		if (validation.m_error ==
			Sailor::Utils::EYamlMapValidationError::NonScalarKey)
		{
			outError = "Workspace manifest contains a non-scalar field name.";
			return false;
		}
		if (validation.m_error ==
				Sailor::Utils::EYamlMapValidationError::EmptyKey ||
			validation.m_error ==
				Sailor::Utils::EYamlMapValidationError::DuplicateKey)
		{
			outError = "Workspace manifest contains duplicate or empty field '" +
				validation.m_fieldName + "'.";
			return false;
		}

		return true;
	}

	bool ReadManifestVersion(
		const YAML::Node& document,
		const std::filesystem::path& manifestPath,
		uint32_t& outVersion,
		std::string& outError)
	{
		if (!document.IsMap())
		{
			outError = "Workspace manifest must contain a YAML map.";
			return false;
		}

		YAML::Node version;
		const size_t versionCount = Sailor::Utils::CountYamlMapField(
			document,
			"manifestVersion",
			&version);

		if (versionCount == 0)
		{
			outError = "Workspace manifest field 'manifestVersion' is required.";
			return false;
		}
		if (versionCount > 1)
		{
			outError = "Workspace manifest contains duplicate field 'manifestVersion'.";
			return false;
		}
		if (version.IsNull() || !version.IsScalar())
		{
			outError = "Workspace manifest field 'manifestVersion' must be an unsigned integer scalar.";
			return false;
		}

		std::string yamlDiagnostic;
		if (!Sailor::External::TryConvertYaml(version, outVersion, yamlDiagnostic))
		{
			outError = "Workspace manifest field 'manifestVersion' must be an unsigned integer scalar: " +
				yamlDiagnostic;
			return false;
		}

		if (outVersion != SupportedManifestVersion)
		{
			outError = "Workspace manifest '" + PathToUtf8(manifestPath) +
				"' has unsupported manifestVersion '" +
				std::to_string(outVersion) + "'.";
			return false;
		}

		return true;
	}

	bool ReadScalarField(
		const YAML::Node& document,
		std::string_view fieldName,
		bool bRequired,
		std::string& outValue,
		std::string& outError)
	{
		const YAML::Node field = Sailor::Utils::FindYamlMapField(
			document,
			fieldName);
		if (!field.IsDefined())
		{
			if (bRequired)
			{
				outError = std::format("Workspace manifest field '{}' is required.", fieldName);
				return false;
			}
			return true;
		}
		if (field.IsNull() || !field.IsScalar())
		{
			outError = std::format("Workspace manifest field '{}' must be scalar.", fieldName);
			return false;
		}

		outValue = Sailor::Utils::TrimView(field.Scalar());
		if (outValue.empty())
		{
			outError = std::format("Workspace manifest field '{}' {}.",
				fieldName, bRequired ? "is required" : "must not be empty");
			return false;
		}
		return true;
	}

	bool ParseManifest(
		const std::filesystem::path& manifestPath,
		ManifestFields& outFields,
		std::string& outError)
	{
		std::error_code fileError;
		const uintmax_t fileSize = std::filesystem::file_size(manifestPath, fileError);
		if (fileError || fileSize > MaxManifestSize ||
			fileSize > static_cast<uintmax_t>((std::numeric_limits<std::streamsize>::max)()))
		{
			outError = "Workspace manifest '" + PathToUtf8(manifestPath) +
				"' is unreadable or exceeds the size limit.";
			return false;
		}

		std::ifstream stream(manifestPath, std::ios::binary);
		if (!stream.is_open())
		{
			outError = "Workspace manifest could not be opened: '" + PathToUtf8(manifestPath) + "'.";
			return false;
		}

		std::string payload(static_cast<size_t>(fileSize), '\0');
		if (fileSize > 0 && !stream.read(payload.data(), static_cast<std::streamsize>(fileSize)))
		{
			outError = "Workspace manifest could not be read: '" + PathToUtf8(manifestPath) + "'.";
			return false;
		}

		YAML::Node document;
		std::string yamlDiagnostic;
		if (!Sailor::External::TryLoadYaml(payload, document, yamlDiagnostic))
		{
			outError = "Workspace manifest '" + PathToUtf8(manifestPath) +
				"' contains invalid YAML: " + yamlDiagnostic;
			return false;
		}
		if (!ReadManifestVersion(
				document,
				manifestPath,
				outFields.m_manifestVersion,
				outError))
		{
			return false;
		}
		if (!ValidateManifestMap(document, outError))
		{
			return false;
		}

		if (!ReadScalarField(document, "workspaceId", true, outFields.m_workspaceId, outError) ||
			!ReadScalarField(document, "name", true, outFields.m_workspaceName, outError) ||
			!ReadScalarField(document, "enginePath", true, outFields.m_enginePath, outError) ||
			!ReadScalarField(document, "engineReferenceKind", false, outFields.m_engineReferenceKind, outError) ||
			!ReadScalarField(document, "contentPath", true, outFields.m_content, outError) ||
			!ReadScalarField(document, "cachePath", true, outFields.m_cache, outError) ||
			!ReadScalarField(document, "sourcePath", true, outFields.m_source, outError) ||
			!ReadScalarField(document, "generatedProjectPath", true, outFields.m_generated, outError) ||
			!ReadScalarField(document, "buildPath", false, outFields.m_build, outError) ||
			!ReadScalarField(document, "logicOutputPath", false, outFields.m_logicOutput, outError) ||
			!ReadScalarField(document, "logicModuleName", false, outFields.m_moduleName, outError))
		{
			return false;
		}

		if (!IsCIdentifier(outFields.m_moduleName))
		{
			outError = "Workspace manifest logicModuleName '" + outFields.m_moduleName +
				"' must be a valid C identifier.";
			return false;
		}

		std::transform(
			outFields.m_engineReferenceKind.begin(),
			outFields.m_engineReferenceKind.end(),
			outFields.m_engineReferenceKind.begin(),
			[](unsigned char character)
			{
				return static_cast<char>(std::tolower(character));
			});
		if (outFields.m_engineReferenceKind != "source" &&
			outFields.m_engineReferenceKind != "installed")
		{
			outError = "Workspace manifest engineReferenceKind must be 'source' or 'installed'.";
			return false;
		}

		return true;
	}

	bool NormalizeOwnedRelativePath(
		std::string_view rawValue,
		std::string_view fieldName,
		std::filesystem::path& outPath,
		std::string& outError)
	{
		std::string normalized(Sailor::Utils::TrimView(rawValue));
		std::replace(normalized.begin(), normalized.end(), '\\', '/');
		while (normalized.rfind("./", 0) == 0)
		{
			normalized.erase(0, 2);
		}
		while (normalized.size() > 1 && normalized.back() == '/')
		{
			normalized.pop_back();
		}

		const bool bWindowsDrivePath = normalized.size() >= 2 &&
			std::isalpha(static_cast<unsigned char>(normalized[0])) != 0 &&
			normalized[1] == ':';
		const std::filesystem::path path = PathFromUtf8(normalized);
		if (normalized.empty() || normalized.find('\0') != std::string::npos ||
			normalized.front() == '/' || bWindowsDrivePath ||
			path.is_absolute() || path.has_root_name() || path.has_root_directory())
		{
			outError = std::format("Workspace manifest field '{}' must be a safe relative path: '{}'.",
				fieldName, rawValue);
			return false;
		}

		for (const std::filesystem::path& component : path)
		{
			if (component == "..")
			{
				outError = std::format("Workspace manifest field '{}' contains traversal: '{}'.",
					fieldName, rawValue);
				return false;
			}
		}

		outPath = path.lexically_normal();
		return true;
	}

	bool ResolveOwnedPath(
		const std::filesystem::path& root,
		const std::filesystem::path& relativePath,
		std::string_view fieldName,
		std::filesystem::path& outPath,
		std::string& outError)
	{
		std::error_code pathError;
		outPath = std::filesystem::weakly_canonical(root / relativePath, pathError);
		if (pathError || outPath.empty())
		{
			outError = std::format("Workspace path '{}' could not be resolved: '{}'.",
				fieldName, PathToUtf8(root / relativePath));
			return false;
		}
		if (!IsPathWithin(root, outPath))
		{
			outError = std::format("Workspace path '{}' escapes the workspace after physical resolution: '{}'.",
				fieldName, PathToUtf8(outPath));
			return false;
		}
		return true;
	}

	bool ResolveEnginePaths(
		const std::filesystem::path& workspaceRoot,
		std::string_view rawEnginePath,
		std::string_view engineReferenceKind,
		std::filesystem::path& outEngineRoot,
		std::filesystem::path& outEngineContent,
		const TVector<std::filesystem::path>& archivedContentRoots,
		std::string& outError)
	{
		if (rawEnginePath.find('\0') != std::string_view::npos)
		{
			outError = "Workspace manifest field 'enginePath' contains an invalid null character.";
			return false;
		}

		const std::filesystem::path engineReference = PathFromUtf8(rawEnginePath);
		const std::filesystem::path requestedEngineRoot = engineReference.is_absolute()
			? engineReference
			: workspaceRoot / engineReference;
		std::error_code pathError;
		const auto virtualRoot = std::filesystem::weakly_canonical(requestedEngineRoot, pathError);
		const auto virtualContent = virtualRoot / DefaultContentPath;
		if (!pathError && IsPathWithin(workspaceRoot, virtualRoot) &&
			std::any_of(archivedContentRoots.begin(), archivedContentRoots.end(),
				[&virtualContent](const auto& root)
				{
					return IsPathWithin(root, virtualContent) && IsPathWithin(virtualContent, root);
				}))
		{
			outEngineRoot = virtualRoot;
			outEngineContent = virtualContent;
			return true;
		}
		pathError.clear();
		outEngineRoot = std::filesystem::canonical(requestedEngineRoot, pathError);
		if (pathError || !std::filesystem::is_directory(outEngineRoot, pathError) || pathError)
		{
			outError = "Workspace manifest field 'enginePath' must resolve to an existing directory: '" +
				PathToUtf8(requestedEngineRoot) + "'.";
			return false;
		}

		const std::filesystem::path requestedEngineContent = outEngineRoot / DefaultContentPath;
		pathError.clear();
		outEngineContent = std::filesystem::canonical(requestedEngineContent, pathError);
		if (pathError || !std::filesystem::is_directory(outEngineContent, pathError) || pathError)
		{
			if (engineReferenceKind == "installed")
			{
				outError = "Installed engine reference does not provide runtime Content at '" +
					PathToUtf8(requestedEngineContent) +
					"'. Packaging runtime Content for installed engines is not supported by this build.";
			}
			else
			{
				outError = "Engine Content must be an existing directory: '" +
					PathToUtf8(requestedEngineContent) + "'.";
			}
			return false;
		}

		return true;
	}

	bool EnsureDirectory(
		const std::filesystem::path& root,
		const std::filesystem::path& directory,
		const char* fieldName,
		CreatedDirectoriesRollback& rollback,
		std::string& outError)
	{
		std::error_code pathError;
		const bool bExists = std::filesystem::exists(directory, pathError);
		if (pathError)
		{
			outError = "Workspace directory '" + std::string(fieldName) +
				"' could not be inspected: '" + PathToUtf8(directory) + "'.";
			return false;
		}
		if (bExists)
		{
			if (!std::filesystem::is_directory(directory, pathError) || pathError)
			{
				outError = "Workspace path '" + std::string(fieldName) +
					"' is not a directory: '" + PathToUtf8(directory) + "'.";
				return false;
			}
			return true;
		}

		TVector<std::filesystem::path> missingDirectories;
		for (std::filesystem::path current = directory;
			current != root && !current.empty();
			current = current.parent_path())
		{
			pathError.clear();
			if (std::filesystem::exists(current, pathError))
			{
				break;
			}
			if (pathError)
			{
				outError = "Workspace directory '" + std::string(fieldName) +
					"' could not be inspected: '" + PathToUtf8(current) + "'.";
				return false;
			}
			missingDirectories.Add(current);
		}

		std::reverse(missingDirectories.begin(), missingDirectories.end());
		for (const std::filesystem::path& missingDirectory : missingDirectories)
		{
			pathError.clear();
			const std::filesystem::path parent = std::filesystem::canonical(
				missingDirectory.parent_path(),
				pathError);
			if (pathError || !IsPathWithin(root, parent))
			{
				outError = "Workspace directory '" + std::string(fieldName) +
					"' parent escapes the workspace during recovery: '" +
					PathToUtf8(missingDirectory.parent_path()) + "'.";
				return false;
			}

			const std::filesystem::path verifiedDirectory = parent / missingDirectory.filename();
			pathError.clear();
			const bool bCreated = std::filesystem::create_directory(verifiedDirectory, pathError);
			if (pathError)
			{
				outError = "Workspace directory '" + std::string(fieldName) +
					"' could not be created: '" + PathToUtf8(verifiedDirectory) +
					"': " + pathError.message() + ".";
				return false;
			}
			if (bCreated)
			{
				rollback.Track({ verifiedDirectory });
			}

			pathError.clear();
			const std::filesystem::path physicalDirectory = std::filesystem::canonical(
				verifiedDirectory,
				pathError);
			if (pathError || !IsPathWithin(root, physicalDirectory) ||
				!std::filesystem::is_directory(physicalDirectory, pathError) || pathError)
			{
				outError = "Workspace directory '" + std::string(fieldName) +
					"' escaped the workspace during recovery: '" +
					PathToUtf8(verifiedDirectory) + "'.";
				return false;
			}
		}

		return true;
	}

	bool RecanonicalizeDirectory(
		const std::filesystem::path& root,
		std::filesystem::path& directory,
		const char* fieldName,
		std::string& outError)
	{
		std::error_code pathError;
		directory = std::filesystem::canonical(directory, pathError);
		if (pathError || !IsPathWithin(root, directory))
		{
			outError = "Workspace directory '" + std::string(fieldName) +
				"' escapes the workspace after recovery: '" + PathToUtf8(directory) + "'.";
			return false;
		}
		return true;
	}

	bool DiscoverManifest(
		const std::filesystem::path& root,
		const std::filesystem::path& requestedManifest,
		std::filesystem::path& outManifest,
		EWorkspaceContextResolveStatus& outFailureStatus,
		std::string& outError)
	{
		std::error_code pathError;
		if (!requestedManifest.empty())
		{
			const std::filesystem::path candidate = requestedManifest.is_absolute()
				? requestedManifest
				: root / requestedManifest;
			if (!std::filesystem::is_regular_file(candidate, pathError) || pathError)
			{
				outFailureStatus = EWorkspaceContextResolveStatus::ManifestNotFound;
				outError = "Workspace manifest was not found: '" + PathToUtf8(candidate) + "'.";
				return false;
			}

			outManifest = std::filesystem::canonical(candidate, pathError);
			if (pathError || !IsPathWithin(root, outManifest))
			{
				outFailureStatus = EWorkspaceContextResolveStatus::PathInvalid;
				outError = "Workspace manifest resolves outside the workspace: '" +
					PathToUtf8(outManifest) + "'.";
				return false;
			}
			return true;
		}

		const std::filesystem::path defaultManifest = root / "workspace.sailor";
		pathError.clear();
		if (std::filesystem::is_regular_file(defaultManifest, pathError) && !pathError)
		{
			outManifest = std::filesystem::canonical(defaultManifest, pathError);
			if (pathError || !IsPathWithin(root, outManifest))
			{
				outFailureStatus = EWorkspaceContextResolveStatus::PathInvalid;
				outError = "Workspace manifest resolves outside the workspace: '" +
					PathToUtf8(outManifest) + "'.";
				return false;
			}
			return true;
		}

		TVector<std::filesystem::path> manifests;
		for (std::filesystem::directory_iterator it(root, pathError), end;
			!pathError && it != end;
			it.increment(pathError))
		{
			std::error_code entryError;
			if (it->is_regular_file(entryError) && !entryError && HasSailorExtension(it->path()))
			{
				manifests.Add(it->path());
			}
		}
		if (pathError)
		{
			outFailureStatus = EWorkspaceContextResolveStatus::WorkspaceInvalid;
			outError = "Workspace manifests could not be enumerated in '" + PathToUtf8(root) +
				"': " + pathError.message() + ".";
			return false;
		}

		std::sort(manifests.begin(), manifests.end());
		if (manifests.Num() == 0)
		{
			outManifest.clear();
			return true;
		}
		if (manifests.Num() > 1)
		{
			outFailureStatus = EWorkspaceContextResolveStatus::ManifestAmbiguous;
			outError = "Multiple .sailor manifests were found in '" + PathToUtf8(root) +
				"'. Select one explicitly.";
			return false;
		}

		outManifest = std::filesystem::canonical(manifests[0], pathError);
		if (pathError || !IsPathWithin(root, outManifest))
		{
			outFailureStatus = EWorkspaceContextResolveStatus::PathInvalid;
			outError = "Workspace manifest resolves outside the workspace: '" +
				PathToUtf8(outManifest) + "'.";
			return false;
		}
		return true;
	}
}

Sailor::Workspace::WorkspaceContextResolveResult Sailor::Workspace::ResolveWorkspaceContext(
	const std::filesystem::path& requestedRoot,
	const std::filesystem::path& requestedManifest) noexcept
{
	if (requestedRoot.empty())
	{
		return Fail(
			EWorkspaceContextResolveStatus::WorkspaceInvalid,
			"Workspace root must not be empty.");
	}

	std::error_code pathError;
	const std::filesystem::path absoluteRoot = std::filesystem::absolute(requestedRoot, pathError);
	const std::filesystem::path root = pathError
		? std::filesystem::path{}
		: std::filesystem::canonical(absoluteRoot, pathError);
	if (pathError || root.empty() || !std::filesystem::is_directory(root))
	{
		return Fail(
			EWorkspaceContextResolveStatus::WorkspaceInvalid,
			"Workspace root must be an existing directory: '" + PathToUtf8(requestedRoot) + "'.");
	}

	WorkspaceContext context;
	context.m_root = root;
	EWorkspaceContextResolveStatus discoveryFailure = EWorkspaceContextResolveStatus::ManifestNotFound;
	std::string error;
	std::filesystem::path packageCache;
	TVector<std::filesystem::path> archivedContentRoots;
	if (!ResolvePackagePaths(root, packageCache, archivedContentRoots, error))
	{
		return Fail(EWorkspaceContextResolveStatus::ManifestInvalid, std::move(error));
	}
	if (!DiscoverManifest(
			root,
			requestedManifest,
			context.m_manifest,
			discoveryFailure,
			error))
	{
		return Fail(discoveryFailure, std::move(error));
	}

	ManifestFields fields;
	if (context.m_manifest.empty())
	{
		context.m_bLegacy = true;
		context.m_moduleName = DefaultModuleName;
	}
	else
	{
		if (!ParseManifest(context.m_manifest, fields, error))
		{
			return Fail(EWorkspaceContextResolveStatus::ManifestInvalid, std::move(error));
		}
		context.m_manifestVersion = fields.m_manifestVersion;
		context.m_workspaceId = std::move(fields.m_workspaceId);
		context.m_workspaceName = std::move(fields.m_workspaceName);
		context.m_moduleName = std::move(fields.m_moduleName);
		if (!ResolveEnginePaths(
				root,
				fields.m_enginePath,
				fields.m_engineReferenceKind,
				context.m_engineRoot,
				context.m_engineContent,
				archivedContentRoots,
				error))
		{
			return Fail(EWorkspaceContextResolveStatus::PathInvalid, std::move(error));
		}
	}

	std::filesystem::path contentRelative;
	std::filesystem::path cacheRelative;
	std::filesystem::path sourceRelative;
	std::filesystem::path generatedRelative;
	std::filesystem::path buildRelative;
	std::filesystem::path logicOutputRelative;
	if (!NormalizeOwnedRelativePath(fields.m_content, "contentPath", contentRelative, error) ||
		!NormalizeOwnedRelativePath(fields.m_cache, "cachePath", cacheRelative, error) ||
		!NormalizeOwnedRelativePath(fields.m_source, "sourcePath", sourceRelative, error) ||
		!NormalizeOwnedRelativePath(fields.m_generated, "generatedProjectPath", generatedRelative, error) ||
		!NormalizeOwnedRelativePath(fields.m_build, "buildPath", buildRelative, error) ||
		!NormalizeOwnedRelativePath(fields.m_logicOutput, "logicOutputPath", logicOutputRelative, error))
	{
		return Fail(EWorkspaceContextResolveStatus::PathInvalid, std::move(error));
	}

	if (!ResolveOwnedPath(root, contentRelative, "contentPath", context.m_content, error) ||
		!ResolveOwnedPath(root, cacheRelative, "cachePath", context.m_cache, error) ||
		!ResolveOwnedPath(root, sourceRelative, "sourcePath", context.m_source, error) ||
		!ResolveOwnedPath(root, generatedRelative, "generatedProjectPath", context.m_generated, error) ||
		!ResolveOwnedPath(root, buildRelative, "buildPath", context.m_build, error) ||
		!ResolveOwnedPath(root, logicOutputRelative, "logicOutputPath", context.m_logicOutput, error))
	{
		return Fail(EWorkspaceContextResolveStatus::PathInvalid, std::move(error));
	}

	const bool bArchivedContent = std::any_of(archivedContentRoots.begin(), archivedContentRoots.end(),
		[&context](const auto& archiveRoot)
		{
			return IsPathWithin(archiveRoot, context.m_content) && IsPathWithin(context.m_content, archiveRoot);
		});
	pathError.clear();
	const bool bContentExists = std::filesystem::exists(context.m_content, pathError);
	if (pathError)
	{
		return Fail(
			EWorkspaceContextResolveStatus::PathInvalid,
			"Workspace content path could not be inspected: '" +
				PathToUtf8(context.m_content) + "'.");
	}
	if (bContentExists && !std::filesystem::is_directory(context.m_content))
	{
		return Fail(
			EWorkspaceContextResolveStatus::PathInvalid,
			"Workspace content path is not a directory: '" +
				PathToUtf8(context.m_content) + "'.");
	}
	if (!bContentExists && !bArchivedContent && !IsDefaultContentPath(PathToUtf8(contentRelative)))
	{
		return Fail(
			EWorkspaceContextResolveStatus::ContentMissing,
			"Custom workspace content directory is missing and will not be created: '" +
				PathToUtf8(context.m_content) + "'.");
	}

	CreatedDirectoriesRollback rollback;
#if defined(SAILOR_IOS)
	// Signed app resources are read-only even for a loose-content build.
	if (!bContentExists && !bArchivedContent)
	{
		return Fail(EWorkspaceContextResolveStatus::ContentMissing, "Missing bundled iOS content.");
	}
	std::filesystem::path cacheRoot;
	if (packageCache.empty())
	{
		const char* home = std::getenv("HOME");
		if (!home || !PathFromUtf8(home).is_absolute())
		{
			return Fail(EWorkspaceContextResolveStatus::DirectoryCreationFailed, "Missing iOS data container.");
		}
		cacheRoot = std::filesystem::weakly_canonical(PathFromUtf8(home) / "Library" / "Caches", pathError);
		if (pathError)
		{
			return Fail(EWorkspaceContextResolveStatus::PathInvalid, "Invalid iOS cache directory.");
		}
		context.m_cache = cacheRoot / "Sailor";
	}
#else
	const auto& cacheRoot = root;
	if (!bContentExists && !bArchivedContent &&
		!EnsureDirectory(root, context.m_content, "contentPath", rollback, error))
	{
		return Fail(EWorkspaceContextResolveStatus::DirectoryCreationFailed, std::move(error));
	}
#endif
	if (packageCache.empty() && !EnsureDirectory(cacheRoot, context.m_cache, "cachePath", rollback, error))
	{
		return Fail(EWorkspaceContextResolveStatus::DirectoryCreationFailed, std::move(error));
	}
	if (packageCache.empty() && !RecanonicalizeDirectory(cacheRoot, context.m_cache, "cachePath", error))
	{
		return Fail(EWorkspaceContextResolveStatus::PathInvalid, std::move(error));
	}
	if (!bArchivedContent && !RecanonicalizeDirectory(root, context.m_content, "contentPath", error))
	{
		return Fail(EWorkspaceContextResolveStatus::PathInvalid, std::move(error));
	}
	if (!packageCache.empty())
	{
		context.m_bPackaged = true;
		if (context.m_bLegacy)
		{
			// Legacy packages have no workspace manifest ID. Their validated
			// package ID keeps an initialized cache usable after another move.
			context.m_workspaceId = "package:" + PathToUtf8(packageCache.filename());
		}
		context.m_cache = std::move(packageCache);
	}
#if defined(SAILOR_IOS)
	context.m_build = context.m_cache / "Build";
#endif
	if (context.m_bLegacy)
	{
		context.m_engineRoot = context.m_root;
		context.m_engineContent = context.m_content;
	}

	WorkspaceContextResolveResult result;
	result.m_status = context.m_bLegacy
		? EWorkspaceContextResolveStatus::Legacy
		: EWorkspaceContextResolveStatus::Success;
	result.m_message = context.m_bLegacy
		? "No workspace manifest was found; using legacy Content and Cache directories under '" +
			PathToUtf8(root) + "'."
		: "Resolved workspace manifest '" + PathToUtf8(context.m_manifest) + "'.";
	result.m_context = std::move(context);
	rollback.Commit();
	return result;
}
