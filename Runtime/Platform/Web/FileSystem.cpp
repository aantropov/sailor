#include "Platform/FileSystem.h"
#include <fstream>

using namespace Sailor;
namespace fs = std::filesystem;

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
