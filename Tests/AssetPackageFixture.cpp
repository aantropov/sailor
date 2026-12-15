#include "AssetRegistry/Packaging/AssetPackage.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "Containers/Hash.h"
#include <cstdio>

using namespace Sailor;
using namespace Sailor::Packaging;

// The production HTTP host uses Node's SHA-256. These tests only need stable
// fixture names and verify the actual bytes referenced by the catalog.
std::string Sailor::Packaging::ContentName(std::string_view data)
{
	char result[33];
	std::snprintf(result, sizeof(result), "%016llx%016llx", static_cast<unsigned long long>(HashString(data)),
		static_cast<unsigned long long>(fnv1a(data.data(), data.size(), HashCombineConstant)));
	return result;
}

int main(int argc, char** argv)
{
	try
	{
		if (argc == 2)
		{
			size_t count = 0;
			for (const auto& file : std::filesystem::directory_iterator(PathFromUtf8(argv[1])))
			{
				if (file.path().extension() == ".shader")
				{
					ShaderAsset shader;
					shader.Deserialize(Load(file.path()));
					if (!shader.ContainsCompute() && (!shader.ContainsVertex() || !shader.ContainsFragment()))
					{
						throw std::runtime_error("Missing shader stage " + PathToUtf8(file.path()));
					}
					++count;
				}
			}
			return count ? 0 : 1;
		}
		if (argc != 6)
		{
			return 2;
		}
		const Path settings = PathFromUtf8(argv[5]);
		AssetPackage writer(PathFromUtf8(argv[1]), PathFromUtf8(argv[2]), PathFromUtf8(argv[3]));
		WorldDependencies dependencies;
		dependencies.startup = Load(PathFromUtf8(argv[4]));
		for (const auto& id : dependencies.startup["required"])
		{
			dependencies.Require(FileId::FromReference(id));
		}
		writer.Publish(dependencies, std::filesystem::exists(settings) ? Load(settings) : Node{});
		return 0;
	}
	catch (const std::exception& error)
	{
		std::fprintf(stderr, "%s\n", error.what());
		return 1;
	}
}
