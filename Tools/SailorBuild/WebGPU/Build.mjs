import { createHash } from "node:crypto";
import { readdirSync, readFileSync, writeFileSync } from "node:fs";
import { basename, join } from "node:path";
import { pathToFileURL } from "node:url";
import { compileShaders } from "./CompileShaders.mjs";

const [tools, jobs, output] = process.argv.slice(2);
const read = name => readFileSync(join(output, name));

function checkBindings(program, resources, material = false) {
    for (const { group, slot, fields, name } of program.vert.bindings.concat(program.frag.bindings))
    {
        if (resources.has(name.replace(/^sailorSampler_/, "")))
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
        ...material.samplers]);
    if (material.particle)
    {
        resources.add("shadowMapSampler");
    }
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
        "lightsMatrices", "shadowMaps", "webCascade1", "webCascade2", "webCascade3", "webLocalShadows", "shadowIndices", "shadowAtlasTiles",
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
    const layouts = { color: material.particle ? [112] : [undefined, 192], depth: [undefined, 192], shadow: [128, 192, 224] };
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
    const { startGame } = await import(pathToFileURL(join(output, "Assets.mjs")));
    const shaders = JSON.parse(readFileSync(jobs));
    const checks = shaders.$validation;
    delete shaders.$validation;
    const files = JSON.parse(read("files.json"));
    const count = await startGame(game, read("scene.world"), read("assets.yaml"), files, read, 1280, 720);
    if (count !== checks.objects)
    {
        throw new Error("WebAssembly scene validation failed.");
    }
    if (!game._SailorFpsCap || !game._SailorDisplayScale ||
        !game._SailorStreamProgress || !game._SailorWorldReady || !game._SailorModelReady || !game._SailorCanRender)
    {
        throw new Error("Rebuild the WebAssembly runtime for graphics and chunk streaming.");
    }
    console.log("WebAssembly validated " + count + " game objects.");
    for (const material of checks.materials)
    {
        if (material.depth && !shaders[material.program + "Depth"])
        {
            shaders[material.program].depth = true;
        }
    }
    const { programs, requiredLimits } = await compileShaders(tools, shaders);
    for (const material of checks.materials)
    {
        checkMaterial(material, programs[material.program], checks.sceneDepth);
        if (material.shadow)
        {
            checkMaterial(material, programs[material.shadow], null, "shadow");
        }
        if (material.depth)
        {
            const program = programs[material.program];
            checkMaterial(material, programs[material.program + "Depth"] ?? { ...program, frag: program.depth }, null, "depth");
        }
    }
    for (const [id, job] of Object.entries(shaders))
    {
        if (job.inputs)
        {
            checkBindings(programs[id], new Set(["frame", "previousFrame", "light", "g_irradianceCubemap",
                "data", "sailorLinear", "sailorRepeat", ...job.inputs]));
        }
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
    // Only published data files go through the player cache. The loader and WASM bootstrap separately.
    const hashes = {};
    for (const entry of readdirSync(output, { withFileTypes: true }))
    {
        const name = entry.name;
        if (entry.isFile() && name !== basename(jobs) && name !== "hashes.json" &&
            /\.(world|glb|data|png|jpe?g|webp|mp3|ogg|wav|m4a|yaml|json|bin)$/i.test(name))
        {
            hashes[name] = "sha256-" + createHash("sha256").update(read(name)).digest("base64");
        }
    }
    writeFileSync(join(output, "hashes.json"), JSON.stringify(hashes));
}
catch (error)
{
    console.error(error.message);
    process.exitCode = 1;
}
