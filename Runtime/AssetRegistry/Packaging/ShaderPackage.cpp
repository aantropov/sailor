#include "AssetPackage.h"
#include "AssetRegistry/FrameGraph/FrameGraphParser.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "AssetRegistry/Shader/ShaderYamlIncludeResolver.h"
#include <sstream>

namespace Sailor::Packaging
{
	namespace
	{
		std::string Line(const std::string& name, int number)
		{
			auto file = PathToUtf8(PathFromUtf8(name).filename());
			std::replace(file.begin(), file.end(), '"', '_');
			return "#line " + std::to_string(number) + " \"" + file + "\"\n";
		}

		Json List(const Strings& strings)
		{
			Json result = Json::array();
			for (const auto& str : strings)
			{
				result.push_back(str);
			}
			return result;
		}
	}

	Node AssetPackage::ShaderSource(const std::string& name)
	{
		if (!name.ends_with(".shader"))
		{
			throw std::runtime_error("Expected a Sailor .shader file " + name);
		}
		if (!shaders.ContainsKey(name))
		{
			const auto path = Find(name);
			shaders[name] = Load(path);
			if (std::filesystem::exists(Path(path).concat(".asset")))
			{
				const auto id = FileIdAt(name);
				Record(id, "shader", Get(id, "Shader"));
			}
		}
		return shaders[name];
	}

