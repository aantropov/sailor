// Run with a WebGPU-capable browser and Playwright on the test host.
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { spawn, spawnSync } from "node:child_process";
import { once } from "node:events";
import { cpSync, existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from "node:fs";
import { createRequire } from "node:module";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { createInterface } from "node:readline";
import { compileShaders } from "../../../Tools/SailorBuild/WebGPU/CompileShaders.mjs";

const require = createRequire(import.meta.url);
const { chromium, webkit } = require("playwright");
const { parse, stringify } = require("yaml");
const fixture = fileURLToPath(new URL(".", import.meta.url));
const engine = resolve(fixture, "../../..");
const cli = join(engine, "Tools/SailorBuild/bin/Release/net10.0/SailorBuild.dll");
const root = mkdtempSync(join(tmpdir(), "Sailor WebGPU "));
// CMake caches the workspace source path. Give it a stable, private path
// across browser runs and never replace an existing project.
const scratch = process.argv[2] ? resolve(process.argv[2]) : root;
mkdirSync(scratch, { recursive: true });
const workspace = join(scratch, "Game Я");
mkdirSync(workspace);
const source = join(workspace, "Content/Probe.shader");
const build = join(scratch, "runtime");

function publish(name, expectedError) {
    const output = join(root, name);
    const result = spawnSync("dotnet", [cli, "--platform", "WebGPU", "--engine", engine, "--workspace", workspace,
        "--output", output, "--engine-build-dir", build, "--startup-scene", "Probe.world",
        ...(name === "red" ? [] : ["--no-build-runtime"])], { encoding: "utf8", maxBuffer: 16 << 20 });
    if (result.error)
    {
        throw result.error;
    }
    const log = result.stdout + result.stderr;
    assert.equal(result.status, expectedError ? 1 : 0, log.slice(-2000));
    assert.ok(!readdirSync(root).some(name => name.startsWith(".sailor-build-")));
    for (const artifact of ["SailorAssetBuilder.mjs", "SailorAssetBuilder.wasm", "shader-sources.json",
        "inputs.json", "prefabs.yaml", "requests.yaml", "game.json"])
    {
        assert.ok(!existsSync(join(output, artifact)), "Build-only artifact in site " + artifact);
    }
    if (expectedError)
    {
        assert.match(log, expectedError);
        assert.ok(!existsSync(output));
    }
    else
    {
        const { programs, requiredLimits } = JSON.parse(readFileSync(join(output, "shaders.json")));
        const shader = programs.material0;
        assert.ok(requiredLimits.maxSampledTexturesPerShaderStage > 0);
        assert.ok(requiredLimits.maxSamplersPerShaderStage > 0);
        if (shader.name === "Probe.shader TINT" && name !== "probes")
        {
            assert.equal(shader.vert.bindings.find(b => b.name === "data").stride, 192);
            const material = shader.frag.bindings.find(b => b.name === "material");
            assert.deepEqual(material.fields.map(field => field.name), ["tint", "baseColorSampler", "detailSampler"]);
            assert.ok(shader.frag.bindings.some(b => b.name === "sailor_baseColorSampler"));
            assert.ok(shader.frag.bindings.some(b => b.name === "sailor_detailSampler"));
        }
        assert.ok(WebAssembly.validate(readFileSync(join(output, "SailorWeb.wasm"))));
        assert.match(readFileSync(join(output, "ThirdPartyLicenses.txt"), "utf8"), /joltphysics/);
        return output;
    }
}

const monitorRenderer = "06ACD7C9-0DF1-4DC2-A07B-FF55675124D4";

function writeTarget(content, original, scenePath) {
    const monitor = "06ACD7C9-0DF1-4DC2-A07B-FF55675124D1";
    const mat = "06ACD7C9-0DF1-4DC2-A07B-FF55675124D2";
    const shader = "06ACD7C9-0DF1-4DC2-A07B-FF55675124D3";
    const files = [];
    function write(file, type, id, data) {
        writeFileSync(join(content, file), data);
        writeFileSync(join(content, file + ".asset"), stringify({ assetInfoType: "Sailor::" + type + "AssetInfo",
            fileId: id, filename: file }));
        files.push(file, file + ".asset");
    }
    write("Monitor.renderer", "FrameGraph", monitorRenderer, readFileSync(join(engine, "Content/DefaultRenderer.renderer")));
    write("Monitor.rendertexture", "Texture", monitor, stringify({ version: 1, width: 256, height: 128,
        format: "R8G8B8A8_SRGB" }));
    write("Monitor.mat", "Material", mat, stringify({ shaderUid: shader, defines: ["TINT"],
        samplers: { baseColorSampler: monitor } }));
    const source = original.slice(0,original.indexOf("    // Emissive")) + `    const uint base = ResolveTextureSamplerIndex(material.instance[index].baseColorSampler);
    vec3 pixel = texture(textureSamplers[nonuniformEXT(base)], vec2(.5)).rgb;
    bool ok = pixel.r > .1 && pixel.g < .05;
    color = vec4((ok ? vec3(0,1,0) : vec3(0,0,1)) * 15000.,1.);
  #endif
  }
`;
    write("Monitor.shader", "Shader", shader, source);
    const world = parse(readFileSync(join(content, "Probe.world"), "utf8"));
    const [camera, box] = world.prefabs;
    box.gameObjects[0].components = [0];
    box.components.length = 1;
    // One mesh, two simultaneous material overrides. Only the offscreen
    // camera sees the original red material. The display must sample it.
    const second = structuredClone(camera), other = structuredClone(box);
    box.components[0].overrideProperties.overrideMaterials = [mat];
    for (const [p,id] of [[second,"CAFEBABE012345678901"],[other,"CCFEBABE012345678902"]])
    {
        p.gameObjects[0].instanceId = id;
        p.gameObjects[0].position[0] = 10;
        p.components[0].overrideProperties.instanceId = p.components[0].overrideProperties.instanceId.split("_")[0] + "_" + id;
    }
    second.components[0].overrideProperties.renderTarget = monitor;
    second.components[0].overrideProperties.rendererConfig = monitorRenderer;
    second.components[0].overrideProperties.qualityPreset = "Medium";
    world.prefabs = [second, other, camera, box];
    writeFileSync(scenePath, stringify(world));
    return files;
}

function publishCamera(scene, original) {
    const content = join(workspace, "Content");
    const saved = readFileSync(scene);
    const files = writeTarget(content, original, scene);
    const settings = join(workspace, "ProjectSettings.yaml");
    const low = preset => writeFileSync(settings, stringify({
        graphics: { defaultQuality: "Low", presets: {
            Low: { resolutionFactor: 1, ...preset }, Medium: { resolutionFactor: 0.75 } } }
    }));
    low({ skyResolution: 95 });
    publish("invalid-sky", /skyResolution/);
    low({ maxResolution: { width: 1920, height: 0 } });
    publish("partial-resolution-limit", /maxResolution/);
    low({ textureStreamingBudgetMiB: 32 });
    const output = publish("camera");
    const { graphics, assets } = parse(readFileSync(join(output, "assets.yaml"), "utf8"));
    const { graphics: { presets: { Low: profile } } } = parse(readFileSync(join(output, "ProjectSettings.yaml"), "utf8"));
    assert.equal(Object.values(assets).filter(a => a.type === "model").length, 1);
    assert.equal(readdirSync(output).filter(name => name.endsWith(".glb")).length, 1);
    assert.ok(Object.values(assets).filter(a => a.type === "material").length >= 2);
    const renderer = assets[monitorRenderer.toLowerCase()];
    assert.equal(renderer.type, "renderer");
    assert.equal(renderer.path, "Monitor.renderer");
    assert.equal(Number(profile.textureStreamingBudgetMiB), 32);
    assert.equal(profile.textureStreamingHysteresisMiB, undefined);
    assert.equal(graphics, undefined);
    rmSync(settings);
    writeFileSync(join(content, "Monitor.rendertexture"), stringify({ version: 1, width: 0, height: 128 }));
    publish("invalid-target", /width out of range/);
    writeFileSync(scene, saved);
    for (const file of files)
    {
        rmSync(join(content, file));
    }
    return output;
}

// A linked cube is visible only after applying the instance override. The
// first probe should see its red capture face. The second reads a green HDR.
function publishProbes(scene, original) {
    const content = join(workspace, "Content");
    const saved = readFileSync(scene);
    const world = parse(saved.toString());
    const box = world.prefabs[1];
    const prefabId = "AE5CDA2A-3CC6-4BB7-B98D-C66C0F312D68";
    const panorama = "AE5CDA2A-3CC6-4BB7-B98D-C66C0F312D69";
    const sourceId = box.gameObjects[0].instanceId;
    box.gameObjects[0].position[0] = 20;
    box.gameObjects[0].components = [0];
    box.components.length = 1;
    const files = [];
    function file(name, type, fileId, value) {
        files.push(name, name + ".asset");
        writeFileSync(join(content, name), value);
        writeFileSync(join(content, name + ".asset"), stringify({ filename: name, fileId,
            assetInfoType: "Sailor::" + type + "AssetInfo" }));
    }
    // A saved editor camera must also load as-is in the player.
    const camera = world.prefabs[0];
    camera.gameObjects[0].components.push(camera.components.length);
    camera.components.push({ typename: "Sailor::EditorComponent", overrideProperties: {
        instanceId: "AD5D86376D9458238088D8CF80BA0E60_" + camera.gameObjects[0].instanceId
    } });
    const child = "D7AE394560FFAABB4321";
    box.gameObjects.push({ ...box.gameObjects[0], name: "Source child", instanceId: child, parentIndex: 0, components: [] });
    box.gameObjects[0].components.push(1);
    const check = "AD5D86376D9458238088D8CF80BA0E62_" + sourceId;
    box.components.push({ typename: "WebProbe::LinkedChild", overrideProperties: {
        instanceId: check, marker: 7,
        target: { fileId: "NullFileId", instanceId: child }
    } });
    file("Box.prefab", "Prefab", prefabId, stringify(box));
    file("Green.hdr", "Texture", panorama, Buffer.concat([Buffer.from("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n"),
        Buffer.from([0,128,0,129, 0,128,0,129])]));
    world.prefabs[1] = { fileId: prefabId, instanceIds: { [sourceId]: "AE5CDA2A3CC64BB7B98D" },
        gameObjectOverrides: { [sourceId]: { name: "First", position: [0,0,0,1] } }, componentOverrides: {} };
    world.prefabs.push({ fileId: prefabId, instanceIds: { [sourceId]: "AE5CDA2A3CC64BB7B98E" },
        gameObjectOverrides: { [sourceId]: { name: "Second" } },
        componentOverrides: { [check]: { typename: "WebProbe::LinkedChild", overrideProperties: { marker: 11 } } } });
    for (const [i, updateMode] of ["OnLoad", "Static"].entries())
    {
        const instanceId = "CAFEBABE01234567890" + i;
        const properties = { instanceId: "AD5D86376D9458238088D8CF80BA0E61_" + instanceId,
            updateMode, resolution: i ? 32 : 64, radius: 10 };
        if (i)
        {
            properties.reflectionMap = panorama;
        }
        world.prefabs.push({ gameObjects: [{ ...camera.gameObjects[0], instanceId, name: updateMode, components: [0] }],
            components: [{ typename: "Sailor::ReflectionProbeComponent", overrideProperties: properties }] });
    }
    writeFileSync(scene, stringify(world));
    writeFileSync(source, original.slice(0,original.indexOf("    // Emissive")) + `    vec3 pixel = vec3(1,0,0);
    if (frame.viewportSize.x != 64)
    {
      vec3 face = textureLod(reflectionTextures, vec4(0,0,-1,0), 0.).rgb;
      vec3 hdr = textureLod(reflectionTextures, vec4(1,0,0,1), 1.).rgb;
      bool ok = face.r > 14000. && face.g < .1 && abs(hdr.g - 1.) < .01 && hdr.r < .01 &&
        reflectionProbes.instance[0].textureIndices.z == 1u && reflectionProbes.instance[1].textureIndices.w == 1u;
      pixel = ok ? vec3(0,1,0) : vec3(0,0,1);
    }
    color = vec4(pixel * 15000.,1.);
  #endif
  }
`);
    const output = publish("probes");
    assert.deepEqual(readFileSync(join(output, "scene.world")), readFileSync(scene));
    const contentIndex = JSON.parse(readFileSync(join(output, "files.json")));
    assert.deepEqual(readFileSync(join(output, contentIndex["Box.prefab"])), readFileSync(join(content, "Box.prefab")));
    writeFileSync(scene, saved);
    writeFileSync(source, original);
    for (const name of files)
    {
        rmSync(join(content, name));
    }
    return output;
}

// Same 16-bit samples as TextureImporterCommandTests, differing only in the low byte.
const linearHeights = Buffer.from(
    "89504e470d0a1a0a0000000d494844520000000200000001100000000081d9fc15000000" +
    "0d49444154789c636c6060600400020b0083877ae0550000000049454e44ae426082", "hex");

function publishStreaming(scene) {
    const content = join(workspace, "Content");
    const world = parse(readFileSync(scene, "utf8"));
    const [camera, box] = world.prefabs;
    const original = readFileSync(scene);
    const material = box.components[0].overrideProperties.overrideMaterials[0];
    const owner = camera.gameObjects[0].instanceId;
    camera.gameObjects[0].components = [0, 1, 2];
    camera.components.push({ typename: "WebProbe::Streaming", overrideProperties: {
        instanceId: "1D3683AB611B46218DF44650C8D90154_" + owner } }, { typename: "Sailor::WorldStreamingComponent",
        overrideProperties: { instanceId: "6D3683AB611B46218DF44650C8D90154_" + owner, manifestPath: "chunks.yaml" } });
    const chunk = { name: "road", min: [0, -1, 3], max: [0, 1, 3] };
    const files = [];
    function write(file, data) {
        const path = join(content, file);
        writeFileSync(path, data);
        files.push(path);
    }
    const id = i => "50966F00-59A9-4A28-BEE3-45B72335CC6" + i;
    // Simplification can discard every triangle assigned to a declared material.
    write("Unused.mat", readFileSync(join(content, "Probe.mat")));
    write("Unused.mat.asset", stringify({ assetInfoType: "Sailor::MaterialAssetInfo", fileId: id(8),
        filename: "Unused.mat" }));
    for (const [i, key] of ["full", "proxy", "proxyFar", "Runtime"].entries())
    {
        const model = id(i), filename = key + ".gltf";
        write(filename, readFileSync(join(engine, "Content/Models/PhysicsBox/PhysicsBox.gltf")));
        write(filename + ".asset", stringify({ assetInfoType: "Sailor::ModelAssetInfo", fileId: model, filename,
            materials: [material] }));
        if (key === "Runtime")
        {
            continue;
        }
        const owner = "93AD18A9EAA652A8A08" + i;
        box.gameObjects[0].components = [0];
        box.gameObjects[0].instanceId = owner;
        box.gameObjects[0].mobilityType = "Static";
        box.components[0].overrideProperties.instanceId = "A6E1C569A1174322BE28677DD4A3F341_" + owner;
        // Keep the geometry in view while crossing all streaming thresholds.
        box.gameObjects[0].position = [0, 0, -60, 1];
        box.components.length = 1;
        box.components[0].overrideProperties.model = model;
        delete box.components[0].overrideProperties.overrideMaterials;
        chunk[key] = { world: id(i + 5), models: [model], materials: [material, id(8)] };
        write(key + ".world", stringify({ name: key, prefabs: [box] }));
        write(key + ".world.asset", stringify({ assetInfoType: "Sailor::WorldPrefabAssetInfo", fileId: id(i + 5),
            filename: key + ".world" }));
    }
    write("chunks.yaml", stringify({ version: 1, fullDistance: 10, proxySwitchDistance: 20, proxyDistance: 30,
        hysteresis: 2, maxConcurrentLoads: 1, maxPublicationsPerFrame: 1, chunks: [chunk] }));
    writeFileSync(scene, stringify({ name: "Stream", prefabs: [camera] }));
    // Keep an authored CPU image alive even though a material also samples it.
    write("Retained.png", linearHeights);
    write("Retained.png.asset", stringify({ assetInfoType: "Sailor::TextureAssetInfo", fileId: id(4),
        filename: "Retained.png", bShouldKeepCpuBuffers: true, format: "R32G32B32A32_SFLOAT" }));
    const path = join(content, "Probe.mat"), saved = readFileSync(path);
    const probe = parse(saved.toString());
    probe.samplers.detailSampler = id(4);
    writeFileSync(path, stringify(probe));
    const site = publish("stream");
    writeFileSync(path, saved);
    assert.ok(!existsSync(join(site, "geometry.bin")));
    assert.ok(!readdirSync(site).some(file => file.endsWith(".mesh")));
    write("full.world", readFileSync(join(content, "full.world"), "utf8").replace("Static", "Dynamic"));
    publish("dynamic-chunk", /Non-static object in chunk/);
    writeFileSync(scene, original);
    for (const file of new Set(files))
    {
        rmSync(file);
    }
    return site;
}

async function observeStreaming(page, site) {
    const catalog = parse(readFileSync(join(site, "assets.yaml"), "utf8"));
    assert.deepEqual(Object.keys(catalog).sort(), ["assets", "version"]);
    const files = [0, 1, 2].map(i => catalog.assets["50966f00-59a9-4a28-bee3-45b72335cc6" + i].file);
    const dynamic = Object.values(catalog.assets).find(a => a.type === "model" && !files.includes(a.file)).file;
    assert.equal(new Set([...files, dynamic]).size, 4);
    assert.ok([...files, dynamic].every(name => name.endsWith(".glb")));
    const move = async (key, x) => {
        await page.keyboard.down(key);
        if (x !== undefined)
        {
            await page.waitForFunction(value => window.observer === value, x);
        }
        await page.keyboard.up(key);
    };
    const wait = file => page.waitForFunction(name => window.resident.includes(name), file);
    await wait(files[0]);
    assert.deepEqual(await page.evaluate(() => performance.getEntriesByType("resource")
        .filter(r => r.name.endsWith(".glb")).map(r => r.name.split("/").at(-1))), [files[0]]);
    await move("2", 11);
    const frame = await page.evaluate(() => window.framesUploaded);
    await page.waitForFunction(n => window.framesUploaded > n + 4, frame);
    assert.deepEqual(await page.evaluate(() => window.resident), [files[0]]);
    // Block one near mesh until canceled and fail one far mesh during play.
    await page.evaluate(([near, far]) => {
        const load = window.fetch;
        window.fetch = (file, options) => {
            if (file === near && !window.blockedMesh)
            {
                window.blockedMesh = options.signal;
                return new Promise((_, reject) => {
                    options.signal.onabort = () => reject(options.signal.reason);
                });
            }
            if (file === far)
            {
                window.fetch = load;
                window.missedFrame = window.framesUploaded;
                return Promise.resolve(new Response(null, { status: 503 }));
            }
            return load(file, options);
        };
    }, files.slice(1));
    await move("3", 13);
    await page.waitForFunction(() => !!window.blockedMesh);
    assert.deepEqual(await page.evaluate(() => window.resident), [files[0]]);
    await move("1", 0);
    await page.waitForFunction(() => window.blockedMesh.aborted);
    await move("3", 13);
    await wait(files[1]);
    await move("4", 24);
    await page.waitForFunction(() => window.framesUploaded > window.missedFrame + 5);
    assert.deepEqual(await page.evaluate(() => window.resident), [files[1]]);
    await wait(files[2]);
    await move("5", 34);
    await page.waitForFunction(() => !window.resident.length);
    await page.keyboard.down("n");
    await wait(dynamic);
    await page.keyboard.up("n");
    await page.waitForFunction(() => window.validMotion === 1);
    let replace;
    const delay = new Promise(resolve => { replace = resolve; });
    await page.evaluate(async file => (await caches.open("sailor")).delete(file), files[0]);
    await page.route("**/" + files[0], async route => { await delay; await route.continue(); });
    const requested = page.waitForRequest("**/" + files[0]);
    await page.keyboard.down("m");
    await requested;
    await page.keyboard.up("m");
    assert.deepEqual(await page.evaluate(() => window.resident), [dynamic]);
    replace();
    await wait(files[0]);
    await page.waitForFunction(name => window.meshHistory?.[0] === name && window.validMotion === 1, files[0]);
    assert.deepEqual(await page.evaluate(() => window.meshHistory), [files[0], 0]);
    assert.deepEqual(await page.evaluate(() => window.resident), [files[0]]);
    await page.keyboard.down("x");
    await page.waitForFunction(() => !window.resident.length);
    await page.keyboard.up("x");
    await move("1", 0);
    await wait(files[0]);
    await page.waitForFunction(names => names.every(name => window.retired.has(name)), [...files, dynamic]);
    console.log("Streamed full/near/far, verified mesh cancellation, retry, runtime replacement and GPU buffer retirement.");
}

// Use the engine's box with a two-joint skin. Its object transform remains
// fixed while the second bone translates relative to a nonzero bind pose.
function publishAnimated(scene) {
    const content = join(workspace, "Content");
    const model = "11929C18-DFDD-40A0-BDD8-50F05412345A";
    const clip = "11929C18-DFDD-40A0-BDD8-50F05412345B";
    const mesh = JSON.parse(readFileSync(join(engine, "Content/Models/PhysicsBox/PhysicsBox.gltf")));
    const primitive = mesh.meshes[0].primitives[0];
    function attribute(array, type, width) {
        const bytes = Buffer.from(array.buffer);
        const uri = "data:application/octet-stream;base64," + bytes.toString("base64");
        const buffer = mesh.buffers.push({ byteLength: bytes.length, uri }) - 1;
        const bufferView = mesh.bufferViews.push({ buffer, byteLength: bytes.length }) - 1;
        return mesh.accessors.push({ bufferView, type, count: array.length / width,
            componentType: array instanceof Float32Array ? 5126 : 5121 }) - 1;
    }
    const count = mesh.accessors[primitive.attributes.POSITION].count;
    primitive.attributes.JOINTS_0 = attribute(new Uint8Array(count * 4).fill(1), "VEC4", 4);
    primitive.attributes.WEIGHTS_0 = attribute(new Float32Array(count * 4).fill(.25), "VEC4", 4);
    const identity = [1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1];
    const matrices = new Float32Array([...identity, ...identity]);
    matrices[28] = -2;
    mesh.nodes = [{ mesh: 0, skin: 0 }, { children: [2] }, { translation: [2,0,0] }];
    mesh.scenes = [{ nodes: [0,1] }];
    mesh.skins = [{ joints: [1,2], inverseBindMatrices: attribute(matrices, "MAT4", 16) }];
    mesh.animations = [{ channels: [{ sampler: 0, target: { node: 2, path: "translation" } }],
        samplers: [{ input: attribute(new Float32Array([0,1]), "SCALAR", 1),
            output: attribute(new Float32Array([2,0,0, 3,0,0]), "VEC3", 3) }] }];
    writeFileSync(join(content, "Skinned.gltf"), JSON.stringify(mesh));
    writeFileSync(join(content, "Skinned.gltf.asset"), stringify({ assetInfoType: "Sailor::ModelAssetInfo",
        filename: "Skinned.gltf", fileId: model, animations: [clip], materials: ["607948CB-4F49-4EF8-8B49-57E350DB38B1"] }));
    writeFileSync(join(content, "Skinned.anim.asset"), stringify({ assetInfoType: "Sailor::AnimationAssetInfo",
        filename: "Skinned.gltf", fileId: clip, animationIndex: 0, skinIndex: 0 }));
    const dormant = "21929C18-DFDD-40A0-BDD8-50F05412345A";
    const dormantClip = "21929C18-DFDD-40A0-BDD8-50F05412345B";
    writeFileSync(join(content, "Dormant.gltf"), JSON.stringify(mesh));
    writeFileSync(join(content, "Dormant.gltf.asset"), stringify({ assetInfoType: "Sailor::ModelAssetInfo",
        filename: "Dormant.gltf", fileId: dormant, animations: [dormantClip], materials: ["607948CB-4F49-4EF8-8B49-57E350DB38B1"] }));
    writeFileSync(join(content, "Dormant.anim.asset"), stringify({ assetInfoType: "Sailor::AnimationAssetInfo",
        filename: "Dormant.gltf", fileId: dormantClip, animationIndex: 0, skinIndex: 0 }));
    const world = parse(readFileSync(join(fixture, "Content/Probe.world"), "utf8"));
    const [renderer, animator] = world.prefabs[1].components;
    renderer.overrideProperties.model = model;
    delete renderer.overrideProperties.overrideMaterials;
    animator.typename = "Sailor::AnimatorComponent";
    animator.overrideProperties.animation = clip;
    for (const [i, lightType] of ["Directional", "Spot", "Point", "Point", "Point"].entries())
    {
        const prefix = String(i < 3 ? i + 1 : i + 3);
        const instanceId = prefix + "5AB6AB755A55258BFFD";
        world.prefabs.push({ gameObjects: [{ ...world.prefabs[0].gameObjects[0], instanceId, name: lightType }],
            components: [{ typename: "Sailor::LightComponent", overrideProperties: {
                instanceId: prefix + "D5D86376D9458238088D8CF80BA0E61_" + instanceId, lightType, shadowType: i === 0 ? "EVSM" : "PCF" } }] });
    }
    // Its 100 m range includes the camera, but the cone starts behind the
    // eye and points away. It should not displace a visible light in the atlas.
    const away = "55AB6AB755A55258BFFD";
    world.prefabs.push({
        gameObjects: [{ ...world.prefabs[0].gameObjects[0], instanceId: away, name: "Away",
            position: [0,0,63,1], rotation: [0,1,0,0] }],
        components: [{ typename: "Sailor::LightComponent", overrideProperties: {
            instanceId: "5D5D86376D9458238088D8CF80BA0E61_" + away,
            lightType: "Spot", radius: 100, cutOff: [10,20], shadowType: "PCF" } }]
    });
    const heightId = "11929C18-DFDD-40A0-BDD8-50F05412345C";
    writeFileSync(join(content, "LinearHeight.png"), linearHeights);
    writeFileSync(join(content, "LinearHeight.png.asset"), stringify({
        assetInfoType: "Sailor::TextureAssetInfo", filename: "LinearHeight.png",
        fileId: heightId, format: "R32G32B32A32_SFLOAT"
    }));
    const terrainId = "45AB6AB755A55258BFFD";
    world.prefabs.push({
        gameObjects: [{ ...world.prefabs[0].gameObjects[0], instanceId: terrainId, name: "Terrain", position: [0,-2,0,1] }],
        components: [{ typename: "Sailor::LandscapeComponent", overrideProperties: {
            instanceId: "4D5D86376D9458238088D8CF80BA0E61_" + terrainId,
            chunksX: 2, chunksZ: 2, chunkSize: 4, chunkResolution: 8, heightScale: .25, lodDistances: [4,8],
            heightmapTexture: heightId,
            materialMasks: ["D6731B68-EFC1-43F7-AD03-AF253166BAD2"],
            layerTextures: ["D6731B68-EFC1-43F7-AD03-AF253166BAD2"]
        } }]
    });
    const camera = world.prefabs[0];
    const { fileId: alternate } = parse(readFileSync(join(engine, "Content/Web.renderer.asset"), "utf8"));
    camera.gameObjects[0].components = [0, 1];
    camera.components.push({ typename: "WebProbe::RendererSwitch", overrideProperties: {
        instanceId: "C48DF5044E494DC79C24979D4527C314_" + camera.gameObjects[0].instanceId, alternate
    } });
    writeFileSync(scene, stringify(world));
    writeFileSync(join(workspace, "ProjectSettings.yaml"), stringify({ graphics: { defaultQuality: "High", presets: {
        Low: { resolutionFactor: 0.5, msaaSamples: 1, cloudsResolutionMultiplier: 0.25 },
        High: { msaaSamples: 2, contactShadows: { strength: 0.72, steps: 7 }, cloudsDithering: true, cacheSkyEnvironmentMaps: true, shadowCascadeCount: 4, shadowCascadeResolutions: [1024,512,512,256] } } } }));
    const graph = join(content, "DefaultRenderer.renderer");
    const pipeline = parse(readFileSync(join(engine, "Content/DefaultRenderer.renderer"), "utf8"));
    const { frame } = pipeline;
    frame.splice(frame.findIndex(p => p.name === "TAA"), 0, {
        name: "ExperimentalParticles",
        renderTargets: [{ color: "Main" }, { depthStencil: "DepthBuffer" }],
        string: [{ particlesData: "Trace.yaml" }, { particleModel: "Experimental/MeshParticles/Particle.gltf" },
            { particleShadowMaterial: "Experimental/MeshParticles/ParticleShadow.mat" }]
    });
    const output = frame.findIndex(p => p.name === "Blit" && p.renderTargets.some(r => r.dst === "EditorOutput"));
    frame[output] = { name: "DebugView", string: [{ shader: "Shaders/Debug.shader" }],
        renderTargets: [...frame[output].renderTargets, { linearDepth: "LinearDepth" }] };
    writeFileSync(graph, stringify(pipeline));
    const trace = join(content, "Trace.dat");
    writeFileSync(join(content, "Trace.yaml"), stringify({ screenW: 640, screenH: 360, n: 1, fps: 10,
        frames: 2, traceFrames: 3, traceDecay: .6 }));
    const data = new Float32Array([1, .1, .2, 0, -1, 1, -3, 1, 1, 0, 0, 1, 0, 1, -3, 1, 0, 1, 0, 1]);
    writeFileSync(trace, data);
    publish("incomplete-particles", /Invalid particle frame data/);
    writeFileSync(trace, new Float32Array([...data, ...data]));
    const site = publish("animated");
    const files = JSON.parse(readFileSync(join(site, "files.json"), "utf8"));
    const { assets } = parse(readFileSync(join(site, "assets.yaml"), "utf8"));
    const web = parse(files["Web.renderer"].text);
    assert.ok(web.frame.find(p => p.name === "Sky").string.some(o => String(o.SunShafts) === "false"));
    const effects = web.frame.filter(p => p.name === "PostProcess").map(p => p.tag);
    assert.deepEqual(effects, ["HBAO", "HBAOBlurHorizontal", "HBAOBlurVertical", "HBAOUpsample", "SSLR", "SSLRReconstruct", "SSLRComposite", "Tonemapping"]);
    assert.equal(web.frame.some(p => ["TAA", "MotionBlur", "EyeAdaptation", "Bloom", "AtmosphericFog"].includes(p.name)), false);
    const character = assets[model.toLowerCase()];
    assert.equal(character.parts, undefined);
    assert.ok(Object.values(assets).some(a => a.skinnedProgram));
    assert.equal(files["Skinned.gltf.glb"], character.file);
    const inactive = assets[dormant.toLowerCase()];
    assert.deepEqual(files["Dormant.gltf.glb"], { model: inactive.file });
    const glb = readFileSync(join(site, character.file));
    assert.equal(glb.readUInt32LE(0), 0x46546c67);
    const gltf = JSON.parse(glb.subarray(20, 20 + glb.readUInt32LE(12)));
    assert.equal(gltf.buffers.length, 1);
    assert.equal(gltf.buffers[0].uri, undefined);
    assert.deepEqual(gltf.skins, mesh.skins);
    assert.deepEqual(gltf.animations, mesh.animations);
    // The particle node resolves its model and materials through the asset registry.
    assert.ok(!("particles" in files));
    for (const name of ["Particle.gltf", "Particle.mat", "ParticleShadow.mat"])
    {
        assert.ok(Object.values(assets).some(entry => entry.path === "Experimental/MeshParticles/" + name));
    }
    assert.ok(!files["Skinned.gltf"]);
    rmSync(graph);
    rmSync(trace);
    rmSync(join(content, "Trace.yaml"));
    rmSync(join(workspace, "ProjectSettings.yaml"));
    const removed = mesh.skins[0].joints.pop();
    writeFileSync(join(content, "Skinned.gltf"), JSON.stringify(mesh));
    publish("bad-skin", /Invalid inverse bind matrices/);
    mesh.skins[0].joints.push(removed);
    writeFileSync(join(content, "Skinned.gltf"), JSON.stringify(mesh));
    return site;
}

async function verifyShaderCatalog(page) {
    const installed = join(build, "vcpkg_installed");
    const tools = readdirSync(installed).map(name => join(installed, name, "tools"))
        .find(path => existsSync(join(path, "naga-wasm")));
    assert.ok(tools);
    const shaders = join(engine, "Content", "Shaders");
    const jobs = {};
    for (const name of readdirSync(shaders).filter(name => name.endsWith(".shader")))
    {
        const source = parse(readFileSync(join(shaders, name), "utf8"));
        const includes = (source.includes ?? []).map(path => readFileSync(join(engine, "Content", path), "utf8"));
        // Baseline plus each independent keyword. A material with multiple defines
        // is checked by the exporter with its actual combined permutation.
        for (const keyword of ["", ...source.defines ?? []])
        {
            const id = (name + " " + keyword).trim();
            const stages = {};
            for (const [stage, field] of Object.entries({ vert: "Vertex", frag: "Fragment", comp: "Compute" }))
            {
                if (source["glsl" + field])
                {
                    stages[stage] = [source.glslCommon, "#define SAILOR_WEBGPU", keyword && "#define " + keyword,
                        "#define " + field.toUpperCase(), ...includes, source["glsl" + field]].join("\n");
                }
            }
            assert.ok(Object.keys(stages).length, id);
            jobs[id] = { name: id, stages };
        }
    }
    const inputs = ["sceneDepthSampler", "surfaceSampler", "colorSampler", "reflectionSampler", "fallbackSampler"];
    for (const job of Object.values(jobs).filter(job => job.name.startsWith("SSLR.shader")))
    {
        job.inputs = inputs;
    }
    const compiled = await compileShaders(tools, jobs, () => {});
    // The depth and forward passes must agree at subpixel precision on moving meshes.
    for (const shader of ["DepthOnly.shader", "Standard_glTF.shader", "Unlit.shader", "Simple.shader"])
    {
        assert.ok(compiled.programs[shader], shader);
        for (const program of Object.values(compiled.programs).filter(p => p.name.startsWith(shader)))
        {
            assert.match(program.vert.code, /@builtin\(position\)\s+@invariant\b/, program.name);
        }
    }
    // The color sampler travels through the trace helper, while surface is read directly.
    const trace = compiled.programs["SSLR.shader"].frag.bindings;
    for (const name of ["colorSampler", "surfaceSampler"])
    {
        const binding = trace.find(resource => resource.name === name);
        assert.ok(binding && trace.some(s => s.kind === "sampler" && s.name === "sailorSampler_" + name &&
            s.group === binding.group && s.slot === binding.slot + 32), name);
    }
    assert.ok(!trace.some(s => s.name === "sailorLinear"));
    const count = await page.evaluate(async ({ programs, requiredLimits }) => {
        const adapter = await navigator.gpu.requestAdapter();
        const device = await adapter.requestDevice({ requiredLimits });
        // Superset of Sailor mesh attributes including optional bone indices and weights.
        const buffers = [{ arrayStride: 104, attributes: [3, 3, 2, 4, 3, 3, 4, 4].map((size, i) => ({
            shaderLocation: i, offset: [8, 20, 0, 56, 32, 44, 72, 88][i],
            format: (i === 6 ? "uint32x" : "float32x") + size
        })) }];
        let stages = 0;
        for (const { name, vert, frag, comp } of Object.values(programs))
        {
            const modules = [];
            for (const stage of [vert, frag, comp].filter(Boolean))
            {
                const module = device.createShaderModule({ label: name, code: stage.code });
                const { messages } = await module.getCompilationInfo();
                const error = messages.find(message => message.type === "error");
                if (error)
                {
                    throw new Error(name + " " + error.message);
                }
                if (stage === comp)
                {
                    await device.createComputePipelineAsync({ layout: "auto", compute: { module } });
                }
                else
                {
                    modules.push(module);
                }
                stages++;
            }
            if (!vert)
            {
                continue;
            }
            // Linking also validates the varying interface, target formats,
            // shader-stage visibility and the adapter's per-stage limits.
            const count = Math.max(-1, ...frag.interfaceSlots) + 1;
            const format = frag.code.includes("-> @location(0) f32") ? "r16float" : "rgba16float";
            const targets = Array.from({ length: count }, (_, i) => frag.interfaceSlots.includes(i) ? { format } : null);
            await device.createRenderPipelineAsync({ label: name, layout: "auto", vertex: { module: modules[0], buffers },
                fragment: { module: modules[1], targets }, depthStencil: { format: "depth32float",
                    depthWriteEnabled: true, depthCompare: "greater-equal" } }).catch(error => {
                throw new Error(name + " failed to link. " + error.message);
            });
        }
        device.destroy();
        return stages;
    }, compiled);
    console.log(Object.keys(jobs).length + " engine pipelines, " + count + " WebGPU stages");
}

async function pointerCoordinates(page) {
    if (process.platform !== "darwin" || page.context().browser().browserType().name() !== "webkit")
    {
        return (x, y) => [x, y];
    }
    // Headless WebKit can apply the Mac's display scale around the offscreen
    // window origin. Measure the transform so native events still hit the canvas.
    await page.evaluate(() => {
        window.positions = [];
        const record = event => {
            window.positions.push([event.clientX, event.clientY]);
            event.stopPropagation();
            if (window.positions.length === 2)
            {
                window.removeEventListener("pointerdown", record, true);
            }
        };
        window.addEventListener("pointerdown", record, true);
    });
    await page.mouse.click(0, 0);
    await page.mouse.click(300, 300);
    const [[x0, y0], [x1, y1]] = await page.evaluate(() => window.positions);
    return (x, y) => [(x - x0) * 300 / (x1 - x0), (y - y0) * 300 / (y1 - y0)];
}

// Observe actual RHI commands. EmDawn passes byte ranges of the Wasm heap.
function observeGpu(channel) {
    const views = new WeakMap(), meshes = new Set(), landscape = new WeakSet(), uploads = new WeakMap();
    const vertexHeights = new WeakMap();
    window.heightSamples = [];
    window.framesUploaded = window.chunks = 0;
    window.resident = [];
    window.passes = [];
    window.samples = {};
    window.pipelines = new Set();
    function observe(type, method, inspect) {
        const original = type.prototype[method];
        type.prototype[method] = function (...args) {
            const result = Reflect.apply(original, this, args);
            inspect(this, result, ...args);
            return result;
        };
    }
    if (channel === "stream")
    {
        window.retired = new Set();
        observe(GPUBuffer, "destroy", buffer => window.retired.add(buffer.label));
    }
    observe(GPUTexture, "createView", (texture, view, descriptor) => {
        views.set(view, texture);
        if (descriptor?.dimension === "2d-array" && texture.width === 4096)
        {
            window.atlasPages = texture.depthOrArrayLayers;
        }
    });
    if (channel === 0)
    {
        window.encoders = window.mipGroups = 0;
        observe(GPUDevice, "createCommandEncoder", () => ++window.encoders);
        observe(GPUQueue, "submit", (_, result, buffers) => window.encoders -= buffers.length);
        observe(GPUDevice, "createBindGroup", (device, _, group) => {
            for (const entry of group.entries)
            {
                const texture = views.get(entry.resource);
                if (texture?.label === "Secondary" && group.entries.length === 2)
                {
                    ++window.mipGroups;
                }
                if (texture?.label === "g_brdfSampler")
                {
                    window.brdf = { device, texture };
                }
            }
        });
        // Emulate an adapter that can only draw nonzero firstInstance directly.
        const request = GPUAdapter.prototype.requestDevice;
        GPUAdapter.prototype.requestDevice = function (options = {}) {
            const requiredFeatures = (options.requiredFeatures ?? []).filter(name => name !== "indirect-first-instance");
            return request.call(this, { ...options, requiredFeatures });
        };
    }
    observe(GPURenderPassEncoder, "drawIndexedIndirect", () => window.usedIndirect = true);
    if (channel === "animation")
    {
        window.taaSamples = new Set();
        const histories = new WeakMap();
        observe(GPUDevice, "createBindGroup", (device, group, descriptor) => {
            window.testDevice = device;
            histories.set(group, descriptor.entries.map(entry => views.get(entry.resource)?.label));
        });
        observe(GPURenderPassEncoder, "setBindGroup", (pass, _, index, group) => {
            if (index !== 1 || !pass.label.endsWith("/TAA.shader")) return;
            const labels = histories.get(group);
            if (labels.includes("TAA Previous Depth"))
            {
                window.taaSamples.add(labels.find(name => name?.startsWith("TAA Color")));
            }
        });
        // The temporary Web graph owns its fullscreen quad, even while the upload is pending.
        let quad;
        observe(GPURenderPassEncoder, "setVertexBuffer", (pass, _, slot, buffer) => {
            if (window.trackWebQuad && pass.label.endsWith("/HBAO.shader")) quad ??= buffer;
        });
        observe(GPUBuffer, "destroy", buffer => {
            if (buffer === quad) window.quadReleased = true;
        });
        observe(GPUAdapter, "requestDevice", adapter => {
            window.adapterIndirect = adapter.features.has("indirect-first-instance");
        });
        observe(GPUDevice, "createCommandEncoder", device => {
            window.canDrawIndirect = device.features.has("indirect-first-instance");
        });
        observe(GPURenderPassEncoder, "drawIndexed", (pass, _, indices) => {
            // A shadow tile can be allocated even when all the casters were rejected.
            if (pass.label.startsWith("Record Shadow Map Pass") && indices === 36)
            {
                window.boxCastsShadow = true;
            }
            if (pass.label.startsWith("DepthPrepass QueueTag:Opaque"))
            {
                window.directDepth = true;
            }
        });
    }
    if (channel === "mips")
    {
        window.boundMips = [];
        window.materialBinds = 0;
        const pairs = new WeakMap();
        observe(GPUDevice, "createBindGroup", (_, group, descriptor) => {
            const widths = descriptor.entries.map(entry => views.get(entry.resource)?.width).filter(Boolean);
            if (widths.length === 2)
            {
                pairs.set(group, widths);
            }
        });
        observe(GPURenderPassEncoder, "setBindGroup", (_, result, index, group) => {
            const widths = pairs.get(group);
            if (index === 3 && widths)
            {
                ++window.materialBinds;
            }
            const last = window.boundMips.at(-1);
            if (index === 3 && widths && (last?.[0] !== widths[0] || last?.[1] !== widths[1]))
            {
                window.boundMips.push(widths);
            }
        });
    }
    observe(GPUCanvasContext, "getCurrentTexture", () => {
        window.resident = [...meshes];
        meshes.clear();
        ++window.framesUploaded;
    });
    observe(GPURenderPassEncoder, "setVertexBuffer", (_, pass, slot, buffer) => {
        if (buffer.label === "11929c18dfdd40a0bdd850f05412345a.glb" && !window.skinUpload)
        {
            window.skinUpload = uploads.get(buffer);
        }
        if (buffer.label.endsWith(".glb"))
        {
            meshes.add(buffer.label);
        }
        if (buffer.label === "Landscape" && !landscape.has(buffer))
        {
            landscape.add(buffer);
            window.heightSamples.push(...vertexHeights.get(buffer));
            ++window.chunks;
        }
    });
    for (const type of [GPURenderPassEncoder, GPUComputePassEncoder])
    {
        observe(type, "setPipeline", (_, pass, pipeline) => window.pipelines.add(pipeline.label));
    }
    observe(GPUCommandEncoder, "beginRenderPass", (_, pass, descriptor) => {
        const label = descriptor.label ?? "";
        if (label.startsWith("DepthPrepass QueueTag:Opaque"))
        {
            window.samples.depth = views.get(descriptor.depthStencilAttachment.view)?.sampleCount;
        }
        const color = views.get(descriptor.colorAttachments[0]?.view);
        if (channel === "animation" && label === "LinearizeDepth") window.linearDepth = color;
        if (color?.label === "EditorOutput") window.outputFormat = color.format;
        if (label.startsWith("RenderScene QueueTag:Opaque"))
        {
            window.sceneFormat = color.format;
            window.samples.opaque = color.sampleCount;
            window.sceneSize = [color.width, color.height];
            (window.cameraSizes ??= new Set()).add(window.sceneSize.join("x"));
        }
        if (channel === 2 && window.framesUploaded === 1)
        {
            window.passes.push(label);
        }
    });
    observe(GPUQueue, "writeBuffer", (_, result, buffer, offset, source, start = 0, count) => {
        const unit = source.BYTES_PER_ELEMENT ?? 1;
        const bytes = count === undefined ? source.byteLength - start * unit : count * unit;
        const address = (source.byteOffset ?? 0) + start * unit;
        const data = new Float32Array(source.buffer ?? source, address, bytes / 4);
        if (channel === "animation" && buffer.usage & GPUBufferUsage.VERTEX && offset === 0)
        {
            // The first row of each terrain buffer spans 8 quads in the shared UV/P3/N3/T3/B3/C4 format.
            vertexHeights.set(buffer, [data[3], data[8 * 18 + 3]]);
        }
        const words = new Uint32Array(data.buffer, address, data.length);
        if (channel === "animation" && (buffer.usage & GPUBufferUsage.VERTEX) && (buffer.usage & GPUBufferUsage.INDEX))
        {
            // Check the actual data delivered to WebGPU, including the joint and weight fields.
            uploads.set(buffer, Array.from({ length: 24 }, (_, vertex) => {
                const first = vertex * 26 + 18;
                return [...words.slice(first, first + 4), ...data.slice(first + 4, first + 8)];
            }));
        }
        if (buffer.label === "frameData" && data.length >= 54 && offset === 0)
        {
            window.observer = data[48];
            window.viewport = Array.from(words.subarray(52, 54));
            window.projectionOffset = [data[24], data[25]];
        }
        if (channel === "probes" && buffer.label === "reflectionProbes" && offset === 0)
        {
            // Two 48-byte probe records. textureIndices.z is set after filtering completes.
            window.probesReady = words[10] === 1 && words[22] === 1;
        }
        if (buffer.label === "bones" && data.length === 32)
        {
            window.firstJoint ??= data[28];
            window.joint = data[28];
        }
        if (buffer.label === "shadowAtlasTiles")
        {
            window.tiles = words.length;
            window.lastPage = Math.max(...Array.from(words, tile => tile >>> 15));
        }
        if (buffer.label === "shadowIndices")
        {
            window.shadowSlots = Array.from(words, slot => slot & 0x7fffffff);
        }
        if (buffer.label !== "data" || buffer.size % 192 || data.length % 48)
        {
            return;
        }
        for (let i = 0; i < data.length; i += 48)
        {
            if (data[i + 15] !== 1)
            {
                continue;
            }
            const [x, y, z] = data.subarray(i + 12, i + 15);
            if (x === 0 && y === 0 && z === 0)
            {
                window.rotation = data[i + 2];
            }
            if (channel === "stream" && x === 34 && z === 0)
            {
                const valid = words[i + 45];
                window.validMotion = valid;
                queueMicrotask(() => {
                    const current = meshes.values().next().value;
                    if (current && window.meshHistory?.[0] !== current)
                    {
                        window.meshHistory = [current, valid];
                    }
                });
            }
            if (channel === "physics")
            {
                if (y > 49 && window.initialHeight === undefined)
                {
                    window.initialHeight = y;
                    window.body = [x, z];
                }
                if (window.body && window.body[0] === x && window.body[1] === z)
                {
                    window.currentHeight = y;
                }
            }
        }
    });
}

// Treat intercepted test data as a new deployment with matching integrity metadata.
async function replaceAssets(page, directory, replacements) {
    const hashes = JSON.parse(readFileSync(join(directory, "hashes.json"), "utf8"));
    for (const [name, body] of Object.entries(replacements))
    {
        hashes[name] = "sha256-" + createHash("sha256").update(body).digest("base64");
        await page.route("**/" + name, route => route.fulfill({ body }), { times: 1 });
    }
    await page.route("**/hashes.json", route => route.fulfill({ json: hashes }), { times: 1 });
}

async function verifyMipBudget(page, directory, address) {
    // Two 512 RGBA8 mip chains take 2.67 MiB. At 2 MiB one must shrink,
    // and with a 1 MiB low watermark both must shrink to 256.
    const files = JSON.parse(readFileSync(join(directory, "files.json")));
    const levels = [512, 256, 128, 64];
    const pixels = await page.evaluate(levels => {
        const canvas = document.createElement("canvas");
        return levels.map(size => {
            canvas.width = canvas.height = size;
            const ctx = canvas.getContext("2d");
            ctx.fillStyle = "#0f0f0f";
            ctx.fillRect(0, 0, size, size);
            return canvas.toDataURL().split(",")[1];
        });
    }, [...levels, 96]);
    const catalog = parse(readFileSync(join(directory, "assets.yaml"), "utf8"));
    const settings = parse(readFileSync(join(directory, "ProjectSettings.yaml"), "utf8"));
    const material = parse(files["Probe.mat"].text);
    const entries = Object.values(catalog.assets);
    const small = entries.find(a => a.path === "Textures/DitherPattern.png").file;
    for (const entry of entries.filter(a => a.type === "texture"))
    {
        entry.file = small;
    }
    const requested = [];
    const { promise, resolve } = Promise.withResolvers();
    // Keep the material FileIds observed by the game. Pin separate graph textures.
    const graph = parse(files["DefaultRenderer.renderer"].text);
    for (const [i, name] of ["baseColorSampler", "detailSampler"].entries())
    {
        const texture = catalog.assets[material.samplers[name].replace(/[{}]/g, "").toLowerCase()];
        const uid = "6485a3de-16e7-425a-a388-5446e133bbb" + i;
        const pinned = structuredClone(texture);
        pinned.path = "Graph" + i + ".png";
        Object.assign(pinned.metadata, { fileId: uid, filename: pinned.path });
        catalog.assets[uid] = pinned;
        for (const sampler of graph.samplers.filter(s => s.path === texture.path))
        {
            sampler.path = pinned.path;
        }
        texture.metadata.bShouldGenerateMips = true;
        Object.assign(texture, { file: "test-" + i + "-512.png", width: 512, height: 512,
            levels: levels.map(width => "test-" + i + "-" + width + ".png") });
    }
    files["DefaultRenderer.renderer"].text = stringify(graph);
    await page.route("**/test-*.png", async route => {
        const size = Number(/-(\d+)\.png$/.exec(route.request().url())[1]);
        requested.push(size);
        if (size === 128)
        {
            await promise;
        }
        await route.fulfill({ contentType: "image/png", body: Buffer.from(pixels[levels.indexOf(size)], "base64") });
    });
    // At a distance of 3 m a 2 m radius requests the top mip at this resolution.
    const box = entries.find(entry => entry.type === "model").metadata;
    box.unitScale = 4;
    const uid = "10b696b5-bfb6-4c05-a7c6-f1cae2930ec1";
    const entry = structuredClone(catalog.assets[material.samplers.detailSampler.replace(/[{}]/g, "").toLowerCase()]);
    Object.assign(entry.metadata, { fileId: uid, filename: "Delayed.png" });
    catalog.assets[uid] = { ...entry, path: "Textures/Delayed.png", file: "replacement.png",
        levels: ["replacement.png"], width: 96, height: 96 };
    const delayed = structuredClone(entries.find(a => a.path === "Probe.mat"));
    const id = "06acd7c9-0df1-4dc2-a07b-ff55675124d2";
    Object.assign(delayed.metadata, { fileId: id, filename: "Delayed.mat" });
    catalog.assets[id] = { ...delayed, path: "Delayed.mat" };
    files["Delayed.mat"] = { text: stringify({ ...material, samplers: { detailSampler: uid } }) };
    const pause = Promise.withResolvers();
    await page.route("**/replacement.png", async route => {
        await pause.promise;
        await route.fulfill({ contentType: "image/png", body: Buffer.from(pixels.at(-1), "base64") });
    });
    const profile = settings.graphics.presets[settings.graphics.defaultQuality];
    profile.textureStreamingBudgetMiB = 2;
    profile.textureStreamingHysteresisMiB = 1;
    const publishSettings = () => replaceAssets(page, directory, { "assets.yaml": stringify(catalog),
        "files.json": JSON.stringify(files), "ProjectSettings.yaml": stringify(settings) });
    await publishSettings();
    await page.setViewportSize({ width: 960, height: 540 });
    await page.goto(address);
    await page.waitForFunction(() => (window.boundMips?.length && window.framesUploaded > 4) ||
        document.querySelector("progress").hidden);
    assert.ok(await page.evaluate(() => window.boundMips?.length), await page.locator("body").innerText());
    assert.deepEqual(requested.slice(0, 2), [64, 64]);
    assert.ok(requested.includes(128));
    assert.deepEqual(await page.evaluate(() => window.boundMips), [[64, 64]]);
    resolve();
    await page.waitForFunction(() => window.boundMips.some(pair => Math.min(...pair) === 256));
    const frame = await page.evaluate(() => window.framesUploaded);
    await page.waitForFunction(frame => window.framesUploaded > frame + 12, frame);
    assert.ok(!requested.includes(512));
    const transitions = await page.evaluate(() => window.boundMips);
    assert.deepEqual(transitions.at(-1), [256, 256]);
    assert.ok(transitions.every(pair => pair.every(width => width >= 64)));
    await page.keyboard.down("t");
    await page.waitForFunction(() => window.boundMips.at(-1).includes(512));
    await page.keyboard.up("t");
    assert.equal(requested.filter(size => size === 512).length, 1);
    assert.ok((await page.evaluate(() => window.boundMips)).every(pair => Math.min(...pair) >= 64));
    delete profile.textureStreamingHysteresisMiB;
    requested.length = 0;
    await publishSettings();
    await page.reload();
    await page.waitForFunction(() => window.boundMips?.some(pair => pair.includes(512)));
    assert.deepEqual(await page.evaluate(() => window.boundMips.at(-1).sort((a, b) => a - b)), [256, 512]);
    assert.equal(requested.filter(size => size === 512).length, 1);
    // A surface extending beyond the viewport still needs its full texture.
    box.unitScale = 24;
    profile.textureStreamingBudgetMiB = 4;
    await page.setViewportSize({ width: 192, height: 128 });
    await publishSettings();
    await page.reload();
    await page.waitForFunction(() => window.boundMips?.some(pair => Math.min(...pair) === 512));
    assert.ok(await page.evaluate(() => Math.max(...window.sceneSize) < 256));
    // Leave enough headroom to test an explicit sampler edit independently of budget demotions.
    const loading = page.waitForRequest("**/replacement.png");
    await page.keyboard.down("i");
    await loading;
    const before = await page.evaluate(() => [window.materialBinds, window.boundMips.length]);
    await page.waitForFunction(n => window.materialBinds >= n + 5, before[0]);
    assert.equal(await page.evaluate(() => window.boundMips.length), before[1]);
    pause.resolve();
    await page.waitForFunction(() => window.boundMips.at(-1).includes(96));
    await page.keyboard.up("i");
    await page.waitForFunction(() => Math.min(...window.boundMips.at(-1)) === 512);
    assert.ok((await page.evaluate(() => window.boundMips)).every(pair => Math.min(...pair) >= 64));
    console.log("Kept drawing with the previous sampler through a delayed edit and restored it.");
    console.log("Verified delayed mip previews, direct promotion, the 2 MiB budget with and without hysteresis, and full detail on a clipped surface.");
}

// The native 440 Hz fixture runs through the actual mixer. Mute after sampling.
function observeAudio() {
    const connect = AudioNode.prototype.connect;
    AudioNode.prototype.connect = function(destination, ...args) {
        const ctx = this.context;
        if (destination !== ctx.destination)
        {
            return connect.call(this, destination, ...args);
        }
        const analyser = ctx.createAnalyser();
        analyser.fftSize = 4096;
        analyser.smoothingTimeConstant = 0;
        const gain = ctx.createGain();
        gain.gain.value = 0;
        connect.call(analyser, gain);
        connect.call(gain, destination);
        const bins = new Float32Array(analyser.frequencyBinCount);
        window.audioContext = ctx;
        window.tone = () => {
            analyser.getFloatFrequencyData(bins);
            const peak = Math.max(...bins);
            return peak < -95 ? 0 : bins.indexOf(peak) * ctx.sampleRate / analyser.fftSize;
        };
        return connect.call(this, analyser, ...args);
    };
}

async function verifyAudio(page) {
    await page.mouse.click(100, 100);
    await page.waitForFunction(() => Math.abs(window.tone?.() - 440) < 14);
    for (const hidden of [true, false])
    {
        await page.evaluate(value => {
            Object.defineProperty(document, "hidden", { value, configurable: true });
            document.dispatchEvent(new Event("visibilitychange"));
            delete document.hidden;
        }, hidden);
        await page.waitForFunction(state => window.audioContext.state === state, hidden ? "suspended" : "running");
    }
    await page.waitForFunction(() => Math.abs(window.tone() - 440) < 14);
    await page.keyboard.down("k");
    await page.waitForFunction(() => window.tone() === 0);
    await page.keyboard.up("k");
    await page.keyboard.down("p");
    await page.waitForFunction(() => Math.abs(window.tone() - 660) < 14);
    await page.keyboard.up("p");
    await page.keyboard.down("x");
    await page.waitForFunction(() => window.audioContext.state === "closed");
    console.log("The native audio fixture played 440 Hz, stopped, played 660 Hz and closed the device.");
}

async function verify(browser, directory, channel, expectedSizes) {
    const preview = spawn("dotnet", [cli, "--preview", directory], { stdio: ["ignore", "pipe", "inherit"] });
    const exit = once(preview, "exit");
    const page = await browser.newPage({ viewport: { width: 640, height: 360 }, deviceScaleFactor: channel === 0 ? 2 : 1 });
    try
    {
        const errors = [];
        await page.addInitScript(observeGpu, channel ?? "physics");
        if (channel === "audio")
        {
            await page.addInitScript(observeAudio);
        }
        if (channel === 0)
        {
            await page.addInitScript(() => {
                HTMLCanvasElement.prototype.requestPointerLock = async () => {
                    throw new DOMException("Pointer lock requires a user gesture.", "NotAllowedError");
                };
            });
        }
        page.on("console", message => {
            if (message.type() === "error")
            {
                errors.push(message.text());
            }
        });
        page.on("pageerror", error => errors.push(error.message));
        const lines = createInterface({ input: preview.stdout });
        const [line] = await Promise.race([once(lines, "line"), exit]);
        const address = /http:\/\/127\.0\.0\.1:\d+\//.exec(line)?.[0];
        assert.ok(address, "The build preview could not start.");
        if (channel === "mips")
        {
            await verifyMipBudget(page, directory, address);
            assert.deepEqual(errors, []);
            return;
        }
        if (channel === "stream")
        {
            // Start outside the full-detail radius. A delayed proxy must not hold the first frame.
            const files = JSON.parse(readFileSync(join(directory, "files.json"), "utf8"));
            const manifest = parse(files["chunks.yaml"].text);
            manifest.chunks[0].min[0] = manifest.chunks[0].max[0] = 15;
            files["chunks.yaml"].text = stringify(manifest);
            await replaceAssets(page, directory, { "files.json": JSON.stringify(files) });
            const proxy = "**/50966f0059a94a28bee345b72335cc66.world";
            const delayed = Promise.withResolvers();
            await page.route(proxy, async route => { await delayed.promise; await route.continue(); }, { times: 1 });
            const pending = page.waitForRequest(proxy);
            await page.goto(address);
            await pending;
            try
            {
                await page.locator("#loading").waitFor({ state: "hidden" });
            }
            finally
            {
                delayed.resolve();
            }
            await page.waitForFunction(() => window.resident.length > 0);
            assert.deepEqual(errors, []);

            // Restore a cold cache so cancellation below still exercises the network.
            await page.evaluate(() => caches.delete("sailor"));
            const first = "**/50966f0059a94a28bee345b72335cc65.world";
            const held = Promise.withResolvers();
            await page.route(first, async route => { await held.promise; await route.continue(); }, { times: 1 });
            const requested = page.waitForRequest(first);
            await page.goto(address);
            await requested;
            await page.evaluate(() => new Promise(done => requestAnimationFrame(() => requestAnimationFrame(done))));
            const loading = await page.locator("#loading").isVisible();
            held.resolve();
            assert.ok(loading, "The first frame must wait for the startup chunk.");
        }
        else
        {
            await page.goto(address);
        }
        await page.waitForFunction(() => document.querySelector("#loading").hidden || document.querySelector("progress").hidden);
        assert.deepEqual(errors, []);
        assert.ok(await page.locator("#loading").isHidden(), await page.locator("p").innerText());
        if (channel === "audio")
        {
            await verifyAudio(page);
            assert.deepEqual(errors, []);
            return;
        }
        if (channel === "stream")
        {
            await observeStreaming(page, directory);
            assert.deepEqual(errors, ["World streaming: road: chunk GPU upload failed"]);
            return;
        }
        if (channel === "animation")
        {
            await page.waitForFunction(() => window.joint > 0.15);
            assert.deepEqual(await page.evaluate(() => window.skinUpload),
                Array.from({ length: 24 }, () => [1, 1, 1, 1, .25, .25, .25, .25]));
            assert.equal(await page.evaluate(() => performance.getEntriesByType("resource")
                .filter(r => r.name.endsWith("11929c18dfdd40a0bdd850f05412345a.glb")).length), 1);
            assert.equal(await page.evaluate(() => performance.getEntriesByType("resource")
                .some(r => r.name.endsWith("21929c18dfdd40a0bdd850f05412345a.glb"))), false);
            const result = await page.evaluate(() => [window.firstJoint, window.tiles, window.rotation, window.chunks,
                window.pipelines.has("Blur.shader HORIZONTAL EVSM"), window.pipelines.has("ComputeLightCulling.shader"),
                window.samples.depth, window.samples.opaque]);
            // The shared shadow table reserves five directional slots even with four active cascades.
            assert.deepEqual(result, [0, 24, 0, 4, true, true, 4, 4]);
            const samples = await page.evaluate(() => window.heightSamples);
            const height = v => (Math.fround(v / 65535) * 2 - 1) * .25;
            assert.equal(Math.min(...samples), height(32768));
            assert.equal(Math.max(...samples), height(32769));
            // Opaque depth has CPU arguments. Only GPU-culled draws need an indirect buffer.
            const { directDepth, indirect, advertised, enabled, culling } = await page.evaluate(() => ({
                directDepth: window.directDepth, indirect: Boolean(window.usedIndirect),
                advertised: window.adapterIndirect, enabled: window.canDrawIndirect,
                culling: [...window.pipelines].some(name => name.startsWith("ComputeMeshCulling.shader"))
            }));
            assert.equal(directDepth, true);
            assert.equal(await page.evaluate(() => window.boxCastsShadow), true, "Skinned box missing from shadow draws");
            assert.equal(enabled, browser.browserType().name() !== "webkit" && advertised);
            assert.equal(culling, enabled);
            assert.equal(indirect, enabled);
            const particlePasses = await page.evaluate(() => [...window.pipelines].filter(name => name.includes("Particle")));
            assert.deepEqual(particlePasses.sort(), ["ComputeParticles.shader", "Particle.shader", "Particle.shader SHADOW_CASTER"]);
            const slots = await page.evaluate(() => window.shadowSlots);
            // Equidistant point lights can be allocated in any order. Each occupies six adjacent faces.
            assert.deepEqual(slots.slice(2, 5).sort((a, b) => a - b), [6, 12, 18]);
            assert.deepEqual([slots[0], slots[1], slots[5]], [0x7fffffff, 5, 0x7fffffff]);
            assert.deepEqual(await page.evaluate(() => [window.atlasPages, window.lastPage]), [2, 1]);
            // High requests 2x, which WebGPU rounds to 4x. Low must disable MSAA for both depth and color.
            const profile = () => page.evaluate(() => [window.samples.depth, window.samples.opaque, ...window.sceneSize]);
            // A draw can still look plausible if the sampled depth view only contains the clear value.
            const depthHasGeometry = () => page.evaluate(async () => {
                const device = window.testDevice, texture = window.linearDepth;
                const { width, height } = texture;
                const stride = Math.ceil(width / 64) * 64;
                const buffer = device.createBuffer({ size: height * stride * 4,
                    usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
                const encoder = device.createCommandEncoder();
                encoder.copyTextureToBuffer({ texture }, { buffer, bytesPerRow: stride * 4 }, { width, height });
                device.queue.submit([encoder.finish()]);
                await buffer.mapAsync(GPUMapMode.READ);
                const values = new Float32Array(buffer.getMappedRange());
                const geometry = values.some((depth, i) => i % stride < width &&
                    Number.isFinite(depth) && depth > 0 && Math.abs(depth - values[0]) > 0.01);
                buffer.destroy();
                return geometry && width === window.sceneSize[0] && height === window.sceneSize[1];
            });
            const high = await profile();
            assert.equal(await page.evaluate(() => window.pipelines.has("ContactShadows.shader") &&
                window.pipelines.has("HBAO.shader UPSAMPLE")), true);
            assert.equal(await depthHasGeometry(), true, "MSAA scene depth was lost before linearization");
            await page.waitForFunction(() => window.taaSamples.size === 2);
            assert.deepEqual(await page.evaluate(() => [...window.taaSamples].sort()), ["TAA Color A", "TAA Color B"]);
            assert.equal(await page.evaluate(() => window.projectionOffset.some(v => v !== 0)), true);
            await page.evaluate(() => window.pipelines.clear());
            await page.keyboard.down("t");
            await page.waitForFunction(() => window.pipelines.has("SSLR.shader COMPOSITE") &&
                window.pipelines.has("Tonemapping.shader AGX ENVIRONMENT_EXPOSURE") && window.shadowSlots.every(s => s === 0x7fffffff));
            // A busy device may skip a browser callback. Observe a rendered frame with the key released.
            await page.keyboard.up("t");
            assert.deepEqual(await profile(), [1, 1, high[2] / 2, high[3] / 2]);
            assert.equal(await depthHasGeometry(), true, "Single-sample depth was lost before linearization");
            assert.equal(await page.evaluate(() => window.projectionOffset.every(v => v === 0)), true);
            await page.evaluate(() => {
                window.trackWebQuad = true;
                window.pipelines.clear();
            });
            await page.waitForFunction(() => window.pipelines.has("SSLR.shader COMPOSITE"));
            assert.equal(await page.evaluate(() => window.pipelines.has("HBAO.shader UPSAMPLE") &&
                !window.pipelines.has("TAA.shader") && !window.pipelines.has("SunShafts.shader") && window.shadowSlots.every(s => s === 0x7fffffff)), true);
            await page.evaluate(() => window.pipelines.clear());
            await page.keyboard.down("t");
            await page.waitForFunction(() => window.shadowSlots[1] === 5 && window.pipelines.has("Particle.shader"));
            await page.keyboard.up("t");
            await page.waitForFunction(() => window.quadReleased);
            assert.deepEqual(await profile(), high);
            assert.equal(await page.evaluate(() => window.pipelines.has("TAA.shader")), true);
            assert.equal(await page.evaluate(() => window.shadowSlots.filter(s => s !== 0x7fffffff).length), 4);
            assert.deepEqual(errors, []);
            console.log(browser.browserType().name(), "Skinning, terrain, MSAA depth, light culling, four cascades, EVSM, two local shadow pages and live renderer and quality switching.");
            return;
        }
        if (channel === undefined)
        {
            await page.waitForFunction(() => window.initialHeight > 49 && Math.abs(window.currentHeight - 5) < .1);
            assert.deepEqual(errors, []);
            console.log(browser.browserType().name(), "Jolt box reached the floor.");
            return;
        }
        if (expectedSizes)
        {
            assert.deepEqual(await page.evaluate(() => [...window.cameraSizes].sort()), expectedSizes);
        }
        const present = () => page.evaluate(() => new Promise(resolve =>
            requestAnimationFrame(() => requestAnimationFrame(() => resolve()))));
        const sizes = () => page.evaluate(() => {
            const canvas = document.querySelector("canvas");
            return [[canvas.width, canvas.height], window.sceneSize, window.viewport];
        });
        if (channel === 0)
        {
            assert.equal(await page.evaluate(() => Boolean(window.usedIndirect) ||
                [...window.pipelines].some(name => name.startsWith("ComputeMeshCulling.shader"))), false);
            assert.deepEqual(await sizes(), [[1280, 720], [960, 540], [960, 540]]);
            assert.deepEqual(await page.evaluate(() => [window.sceneFormat, window.outputFormat]),
                ["rgba16float", "bgra8unorm-srgb"]);
            // Every view angle and roughness must have a positive, finite DFG scale.
            const missing = await page.evaluate(async () => {
                const { device, texture } = window.brdf;
                const { width, height } = texture;
                const bytesPerRow = width * 8;
                const buffer = device.createBuffer({ size: height * bytesPerRow,
                    usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
                const encoder = device.createCommandEncoder();
                encoder.copyTextureToBuffer({ texture }, { buffer, bytesPerRow }, { width, height });
                device.queue.submit([encoder.finish()]);
                await buffer.mapAsync(GPUMapMode.READ);
                const half = new Uint16Array(buffer.getMappedRange());
                let count = 0;
                for (let i = 0; i < half.length; i += 4)
                {
                    if (half[i] === 0 || half[i] >= 0x7c00) ++count;
                }
                buffer.destroy();
                return count;
            });
            assert.equal(missing, 0, "Invalid or unwritten BRDF texels");
            const groups = await page.evaluate(() => window.mipGroups);
            assert.ok(groups > 0);
            await present();
            assert.equal(await page.evaluate(() => window.mipGroups), groups, "Render-target mip views changed");
            assert.equal(await page.evaluate(() => window.encoders), 0, "Unsubmitted command buffers");
        }
        await page.setViewportSize({ width: 420, height: 520 });
        await page.waitForFunction(() => document.querySelector("canvas").height === 520 * devicePixelRatio);
        if (channel === "probes")
        {
            await page.waitForFunction(() => window.probesReady);
        }
        // The canvas backing store changes before the compositor presents the new frame.
        await present();
        const sample = async () => page.evaluate(async data => {
            const bitmap = await createImageBitmap(await (await fetch("data:image/png;base64," + data)).blob());
            const ctx = new OffscreenCanvas(bitmap.width, bitmap.height).getContext("2d");
            ctx.drawImage(bitmap, 0, 0);
            const pixel = (x, y) => Array.from(ctx.getImageData(x, y, 1, 1).data).slice(0, 3);
            const x = bitmap.width / 2, y = bitmap.height / 2;
            return [pixel(x - 10, y), pixel(x + 10, y), pixel(0, 0)];
        }, (await page.screenshot()).toString("base64"));
        const checkColor = async expected => {
            const pixels = await sample();
            for (const center of pixels.slice(0, 2))
            {
                assert.ok(center[expected] > 120 && center.every((v, i) => i === expected || v < center[expected] - 60), JSON.stringify(pixels));
            }
            return pixels;
        };
        const [left, right, corner] = await checkColor(channel === "probes" ? 1 : channel);
        assert.ok(corner.every(v => v > 10), "Default sky missing " + JSON.stringify(corner));
        if (channel === 2)
        {
            const order = () => page.evaluate(() => window.passes.filter(name =>
                /AtmosphericFog|TAA[.]shader|MotionBlur|DepthOfField|Tonemapping/.test(name)));
            const fog = "AtmosphericFog";
            const taa = "PostProcess:Shaders/TAA.shader";
            const motion = "PostProcess:Shaders/MotionBlur.shader";
            const film = ["PostProcess:Shaders/DepthOfField.shader", "PostProcess:Shaders/DepthOfField.shader",
                "PostProcess:Shaders/Tonemapping.shader"];
            assert.deepEqual(await order(), [fog, taa, motion, ...film]);
            // Move the same fog node past motion blur and its blit. Neither
            // the compiled shaders nor the runtime change between these runs.
            const files = JSON.parse(readFileSync(join(directory, "files.json"), "utf8"));
            const original = files["DefaultRenderer.renderer"];
            const renderer = parse(original.text);
            const { frame } = renderer;
            const [node] = frame.splice(frame.findIndex(p => p.name === fog), 1);
            frame.splice(frame.findIndex(p => p.name === "EyeAdaptation"), 0, node);
            original.text = stringify(renderer);
            await replaceAssets(page, directory, { "files.json": JSON.stringify(files) });
            // Unchanged scene data must survive the game restart without another download.
            const repeated = [];
            page.on("request", request => {
                if (request.url().endsWith("/scene.world")) repeated.push(request.url());
            });
            await page.reload();
            await page.waitForFunction(() => window.framesUploaded > 1 || document.querySelector("progress").hidden);
            assert.deepEqual(errors, []);
            assert.deepEqual(repeated, []);
            assert.deepEqual(await order(), [taa, motion, fog, ...film]);
        }
        assert.deepEqual(errors, []);
        console.log(browser.browserType().name(), "left/right RGB", left, right, "background RGB", corner);
        if (channel === 0)
        {
            assert.deepEqual(await sizes(), [[840, 1040], [436, 540], [436, 540]]);
            await page.keyboard.down("u");
            await present();
            await checkColor(2);
            await page.keyboard.up("u");
            await present();
            await checkColor(0);
            console.log(browser.browserType().name(), "Updated a loaded material from red to blue and back.");
            const position = await pointerCoordinates(page);
            await page.mouse.move(...position(220, 150));
            await page.mouse.down({ button: "right" });
            await present();
            assert.equal(await page.evaluate(() => window.rotation), 0);
            await page.mouse.move(...position(300, 150), { steps: 4 });
            await page.waitForFunction(() => Math.abs(window.rotation) > .1);
            await page.mouse.up({ button: "right" });
            await present();
            const dragged = await page.evaluate(() => window.rotation);
            await page.mouse.move(...position(370, 190), { steps: 4 });
            await present();
            assert.equal(await page.evaluate(() => window.rotation), dragged);
            console.log(browser.browserType().name(), "Capped scene, native UI and right drag without pointer lock.");
            const title = { clip: { x: 22, y: 17, width: 135, height: 17 } };
            const before = await page.screenshot(title);
            await page.mouse.click(...position(65, 107));
            await page.keyboard.type("Cube");
            await page.keyboard.press("Backspace");
            await page.mouse.click(...position(58, 55));
            await page.waitForFunction(before => Math.abs(window.rotation - before) > .1, dragged);
            assert.notDeepEqual(await page.screenshot(title), before);
            assert.deepEqual(errors, []);
            console.log(browser.browserType().name(), "C++ ImGui controls rotated the mesh after a HiDPI resize.");
            await verifyShaderCatalog(page);
        }
    }
    finally
    {
        if (preview.exitCode == null)
        {
            preview.kill("SIGINT");
        }
        await exit;
        await page.close();
    }
}

try
{
    cpSync(join(fixture, "Content"), join(workspace, "Content"), { recursive: true });
    cpSync(join(fixture, "Source"), join(workspace, "Source"), { recursive: true });
    cpSync(join(fixture, "workspace.sailor"), join(workspace, "workspace.sailor"));
    const original = readFileSync(source, "utf8");
    const settings = join(workspace, "ProjectSettings.yaml");
    const preset = { msaaSamples: 1, resolutionFactor: 1 };
    const webGPU = { maxResolution: { width: 960, height: 540 } };
    const desktop = stringify({ graphics: { defaultQuality: "High", presets: { High: preset } }, webGPU });
    writeFileSync(settings, desktop);
    const red = publish("red");
    const catalog = parse(readFileSync(join(red, "ProjectSettings.yaml"), "utf8"));
    assert.deepEqual(catalog.graphics.presets.High.maxResolution, webGPU.maxResolution);
    assert.equal(readFileSync(settings, "utf8"), desktop);
    rmSync(settings);
    // The glTF root rotates local +Y to world -Z. Offset the vertex before applying that matrix.
    // The front face must be 2.75 m away in both the depth and color passes.
    const graph = join(workspace, "Content/DefaultRenderer.renderer");
    const renderer = parse(readFileSync(join(engine, "Content/DefaultRenderer.renderer"), "utf8"));
    const { frame } = renderer;
    writeFileSync(graph, stringify({ ...renderer, frame: [...frame, { name: "UnregisteredTestPass" }] }));
    publish("unknown-pass", /Unsupported WebGPU frame graph node UnregisteredTestPass/);
    renderer.renderTargets.push({ name: "Contact", format: "R16_SFLOAT", width: "RenderWidth/2", height: "RenderHeight/2" });
    const opaque = frame.findIndex(pass => pass.name === "RenderScene");
    frame[opaque].renderTargets.push({ sceneDepth: "Contact" });
    frame.splice(opaque, 0, { name: "PostProcess", string: [{ shader: "Shaders/Blit.shader" }],
        renderTargets: [{ color: "Contact" }, { colorSampler: "LinearDepth" }] });
    const passes = stringify(renderer);
    const material = join(workspace, "Content/Probe.mat");
    const originalMaterial = readFileSync(material, "utf8");
    writeFileSync(material, originalMaterial + "\nbCustomDepthShader: true\n");
    writeFileSync(source, original.replace("tint.rgba", "tint.bgra")
        .replace("vec4(position, 1.0)", "vec4(position + vec3(0.0, 0.25, 0.0), 1.0)")
        .replace("    MaterialData m =", "    if (d > 0.99)\n    {\n      discard;\n    }\n    MaterialData m =")
        .replace("  struct MaterialData", "  layout(set=2, binding=3) uniform sampler2D g_sceneDepthSampler; struct MaterialData")
        .replace("if(base", "if(abs(texture(g_sceneDepthSampler, vec2(0.5)).r - 2.75) > 0.02 || base"));
    writeFileSync(graph, passes.replace("colorSampler", "badInput"));
    publish("missing-screen-input", /unsupported WebGPU resource colorSampler/);
    writeFileSync(graph, passes.replace("nearBlurSampler: FilmNearBlur", "nearBlurSampler: Missing"));
    publish("missing-film-input", /Unresolved screen input Missing/);
    writeFileSync(graph, passes);
    const blue = publish("blue");
    rmSync(graph);
    writeFileSync(material, originalMaterial);
    assert.deepEqual(readFileSync(join(red, "SailorWeb.wasm")), readFileSync(join(blue, "SailorWeb.wasm")));
    writeFileSync(source, original.replace("tint.rgba", "missing"));
    const errorLine = original.split("tint.rgba")[0].split("\n").length;
    publish("bad-shader", new RegExp("Probe\\.shader TINT \\(frag\\) failed.*Probe\\.shader:" + errorLine + ": error", "s"));
    writeFileSync(source, original.replace("  struct MaterialData", "  layout(set=1, binding=6) uniform Extra { vec4 value; } extra; struct MaterialData")
        .replace("tint.rgba", "tint.rgba + extra.value"));
    publish("unsupported-resource", /unsupported WebGPU resource extra/);
    writeFileSync(source, original);
    const scene = join(workspace, "Content/Probe.world");
    const cameraSite = publishCamera(scene, original);
    const probes = publishProbes(scene, original);
    const streamed = publishStreaming(scene);
    const animated = publishAnimated(scene);
    writeFileSync(scene, readFileSync(scene, "utf8").replace("Sailor::MeshRendererComponent", "Probe::Missing"));
    publish("bad-scene", /Unregistered component Probe::Missing/);
    const audioWorld = parse(readFileSync(join(engine, "Content/Tests/Audio/AudioPlayback.world"), "utf8"));
    const speaker = audioWorld.prefabs[1];
    speaker.gameObjects[0].components.push(speaker.components.length);
    speaker.components.push({ typename: "WebProbe::Sound", overrideProperties: { fileId: "NullFileId",
        instanceId: "139A0000000000000000000000000004_139A0000000000000002" } });
    writeFileSync(scene, stringify(audioWorld));
    const audio = publish("audio");
    cpSync(join(engine, "Content/Tests/Physics/PhysicsFallingBodies.world"), scene);
    const fallingBodies = publish("falling-bodies");
    const browser = process.env.WEBGPU_BROWSER === "webkit" ? await webkit.launch({ headless: true }) :
        await chromium.launch({ channel: "chromium", headless: true });
    try
    {
        await verify(browser, red, 0);
        await verify(browser, red, "mips");
        await verify(browser, blue, 2);
        await verify(browser, animated, "animation");
        await verify(browser, streamed, "stream");
        // The 256 x 128 monitor selects Medium. Only its 3D targets use the 0.75 scale.
        await verify(browser, cameraSite, 1, ["192x96", "640x360"]);
        await verify(browser, probes, "probes");
        await verify(browser, audio, "audio");
        await verify(browser, fallingBodies);
    }
    finally
    {
        await browser.close();
    }
    console.log("WebGPU export and shader smoke passed.");
}
finally
{
    rmSync(workspace, { recursive: true, force: true });
    rmSync(root, { recursive: true, force: true });
}
