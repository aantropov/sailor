#include "Platform/Web/FileSystem.h"
#include "Platform/FileSystem.h"
#include <fstream>
#include <stdexcept>

using namespace Sailor;
namespace fs = std::filesystem;

// MEMFS belongs to the current game instance. Publish the packed user data
// before any component enters BeginPlay, including in offline validation.
void Web::MountFiles(const YAML::Node& files, const uint8_t* bytes, size_t size)
{
	fs::create_directories("/Cache");
	fs::create_directories("/Content");
	for (const auto& file : files)
	{
		const auto offset = file["offset"].as<size_t>();
		const auto length = file["size"].as<size_t>();
		const fs::path path = file["path"].as<std::string>();
		if (path.empty() || path.is_absolute() || path.lexically_normal() != path ||
			*path.begin() == ".." || offset > size || length > size - offset)
		{
			throw std::runtime_error("Invalid game file entry.");
		}
		const auto dest = "/Content" / path;
		fs::create_directories(dest.parent_path());
		std::ofstream output(dest, std::ios::binary);
		if (!output.write(reinterpret_cast<const char*>(bytes + offset), length))
		{
			throw std::runtime_error("Cannot mount " + path.string());
		}
	}
}

TUniquePtr<std::istream> FileSystem::OpenRead(const fs::path& path)
{
	auto input = TUniquePtr<std::ifstream>::Make(path, std::ios::binary);
	if (!input->is_open())
	{
		return {};
	}
	return TUniquePtr<std::istream>(std::move(input));
}

TUniquePtr<std::ostream> FileSystem::OpenWrite(const fs::path& path)
{
	if (IsReadOnly(path))
	{
		return {};
	}
	auto output = TUniquePtr<std::ofstream>::Make(path, std::ios::binary | std::ios::trunc);
	if (!output->is_open())
	{
		return {};
	}
	return TUniquePtr<std::ostream>(std::move(output));
}

bool FileSystem::ReadText(const fs::path& path, std::string& text)
{
	text.clear();
	if (auto stream = OpenRead(path))
	{
		text.assign(std::istreambuf_iterator<char>(*stream), {});
		return !stream->bad();
	}
	return false;
}

uint64_t FileSystem::FileSize(const fs::path& path, std::error_code& error)
{
	return fs::file_size(path, error);
}

fs::file_time_type FileSystem::LastWriteTime(const fs::path& path, std::error_code& error)
{
	return fs::last_write_time(path, error);
}

fs::file_status FileSystem::Status(const fs::path& path, std::error_code& error)
{
	return fs::status(path, error);
}

bool FileSystem::Enumerate(const fs::path& path, TVector<fs::path>& entries, std::error_code& error)
{
	entries.Clear();
	for (fs::directory_iterator current(path, error), end; !error && current != end; current.increment(error))
	{
		entries.Add(current->path());
	}
	return !error;
}

bool FileSystem::IsReadOnly(const fs::path& path)
{
	return fs::absolute(path).lexically_normal().string().starts_with("/Content/");
}

fs::path FileSystem::Canonical(const fs::path& path, std::error_code& error)
{
	return fs::weakly_canonical(path, error);
}