	void AssetPackage::Shader(const std::string& key, const std::string& asset, const Strings& defines,
		bool compute, const Json& inputs)
	{
		if (jobs.contains(key))
		{
			return;
		}
		const auto source = ShaderSource(asset);
		ShaderAsset shader;
		shader.Deserialize(source);
		std::string name = PathToUtf8(PathFromUtf8(asset).filename());
		auto header = shader.GetGlslCommonCode() + "\n#extension GL_GOOGLE_cpp_style_line_directive : enable\n#define SAILOR_WEBGPU\n";
		for (const auto& define : defines)
		{
			name += " " + define;
			if (!shader.GetSupportedDefines().Contains(define) ||
				define.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
			{
				throw std::runtime_error("Unsupported shader permutation " + name);
			}
			header += "#define " + define + "\n";
		}
		std::string body, diagnostic;
		if (!ShaderYamlIncludeResolver::Append(shader.GetIncludes(), [&](const std::string& include, std::string& text) {
			if (!include.ends_with(".glsl"))
			{
				return false;
			}
			text = Line(include, 1) + Read(Find(include));
			return true;
		}, body, diagnostic))
		{
			throw std::runtime_error(diagnostic);
		}
		Json stages;
		auto stage = [&](const char* id, const char* keyword, const char* field, const std::string& code) {
			if (!code.empty())
			{
				stages[id] = header + "#define " + keyword + "\n" + body + Line(asset, source[field].Mark().line + 2) + code;
			}
		};
		stage("vert", "VERTEX", "glslVertex", shader.GetGlslVertexCode());
		stage("frag", "FRAGMENT", "glslFragment", shader.GetGlslFragmentCode());
		stage("comp", "COMPUTE", "glslCompute", shader.GetGlslComputeCode());
		if (compute ? !shader.ContainsCompute() : !shader.ContainsVertex() || !shader.ContainsFragment())
		{
			throw std::runtime_error("Missing shader stage in " + name);
		}
		jobs[key] = { { "name", name }, { "asset", asset }, { "stages", std::move(stages) },
			{ "defines", List(defines) }, { "inputs", inputs } };
	}

	void AssetPackage::Renderer(const std::string& config)
	{
		const auto id = config.empty() ? FileIdAt("DefaultRenderer.renderer") : config;
		if (samplers.contains(id))
		{
			return;
		}
		auto asset = Get(id, "FrameGraph");
		if (config.empty())
		{
			asset.path = Find("DefaultRenderer.renderer");
		}
		auto graph = Load(asset.path);
		Node frame(YAML::NodeType::Sequence);
		for (const auto& pass : graph["frame"])
		{
			auto name = Text(pass, "name");
			if (name != "GlobalIlluminationResolve" && name != "EditorReadback" &&
				name != "CopyTextureToRam" && name != "CPUPathTracerNode")
			{
				frame.push_back(pass);
			}
		}
		graph["frame"] = frame;
		FrameGraphAsset renderer;
		// Dependency selection is independent of the eventual viewport extent.
		renderer.Deserialize(graph, { 1920, 1080 }, 1.0f);
		Record(id, "renderer", asset);
		files[asset.name] = { { "text", YAML::Dump(graph) } };
		auto& bindings = samplers[id] = Json::object();
		TSet<std::string> resources;
		resources.Insert("BackBuffer");
		for (const auto& entry : renderer.m_samplers)
		{
			const auto& sampler = *entry.m_second;
			const auto uid = sampler.m_fileId ? Id(Node(sampler.m_fileId.ToString())) : FileIdAt(sampler.m_path);
			bindings[sampler.m_name] = Texture(uid);
			resources.Insert(sampler.m_name);
		}
		for (const auto& entry : renderer.m_renderTargets)
		{
			resources.Insert(entry.m_first);
		}
		for (const auto& pass : renderer.m_nodes)
		{
			const auto& name = pass.m_name;
			nodes.Insert(name);
			Node options(YAML::NodeType::Map);
			for (const auto& entry : pass.m_values)
			{
				if (entry.m_second->IsString())
				{
					options[entry.m_first] = entry.m_second->GetString();
				}
			}
			if (name == "RenderScene")
			{
				surface |= pass.m_renderTargets.ContainsKey("reflectionSurface");
				sceneDepth |= pass.m_renderTargets.ContainsKey("sceneDepth");
			}
			else if (name == "PostProcess" || name == "MotionBlur" || name == "TAA")
			{
				if (name == "TAA")
				{
					resources.Insert("TAAResult");
					resources.Insert("TAAHistory");
					resources.Insert("TAAHistoryDepth");
				}
				auto path = Text(options, "shader", name == "MotionBlur" ? "Shaders/MotionBlur.shader" : "");
				Strings inputs, defines;
				std::istringstream words(Text(options, "defines"));
				for (std::string word; words >> word;)
				{
					if (word != "~" && word != "null")
					{
						defines.Add(word);
					}
				}
				for (const auto& target : pass.m_renderTargets)
				{
					if (!resources.Contains(*target.m_second))
					{
						throw std::runtime_error("Unresolved screen input " + *target.m_second + " in " + path);
					}
					inputs.Add(target.m_first);
				}
				inputs.Sort();
				if (screens.Insert(path + List(defines).dump() + List(inputs).dump()))
				{
					Shader("screen" + std::to_string(jobs.size()), path, defines, false, List(inputs));
				}
			}
			else if (name == "ExperimentalParticles")
			{
				Particles(options);
			}
			else if (name == "DebugView")
			{
				for (const auto* define : { "AO", "CASCADES", "LIGHT_TILES" })
				{
					Shader("debug" + std::to_string(jobs.size()), Text(options, "shader"), { define });
				}
			}
			else if (name == "ShadowPrepass")
			{
				shadows = true;
			}
			else if (name == "Sky")
			{
				sunShafts |= Text(options, "SunShafts") != "false";
				sky = Texture(FileIdAt("Textures/CloudsMap.png"));
				if (dither)
				{
					auto& pattern = bindings["g_ditherPatternSampler"];
					if (pattern.is_null())
					{
						pattern = Texture(FileIdAt("Textures/DitherPattern.png"));
					}
					pattern["srgb"] = false;
					pattern["mips"] = false;
				}
			}
		}
	}

	void AssetPackage::Particles(const Node& options)
	{
		auto name = Text(options, "particlesData");
		auto frames = PathToUtf8(PathFromUtf8(name).replace_extension(".dat"));
		const auto header = Load(Find(name));
		const int64_t count = header["n"].as<int>(0);
		const int length = header["frames"].as<int>(0), traces = header["traceFrames"].as<int>(0);
		if (count < 1 || length < 1 || traces < 1 || header["fps"].as<int>(0) < 1 ||
			count * traces > INT_MAX / 112 || count * length * 80 != std::filesystem::file_size(Find(frames)))
		{
			throw std::runtime_error("Invalid particle frame data in " + name);
		}
		Include({ Find(name), name, {} });
		Include({ Find(frames), frames, {} });
		Node request;
		request["model"] = FileIdAt(Text(options, "particleModel"));
		particles.Insert(models.at(Model(request)).at("materials").at(0).get<size_t>());
		particles.Insert(Material(FileIdAt(Text(options, "particleShadowMaterial"))));
	}

	size_t AssetPackage::Material(const std::string& id, bool skinned, int terrain)
	{
		const auto key = id + (skinned ? "/skin/" : "/static/") + std::to_string(terrain);
		if (!bindings.ContainsKey(key))
		{
			bindings[key] = materials.Num();
			materials.Add(Binding{ id, skinned, terrain });
		}
		return bindings[key];
	}

	Json AssetPackage::Bind(const Binding& binding, size_t index)
	{
		const auto& [id, skinned, terrain] = binding;
		const bool particle = particles.Contains(index);
		Node data(YAML::NodeType::Map);
		if (!id.empty())
		{
			const auto& asset = Get(id, "Material");
			if (!catalog.ContainsKey(id))
			{
				Record(id, "material", asset);
				files[asset.name] = { { "text", Read(asset.path) } };
			}
			data = YAML::Load(files.at(asset.name).at("text").get_ref<const std::string&>());
		}
		for (const auto& entry : data["samplers"])
		{
			Id(entry.second, entry.first.Scalar());
		}
		MaterialAsset material;
		material.Deserialize(data);
		const auto shader = material.GetShader() ? Get(Id(Node(material.GetShader().ToString())), "Shader").name :
			terrain >= 0 ? "Shaders/Landscape.shader" : "Shaders/Standard_glTF.shader";
		ShaderAsset source;
		source.Deserialize(ShaderSource(shader));
		const auto& supported = source.GetSupportedDefines();
		const auto& queue = material.GetRenderQueue();
		const bool masked = queue == "Masked";
		const bool opaque = masked || queue == "Opaque";
		const bool motion = (nodes.Contains("MotionBlur") || nodes.Contains("TAA")) && supported.Contains("MOTIONS");
		const bool reflection = surface && queue != "Transparent" && supported.Contains("SSLR_SURFACE");
		Strings defines;
		auto add = [&](const std::string& define, bool enabled) {
			if (enabled && !defines.Contains(define))
			{
				defines.Add(define);
			}
		};
		for (const auto& define : material.GetShaderDefines())
		{
			add(define, define != "SKINNING" && define != "MOTIONS" && define != "SSLR_SURFACE");
		}
		add("SKINNING", skinned);
		add("MOTIONS", motion);
		add("SSLR_SURFACE", reflection);
		add("SUPPORT_LIGHTS_OVERFLOW", supported.Contains("SUPPORT_LIGHTS_OVERFLOW"));
		defines.Sort();
		const auto key = shader + List(defines).dump();
		if (!programs.ContainsKey(key))
		{
			auto program = "material" + std::to_string(programs.Num());
			programs[key] = program;
			Shader(program, shader, defines);
		}
		const auto program = programs[key];
		Json images = Json::object();
		for (const auto& sampler : material.GetSamplers())
		{
			if (*sampler.m_second)
			{
				const auto& name = sampler.m_first;
				images[name.substr(name.rfind('.') + 1)] = Texture(Id(Node(sampler.m_second->ToString())), true);
			}
		}
		if (terrain >= 0)
		{
			const auto& layer = layers[terrain];
			for (size_t i = 0; i < std::min(size_t(4), layer.size()); ++i)
			{
				if (auto uid = Id(layer[i]); !uid.empty())
				{
					images["layer" + std::to_string(i) + "Sampler"] = Texture(uid, true);
				}
			}
		}
		if (queue == "Transparent" || contact)
		{
			Shader("linearize", "Shaders/LinearizeDepth.shader");
		}
		const auto& state = material.GetRenderState();
		const bool prepass = !particle && opaque && state.IsDepthTestEnabled() && state.IsEnabledZWrite() &&
			(nodes.Contains("DepthPrepass") || probes);
		const bool depth = prepass && state.IsRequiredCustomDepthShader();
		if (depth && !supported.Contains("DEPTH_ONLY"))
		{
			generatedDepth.Insert(shader);
		}
		else if (depth)
		{
			auto options = defines;
			options.Add("DEPTH_ONLY");
			Shader(program + "Depth", shader, options);
		}
		Strings depthDefines;
		std::string suffix;
		if (skinned)
		{
			depthDefines.Add("SKINNING");
			suffix += "Skin";
		}
		if (masked)
		{
			depthDefines.Add("MASKED");
			suffix += "Masked";
		}
		if (prepass)
		{
			Shader("depth" + suffix, "Shaders/DepthOnly.shader", depthDefines);
		}
		Json shadow = nullptr;
		if (!particle && (shadows || probes) && opaque)
		{
			const bool packed = supported.Contains("PACKED_SHADOW_CASTER");
			const auto name = (packed ? program + "Shadow" : "shadow") + suffix;
			shadow = name;
			if (packed)
			{
				add("PACKED_SHADOW_CASTER", true);
				add("ALPHA_CUTOUT", masked && supported.Contains("ALPHA_CUTOUT"));
			}
			auto& options = packed ? defines : depthDefines;
			const auto caster = packed ? shader : "Shaders/ShadowCaster.shader";
			Shader(name, caster, options);
			if (!packed || supported.Contains("EVSM"))
			{
				options.Add("EVSM");
				Shader(name + "Evsm", caster, options);
			}
		}
		return { { "fileId", id }, { "program", program }, { "shadow", shadow }, { "depth", depth },
			{ "skinned", skinned }, { "particle", particle }, { "textures", std::move(images) },
			{ "queue", queue }, { "motion", motion }, { "surface", reflection } };
	}

	void AssetPackage::Programs()
	{
		if (!particles.IsEmpty())
		{
			Shader("particles", "Experimental/MeshParticles/ComputeParticles.shader", {}, true);
		}
		const std::string attachment = "Shaders/Attachment.shader";
		Shader("filter", attachment);
		Shader("resolveDepth", attachment, { "RESOLVE_DEPTH" });
		Shader("resolveMsaa", attachment, { "RESOLVE_DEPTH", "MSAA" });
		Shader("clearTile", attachment, { "CLEAR_TILE" });
		Shader("blit", "Shaders/Blit.shader");
		if (probes)
		{
			Shader("captureSky", "Shaders/ReflectionCaptureSky.shader");
			Shader("captureFace", "Shaders/ReflectionCaptureFace.shader");
		}
		if (nodes.Contains("LightCulling") || probes)
		{
			Shader("lightCulling", "Shaders/ComputeLightCulling.shader", {}, true);
		}
		if (nodes.Contains("DepthHighZ"))
		{
			Shader("highZ", "Shaders/ComputeDepthHighZ.shader", {}, true);
			Shader("highZInput", "Shaders/ComputeDepthHighZ.shader", { "DEPTH_INPUT" }, true);
			Shader("highZMsaa", "Shaders/ComputeDepthHighZ.shader", { "MSAA_DEPTH_INPUT" }, true);
		}
		if (nodes.Contains("DepthPrepass") || nodes.Contains("RenderScene"))
		{
			Shader("culling", "Shaders/ComputeMeshCulling.shader", { "OCCLUSION_CULLING" }, true);
			Shader("frustum", "Shaders/ComputeMeshCulling.shader", {}, true);
			Shader("depthFrustum", "Shaders/ComputeMeshCulling.shader", { "DEPTH_INSTANCE_LAYOUT" }, true);
			Shader("depthCulling", "Shaders/ComputeMeshCulling.shader", { "DEPTH_INSTANCE_LAYOUT", "OCCLUSION_CULLING" }, true);
		}
		if ((nodes.Contains("LinearizeDepth") || probes))
		{
			Shader("linearize", "Shaders/LinearizeDepth.shader");
		}
		if (nodes.Contains("AtmosphericFog"))
		{
			Shader("fog", "Shaders/AtmosphericFog.shader");
		}
		if (nodes.Contains("EyeAdaptation"))
		{
			Shader("histogram", "Shaders/ComputeHistogram.shader", {}, true);
			Shader("luminance", "Shaders/ComputeAverageLuminance.shader", {}, true);
		}
		if (nodes.Contains("Bloom"))
		{
			Shader("downscale", "Shaders/ComputeBloomDownscale.shader", {}, true);
			Shader("upscale", "Shaders/ComputeBloomUpscale.shader", {}, true);
		}
		if (nodes.Contains("RenderImGui"))
		{
			Shader("ui", "Shaders/ImGuiUI.shader");
		}
		if (shadows || probes)
		{
			Shader("blurH", "Shaders/Blur.shader", { "HORIZONTAL", "EVSM" });
			Shader("blurV", "Shaders/Blur.shader", { "VERTICAL", "EVSM" });
		}
		if (!sky.is_null())
		{
			const std::string atmosphere = "Shaders/Sky.shader";
			Shader("sky", atmosphere);
			for (const std::string pass : { "FILL", "CLOUDS", "SUN", "COMPOSE" })
			{
				Shader("sky" + pass, atmosphere, { pass });
			}
			if (dither)
			{
				Shader("skyDither", atmosphere, { "CLOUDS", "DITHER" });
			}
			Shader("cloudsResolve", "Shaders/CloudsResolve.shader");
			if (sunShafts)
			{
				Shader("sunShafts", "Shaders/SunShafts.shader");
			}
			Shader("stars", "Shaders/Stars.shader");
		}
		if (nodes.Contains("Environment") || probes)
		{
			Shader("brdf", "Shaders/ComputeBrdfLut.shader", {}, true);
			Shader("irradiance", "Shaders/ComputeIrradianceMap.shader", {}, true);
			Shader("specular", "Shaders/ComputeEnvMap_IBL.shader", {}, true);
			Shader("sheen", "Shaders/ComputeSheenEnvMap.shader", {}, true);
			Shader("equirect", "Shaders/ComputeEquirect2Cube.shader", {}, true);
		}
	}
}
