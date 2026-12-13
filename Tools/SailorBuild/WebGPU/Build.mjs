import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { pathToFileURL } from "node:url";
import { compileShaders } from "./CompileShaders.mjs";

const [tools, jobs, output] = process.argv.slice(2);
const read = name => readFileSync(join(output, name));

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
    for (const key of pass !== "color" ? ["shadow", "PushConstants"] : ["light", "lights", "lightsGrid", "culledLights",
        "lightsMatrices", "shadowMaps", "g_brdfSampler", "g_aoSampler", "g_irradianceCubemap",
        "g_envCubemap", "g_sheenEnvCubemap"])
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
    const layouts = { color: [undefined, 192], depth: [96], shadow: [128, 192, 224] };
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
    const address = game._malloc(scene.length);
    if (!address)
    {
        throw new Error("Insufficient memory for startup scene.");
    }
    game.HEAPU8.set(scene, address);
    const count = game._SailorStart(address, scene.length, 1280, 720);
    game._free(address);
    const manifest = JSON.parse(read("game.json"));
    if (count !== manifest.objects)
    {
        throw new Error("WebAssembly scene validation failed.");
    }
    if (manifest.fog && !game._SailorFogSun)
    {
        throw new Error("Rebuild the WebAssembly runtime for atmospheric fog.");
    }
    console.log("WebAssembly validated " + count + " game objects.");
    const { programs, requiredLimits } = await compileShaders(tools, JSON.parse(readFileSync(jobs)));
    for (const material of manifest.materials)
    {
        checkMaterial(material, programs[material.program], manifest.sceneDepth);
        if (material.shadow)
        {
            checkMaterial(material, programs[material.shadow], null, "shadow");
        }
        if (material.depth)
        {
            checkMaterial(material, programs[material.depth], null, "depth");
        }
    }
    for (const pass of [...manifest.screenPasses, ...manifest.postPasses, { ...manifest.exposure, program: "tone" }])
    {
        checkBindings(programs[pass.program], new Set(["frame", "light", "data", "sailorLinear", "sailorRepeat",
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
