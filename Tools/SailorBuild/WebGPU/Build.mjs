import { appendFileSync, readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { pathToFileURL } from "node:url";
import { compileShaders } from "./CompileShaders.mjs";

const [tools, jobs, output, simplifier] = process.argv.slice(2);
const read = name => readFileSync(join(output, name));

// Append reduced index ranges to the owning file. All levels share one
// vertex/skin buffer and arrive with the model's initial request.
async function generateLods(manifest) {
    const { default: createSimplifier } = await import(pathToFileURL(simplifier));
    const module = await createSimplifier();
    const shared = read("geometry.bin");
    const groups = manifest.meshes.map(() => []);
    for (const draw of manifest.draws)
    {
        groups[draw.source].push(draw);
    }
    let end = shared.length;
    for (const [index, mesh] of manifest.meshes.entries())
    {
        if (!mesh.lods)
        {
            continue;
        }
        const bytes = mesh.file ? read(mesh.file) : shared;
        let offset = mesh.file ? bytes.length : end;
        for (const draw of groups[index])
        {
            const { vertexOffset, skinOffset, indexOffset, count } = draw;
            const range = bytes.subarray(vertexOffset, indexOffset + count * 4);
            const input = module._malloc(range.length + count * 4);
            if (!input)
            {
                throw new Error("Not enough memory for LOD generation.");
            }
            const result = input + range.length;
            module.HEAPU8.set(range, input);
            draw.lods = [{ offset: indexOffset, count }];
            for (let level = 1; level <= mesh.lods; ++level)
            {
                const n = module._SailorSimplify(result, input + indexOffset - vertexOffset,
                    count, input, (skinOffset - vertexOffset) / 72, 72, mesh.reduction ** level);
                if (!n || n >= draw.lods.at(-1).count)
                {
                    draw.lods.push(draw.lods.at(-1));
                    continue;
                }
                draw.lods.push({ offset, count: n });
                appendFileSync(join(output, mesh.file ?? "geometry.bin"), module.HEAPU8.subarray(result, result + n * 4));
                offset += n * 4;
                mesh.bytes += n * 4;
            }
            module._free(input);
        }
        if (!mesh.file)
        {
            end = offset;
        }
    }
}

function checkBindings(program, resources, material = false) {
    for (const { group, slot, fields, name } of program.vert.bindings.concat(program.frag.bindings))
    {
        if (resources.has(name))
        {
            continue;
        }
        if (material && ((group === 3 && slot === 0 && fields) ||
            name.startsWith("sailor_") || name.startsWith("sailorSampler_")))
        {
            continue;
        }
        throw new Error(program.name + " requires unsupported WebGPU resource " + name +
            " (set " + group + ", binding " + slot + ").");
    }
}

function checkMaterial(material, program, sceneDepth, pass = "color") {
    const resources = new Set(["frame", "instanceIndices", "data", "sailorLinear", "sailorRepeat",
        ...Object.keys(material.textures)]);
    if (material.skinned)
    {
        resources.add("bones");
    }
    if (material.motion)
    {
        resources.add("previousFrame");
        if (material.skinned)
        {
            resources.add("previousBones");
        }
    }
    for (const key of pass !== "color" ? ["shadow", "PushConstants"] : ["light", "lights", "lightsGrid", "culledLights",
        "lightsMatrices", "shadowMaps", "webMovingShadows", "webShadowMoments", "shadowIndices", "shadowAtlasTiles",
        "contactShadows", "g_contactShadowDepth",
        "g_brdfSampler", "g_aoSampler", "g_irradianceCubemap",
        "g_envCubemap", "g_sheenEnvCubemap", "reflectionProbes", "reflectionTextures", "reflectionSheen"])
    {
        resources.add(key);
    }
    if (material.queue === "Transparent")
    {
        resources.add("g_transmissionFramebufferSampler");
    }
    if (sceneDepth || material.queue === "Transparent")
    {
        resources.add("g_sceneDepthSampler");
    }
    const instances = program.vert.bindings.find(binding => binding.name === "data");
    const layouts = { color: [undefined, 192], depth: [undefined, 192], shadow: [128, 192, 224] };
    if (!layouts[pass].includes(instances?.stride))
    {
        throw new Error(program.name + " uses an unsupported PerInstanceData layout.");
    }
    checkBindings(program, resources, true);
}

try
{
    // Resolve types, prefab identities and references with the binary being
    // packaged. No browser, graphics context or simulation ticks are needed.
    const { default: createSailor } = await import(pathToFileURL(join(output, "SailorWeb.mjs")));
    const game = await createSailor();
    const scene = read("scene.world");
    const assets = read("assets.bin");
    const address = game._malloc(scene.length);
    const packed = assets.length && game._malloc(assets.length);
    if (!address || (assets.length && !packed))
    {
        throw new Error("Insufficient memory for startup scene.");
    }
    game.HEAPU8.set(scene, address);
    game.HEAPU8.set(assets, packed);
    const count = game._SailorStart(address, scene.length, 1280, 720, packed, assets.length);
    game._free(packed);
    game._free(address);
    const manifest = JSON.parse(read("game.json"));
    if (count !== manifest.objects)
    {
        throw new Error("WebAssembly scene validation failed.");
    }
    if (!game._SailorGraphics || !game._SailorChunkRequests || !game._SailorPublishChunk)
    {
        throw new Error("Rebuild the WebAssembly runtime for graphics and chunk streaming.");
    }
    const settings = Array.from(new Float32Array(game.HEAPU8.buffer, game._SailorGraphics(), 20));
    const [resolutionFactor, fpsCap, msaaSamples, skyResolution, cloudsResolutionMultiplier,
        cloudsDithering, vegetationInstanceBudget, lodBias] = settings;
    manifest.graphics = { resolutionFactor, fpsCap, msaaSamples, skyResolution, cloudsResolutionMultiplier,
        cloudsDithering, vegetationInstanceBudget, lodBias, contact: settings.slice(8, 14), cascades: settings.slice(14, 18).filter(Boolean),
        maxResolution: { width: settings[18], height: settings[19] } };
    await generateLods(manifest);
    writeFileSync(join(output, "game.json"), JSON.stringify(manifest));
    if (manifest.fog && !game._SailorFogSun)
    {
        throw new Error("Rebuild the WebAssembly runtime for atmospheric fog.");
    }
    console.log("WebAssembly validated " + count + " game objects.");
    const shaders = JSON.parse(readFileSync(jobs));
    for (const material of manifest.materials)
    {
        if (material.depth)
        {
            shaders[material.program].depth = true;
        }
    }
    const { programs, requiredLimits } = await compileShaders(tools, shaders);
    for (const material of manifest.materials)
    {
        checkMaterial(material, programs[material.program], manifest.sceneDepth);
        if (material.shadow)
        {
            checkMaterial(material, programs[material.shadow], null, "shadow");
        }
        if (material.depth)
        {
            const program = programs[material.program];
            checkMaterial(material, { ...program, frag: program.depth }, null, "depth");
        }
    }
    for (const pass of [...manifest.screenPasses, ...manifest.geometryPasses, ...manifest.postPasses,
        ...(manifest.motion ? [manifest.motion] : []), { ...manifest.exposure, program: "tone" }])
    {
        checkBindings(programs[pass.program], new Set(["frame", "previousFrame", "light", "data", "sailorLinear", "sailorRepeat",
            ...Object.keys(pass.inputs)]));
    }
    if (programs.ui)
    {
        checkBindings(programs.ui, new Set(["pc", "sTexture", "sailorLinear"]));
    }
    if (programs.fog)
    {
        checkBindings(programs.fog, new Set(["frame", "data", "sailorLinear",
            "depthSampler", "environmentSampler", "previousEnvironmentSampler"]));
    }
    writeFileSync(join(output, "shaders.json"), JSON.stringify({ programs, requiredLimits }));
}
catch (error)
{
    console.error(error.message);
    process.exitCode = 1;
}
