// Run with a WebGPU-capable browser and Playwright on the test host.
import assert from "node:assert/strict";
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
const { parse } = require("yaml");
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
    assert.ok(!existsSync(join(output, "shader-sources.json")));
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
        if (shader.name === "Probe.shader TINT")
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
    const compiled = await compileShaders(tools, jobs, () => {});
    const count = await page.evaluate(async ({ programs, requiredLimits }) => {
        const adapter = await navigator.gpu.requestAdapter();
        const device = await adapter.requestDevice({ requiredLimits });
        // Superset of Sailor mesh attributes including optional bone indices and weights.
        const buffers = [{ arrayStride: 104, attributes: [3, 3, 2, 4, 3, 3, 4, 4].map((size, i) => ({
            shaderLocation: i, offset: [0, 12, 24, 32, 48, 60, 72, 88][i],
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
            const depthOnly = name.endsWith(" DEPTH_ONLY");
            const count = depthOnly ? 0 : name.endsWith(" SSLR_SURFACE") ? 4 : name.endsWith(" MOTIONS") ? 2 : 1;
            const format = frag.code.includes("-> @location(0) f32") ? "r16float" : "rgba16float";
            const targets = Array.from({ length: count }, (_, i) => count === 4 && i === 1 ? null : { format });
            await device.createRenderPipelineAsync({ label: name, layout: "auto", vertex: { module: modules[0], buffers },
                fragment: { module: modules[1], targets }, depthStencil: { format: "depth32float",
                    depthWriteEnabled: true, depthCompare: "greater-equal" } });
        }
        device.destroy();
        return stages;
    }, compiled);
    console.log(Object.keys(jobs).length + " engine pipelines, " + count + " WebGPU stages");
}

async function verify(browser, directory, channel) {
    const preview = spawn("dotnet", [cli, "--preview", directory], { stdio: ["ignore", "pipe", "inherit"] });
    const exit = once(preview, "exit");
    const page = await browser.newPage({ viewport: { width: 640, height: 360 }, deviceScaleFactor: channel === 0 ? 2 : 1 });
    try
    {
        const errors = [];
        if (channel === 2)
        {
            await page.addInitScript(() => {
                const begin = GPUCommandEncoder.prototype.beginRenderPass;
                window.passes = new Set();
                GPUCommandEncoder.prototype.beginRenderPass = function (descriptor) {
                    window.passes.add(descriptor.label);
                    return begin.call(this, descriptor);
                };
            });
        }
        else
        {
            // Observe the matrices uploaded for the project cube and the
            // dynamic box in PhysicsFallingBodies without in-game test hooks.
            await page.addInitScript(() => {
                const write = GPUQueue.prototype.writeBuffer;
                GPUQueue.prototype.writeBuffer = function (buffer, offset, data, ...rest) {
                    if (buffer.label === "PerInstanceData" && data[15] === 1)
                    {
                        window.rotation = data[48 + 2];
                        const y = data[3 * 48 + 13];
                        window.initialHeight ??= y;
                        window.currentHeight = y;
                    }
                    return write.call(this, buffer, offset, data, ...rest);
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
        await page.goto(address);
        await page.waitForFunction(() => document.querySelector("#loading").hidden || document.querySelector("progress").hidden);
        assert.deepEqual(errors, []);
        assert.ok(await page.locator("#loading").isHidden(), await page.locator("p").innerText());
        if (channel === undefined)
        {
            await page.waitForFunction(() => window.initialHeight > 49 && Math.abs(window.currentHeight - 5) < .1);
            assert.deepEqual(errors, []);
            console.log(browser.browserType().name(), "Jolt box reached the floor.");
            return;
        }
        await page.setViewportSize({ width: 420, height: 520 });
        await page.waitForFunction(() => document.querySelector("canvas").height === 520 * devicePixelRatio);
        const pixels = await page.evaluate(async data => {
            const bitmap = await createImageBitmap(await (await fetch("data:image/png;base64," + data)).blob());
            const ctx = new OffscreenCanvas(bitmap.width, bitmap.height).getContext("2d");
            ctx.drawImage(bitmap, 0, 0);
            const pixel = (x, y) => Array.from(ctx.getImageData(x, y, 1, 1).data).slice(0, 3);
            const x = bitmap.width / 2, y = bitmap.height / 2;
            return [pixel(x - 10, y), pixel(x + 10, y), pixel(0, 0)];
        }, (await page.screenshot()).toString("base64"));
        const [left, right, corner] = pixels;
        for (const center of [left, right])
        {
            assert.ok(center[channel] > 120 && center.every((v, i) => i === channel || v < center[channel] - 60), JSON.stringify(pixels));
        }
        assert.ok(corner.every(v => v > 10), "Default sky missing " + JSON.stringify(pixels));
        if (channel === 2)
        {
            const passes = await page.evaluate(() => [...window.passes]);
            assert.deepEqual(passes.slice(-4), ["Atmospheric fog", "DepthOfField.shader PREFILTER NEAR_ONLY",
                "DepthOfField.shader NEAR NEAR_ONLY", "Tonemapping"]);
        }
        assert.deepEqual(errors, []);
        console.log(browser.browserType().name(), "left/right RGB", left, right, "background RGB", corner);
        if (channel === 0)
        {
            const title = { clip: { x: 22, y: 17, width: 135, height: 17 } };
            const before = await page.screenshot(title);
            await page.mouse.click(65, 107);
            await page.keyboard.type("Cube");
            await page.keyboard.press("Backspace");
            await page.mouse.click(58, 55);
            await page.waitForFunction(() => Math.abs(window.rotation) > .1);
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
    const red = publish("red");
    // The front of the 1 m box sits 2.5 m from the camera. Sample its
    // linear depth after a project-defined pass and an aspect ratio change.
    const graph = join(workspace, "Content/DefaultRenderer.renderer");
    const passes = [
        "renderTargets:",
        "- {name: Contact, format: R16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}",
        "- {name: Lens, format: R16G16B16A16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}",
        "- {name: Near, format: R16G16B16A16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}",
        "frame:",
        "- name: Sky",
        "- name: PostProcess",
        "  string: [{shader: Shaders/Blit.shader}]",
        "  renderTargets: [{color: Contact}, {colorSampler: LinearDepth}]",
        "- name: RenderScene",
        "  renderTargets: [{sceneDepth: Contact}]",
        "- name: AtmosphericFog",
        "  vec4: [{fog: [0.001, 0.05, 30, 100]}]",
        "- name: PostProcess",
        "  string: [{shader: Shaders/DepthOfField.shader}, {defines: PREFILTER NEAR_ONLY}]",
        "  vec4: [{data.lens: [1.35, 0.35, 0, 16]}]",
        "  renderTargets: [{color: Lens}, {colorSampler: Main}, {depthSampler: LinearDepth}]",
        "- name: PostProcess",
        "  string: [{shader: Shaders/DepthOfField.shader}, {defines: NEAR NEAR_ONLY}]",
        "  vec4: [{data.lens: [1.35, 0.35, 0, 16]}]",
        "  renderTargets: [{color: Near}, {lensSampleSampler: Lens}]",
        "- name: PostProcess",
        "  tag: Film",
        "  string: [{shader: Shaders/Tonemapping.shader}, {defines: FILM FILM_NEAR_DOF}]",
        "  vec4: [{data.filmGrade: [0, 1, 0, 0]}]",
        "  renderTargets: [{color: Output}, {nearBlurSampler: Near}]"
    ].join("\n");
    writeFileSync(source, original.replace("tint.rgba", "tint.bgra")
        .replace("  struct MaterialData", "  layout(set=2, binding=3) uniform sampler2D g_sceneDepthSampler; struct MaterialData")
        .replace("if(base", "if(abs(texture(g_sceneDepthSampler, vec2(0.5)).r - 2.5) > 0.02 || base"));
    writeFileSync(graph, passes.replace("colorSampler", "badInput"));
    publish("missing-screen-input", /unsupported WebGPU resource colorSampler/);
    writeFileSync(graph, passes.replace("nearBlurSampler: Near", "nearBlurSampler: Missing"));
    publish("missing-film-input", /Unresolved screen input Missing/);
    writeFileSync(graph, passes);
    const blue = publish("blue");
    rmSync(graph);
    assert.deepEqual(readFileSync(join(red, "SailorWeb.wasm")), readFileSync(join(blue, "SailorWeb.wasm")));
    writeFileSync(source, original.replace("tint.rgba", "missing"));
    const errorLine = original.split("tint.rgba")[0].split("\n").length;
    publish("bad-shader", new RegExp("Probe\\.shader TINT \\(frag\\) failed.*Probe\\.shader:" + errorLine + ": error", "s"));
    writeFileSync(source, original.replace("  struct MaterialData", "  layout(set=1, binding=6) uniform Extra { vec4 value; } extra; struct MaterialData")
        .replace("tint.rgba", "tint.rgba + extra.value"));
    publish("unsupported-resource", /unsupported WebGPU resource extra/);
    writeFileSync(source, original);
    const scene = join(workspace, "Content/Probe.world");
    writeFileSync(scene, readFileSync(scene, "utf8").replace("Sailor::MeshRendererComponent", "Probe::Missing"));
    publish("bad-scene", /Unregistered component Probe::Missing/);
    cpSync(join(engine, "Content/Tests/Physics/PhysicsFallingBodies.world"), scene);
    const fallingBodies = publish("falling-bodies");
    const browser = process.env.WEBGPU_BROWSER === "webkit" ? await webkit.launch({ headless: true }) :
        await chromium.launch({ channel: "chromium", headless: true });
    try
    {
        await verify(browser, red, 0);
        await verify(browser, blue, 2);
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
