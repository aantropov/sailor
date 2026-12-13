import { createShadows, visibility, faceSelection } from "./Shadows.mjs";
import { createTextureStream } from "./Textures.mjs";
import { createStreaming } from "./Streaming.mjs";
import { createReflections, cubeFrame, environmentLighting } from "./Reflections.mjs";
import { createTargets } from "./Targets.mjs";

const hdr = "rgba16float";
const vertices = [{ arrayStride: 72, attributes: [3, 3, 2, 4, 3, 3].map((width, i) =>
    ({ shaderLocation: i, offset: [0, 12, 24, 32, 48, 60][i], format: "float32x" + width })) }];
const skinnedVertices = [...vertices, { arrayStride: 24, attributes: [
    { shaderLocation: 6, offset: 0, format: "uint16x4" }, { shaderLocation: 7, offset: 8, format: "float32x4" }] }];
const fullscreen = [{ arrayStride: 20, attributes: [{ shaderLocation: 0, offset: 0, format: "float32x3" },
    { shaderLocation: 2, offset: 12, format: "float32x2" }] }];
const uiVertices = [{ arrayStride: 20, attributes: [
    { shaderLocation: 0, offset: 0, format: "float32x2" }, { shaderLocation: 2, offset: 8, format: "float32x2" },
    { shaderLocation: 3, offset: 16, format: "unorm8x4" }] }];
const alpha = { color: { operation: "add", srcFactor: "src-alpha", dstFactor: "one-minus-src-alpha" },
    alpha: { operation: "add", srcFactor: "one", dstFactor: "one-minus-src-alpha" } };
const preserve = { srcFactor: "zero", dstFactor: "one" };
const add = { srcFactor: "one", dstFactor: "one" };
const blending = {
    AlphaBlending: { color: alpha.color, alpha: { ...alpha.color, operation: "subtract" } },
    AlphaBlendingPreserveAlpha: { color: alpha.color, alpha: preserve },
    Additive: { color: add, alpha: add },
    Multiply: { color: { srcFactor: "dst", dstFactor: "one-minus-src-alpha" }, alpha: preserve }
};
function pack(block, values) {
    const end = Math.max(...block.fields.map(field => field.offset + field.width * 4));
    const floats = new Float32Array((block.stride || Math.ceil(end / 16) * 16) / 4);
    const integers = new Uint32Array(floats.buffer);
    for (const field of block.fields)
    {
        const value = values[field.name];
        if (value === undefined)
        {
            continue;
        }
        const target = field.integer ? integers : floats;
        if (typeof value === "number")
        {
            target[field.offset / 4] = value;
        }
        else
        {
            target.set(value.slice(0, field.width), field.offset / 4);
        }
    }
    return floats;
}

export async function createRenderer(device, canvas, scene, geometry, programs, load, game) {
    const context = canvas.getContext("webgpu");
    if (!context)
    {
        throw new Error("Cannot create a WebGPU canvas.");
    }
    const format = navigator.gpu.getPreferredCanvasFormat();
    const display = format + "-srgb";
    context.configure({ device, format, viewFormats: [display] });
    const outputs = scene.renderTargets.map(({ name, width, height, format }) => {
        if (Math.max(width, height) > device.limits.maxTextureDimension2D)
        {
            throw new Error("Render texture exceeds GPU limits: " + name);
        }
        return device.createTexture({ label: name, size: [width, height], format,
            usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC });
    });
    // Geometry, pipelines, streamed images and the game simulation are shared.
    // Render attachments, exposure and motion history belong to each camera.
    const assets = { outputs, pipelines: new Map(), textures: new Map(), materials: [] };
    const main = await createView(device, canvas, scene, programs, load, assets, display, context, game, geometry);
    const views = [];
    for (const output of outputs)
    {
        views.push(await createView(device, output, scene, programs, load, assets, output.format));
    }
    let batches;
    return { publish: assets.streaming.publish, draw(view, warming) {
        const changes = assets.streaming.instances(view.sources, view.terrain);
        batches = changes ?? batches;
        if (warming)
        {
            return;
        }
        assets.probes.resize(view.probes);
        for (const batch of batches)
        {
            batch.pixels = 0;
        }
        for (const camera of view.cameras)
        {
            views[camera.target](camera, batches);
        }
        main(view, batches);
        assets.materialTextures.update(batches);
    } };
}

async function createView(device, canvas, scene, programs, load, assets, display, context, game, geometry) {
    const format = context ? navigator.gpu.getPreferredCanvasFormat() : display;
    const { queue } = device;
    const { RENDER_ATTACHMENT, TEXTURE_BINDING, STORAGE_BINDING, COPY_SRC, COPY_DST } = GPUTextureUsage;
    const { UNIFORM, STORAGE, VERTEX, INDEX } = GPUBufferUsage;
    const imageUsage = TEXTURE_BINDING | RENDER_ATTACHMENT;
    const texture = (label, format, width, height, usage = imageUsage, mipLevelCount = 1, sampleCount = 1) =>
        device.createTexture({ label, format, size: [width, height], usage, mipLevelCount, sampleCount });
    const buffer = (label, usage, data) => {
        const result = device.createBuffer({ label, size: Math.max(data.byteLength ?? data, 4), usage: usage | GPUBufferUsage.COPY_DST });
        if (data.byteLength)
        {
            queue.writeBuffer(result, 0, data);
        }
        return result;
    };
    const uniform = (label, data) => ({ buffer: buffer(label, UNIFORM, data) });
    const storage = (label, data) => ({ buffer: buffer(label, STORAGE, data) });
    const module = (label, code) => device.createShaderModule({ label, code });
    const linear = device.createSampler({ magFilter: "linear", minFilter: "linear", mipmapFilter: "linear" });
    const repeat = device.createSampler({ addressModeU: "repeat", addressModeV: "repeat", addressModeW: "repeat",
        magFilter: "linear", minFilter: "linear", mipmapFilter: "linear", maxAnisotropy: 4 });
    const solid = (label, color) => {
        const image = texture(label, "rgba8unorm", 1, 1, COPY_DST | TEXTURE_BINDING);
        queue.writeTexture({ texture: image }, new Uint8Array(color), {}, [1, 1]);
        return image.createView();
    };
    const white = solid("White", [255, 255, 255, 255]);
    const nearest = device.createSampler();
    const nearestRepeat = device.createSampler({ addressModeU: "repeat", addressModeV: "repeat" });
    function sampler(info) {
        if (info.nearest)
        {
            return info.repeat ? nearestRepeat : nearest;
        }
        return info.repeat ? repeat : linear;
    }
    const textures = assets.textures;
    let pinnedBytes = 0;
    async function upload({ file, srgb, mips, width, height }, previous, limit = device.limits.maxTextureDimension2D) {
        const format = srgb ? "rgba8unorm-srgb" : "rgba8unorm";
        const usage = imageUsage | COPY_DST | (mips ? COPY_SRC : 0);
        // A promotion only downloads the new top level. A demotion can copy the
        // entire remaining chain without a network request or an image decoder.
        function copyTail(target, from, to) {
            const encoder = device.createCommandEncoder();
            for (; to < target.mipLevelCount; ++from, ++to)
            {
                encoder.copyTextureToTexture({ texture: previous, mipLevel: from }, { texture: target, mipLevel: to },
                    [Math.max(1, target.width >> to), Math.max(1, target.height >> to)]);
            }
            queue.submit([encoder.finish()]);
            return target;
        }
        if (previous && mips)
        {
            const first = previous.mipLevelCount - 1 - Math.floor(Math.log2(Math.max(width, height)));
            if (first > 0 && Math.max(1, previous.width >> first) === width && Math.max(1, previous.height >> first) === height)
            {
                return copyTail(texture(file, format, width, height, usage, previous.mipLevelCount - first), first, 0);
            }
        }
        const image = await createImageBitmap(await (await load(file)).blob(), { colorSpaceConversion: "none" });
        const scale = Math.min(1, limit / Math.max(image.width, image.height));
        width = Math.max(1, Math.round(image.width * scale));
        height = Math.max(1, Math.round(image.height * scale));
        const levels = mips ? 1 + Math.floor(Math.log2(Math.max(width, height))) : 1;
        const target = texture(file, format, width, height, usage, levels);
        const source = scale < 1 ? new OffscreenCanvas(width, height) : image;
        if (source !== image)
        {
            source.getContext("2d").drawImage(image, 0, 0, width, height);
        }
        queue.copyExternalImageToTexture({ source }, { texture: target }, [width, height]);
        image.close();
        if (previous && levels === previous.mipLevelCount + 1 &&
            Math.max(1, width >> 1) === previous.width && Math.max(1, height >> 1) === previous.height)
        {
            return copyTail(target, 0, 1);
        }
        // Sample the previous mip in linear space, including sRGB textures.
        if (levels > 1)
        {
            const blit = await program("blit", null, target.format);
            const encoder = device.createCommandEncoder();
            const mip = baseMipLevel => target.createView({ baseMipLevel, mipLevelCount: 1 });
            for (let level = 1; level < levels; ++level)
            {
                const pass = encoder.beginRenderPass({ label: "Generate mip", colorAttachments: [{
                    view: mip(level), loadOp: "clear", storeOp: "store" }] });
                blit.bind({ ...common, colorSampler: mip(level - 1) })(pass);
                pass.setVertexBuffer(0, screen);
                pass.draw(3);
                pass.end();
            }
            queue.submit([encoder.finish()]);
        }
        return target;
    }
    function pin(target) {
        for (let i = 0; i < target.mipLevelCount; ++i)
        {
            pinnedBytes += Math.max(1, target.width >> i) * Math.max(1, target.height >> i) * 4;
        }
        return target.createView();
    }
    function map(info) {
        if (info.target >= 0)
        {
            return assets.outputs[info.target].createView();
        }
        const key = [info.file, info.srgb, info.mips].join("/");
        if (!textures.has(key))
        {
            textures.set(key, upload(info).then(pin));
        }
        return textures.get(key);
    }
    // Let WebGPU derive each pipeline layout from the translated shader. Bind only
    // resources that survived optimization, including custom material samplers.
    function bind(pipeline, index, resources) {
        const entries = Object.entries(resources).map(([slot, resource]) => ({ binding: +slot, resource }));
        return device.createBindGroup({ layout: pipeline.getBindGroupLayout(index), entries });
    }
    const pipelines = assets.pipelines;
    async function program(id, material = null, target = hdr, samples = 1, copy = false, capture = false) {
        const main = !!material && target === hdr && !capture;
        if (main)
        {
            samples = targets.samples;
        }
        const equal = main && prepass && material.depth;
        const key = [id, target, samples, copy, capture, equal, material?.background, material?.cull, material?.blend, material?.depthTest, material?.depthWrite].join("/");
        if (pipelines.has(key))
        {
            return pipelines.get(key);
        }
        const source = programs[id];
        const fragment = material?.coverage ? source.depth : source.frag;
        const blend = id === "ui" || (id === "blit" && target === hdr && !copy) ? alpha :
            id === "fog" ? blending.AlphaBlendingPreserveAlpha : blending[material?.blend];
        const description = {
            label: source.name, layout: "auto",
            vertex: { module: module(source.name + " vertex", source.vert.code),
                buffers: id === "ui" ? uiVertices : !material || material.background ? fullscreen :
                    source.vert.bindings.some(binding => binding.name === "bones") ? skinnedVertices : vertices },
            fragment: { module: module(source.name + " fragment", fragment.code),
                targets: main ? targets.outputs(material, blend) : [{ format: target, blend }] },
            multisample: { count: samples },
            primitive: { cullMode: material?.cull?.toLowerCase() ?? "none", frontFace: capture ? "cw" : "ccw" }
        };
        if (material)
        {
            // Both draws use the very same vertex stage. Equal depth permits
            // early rejection even for two-sided masked foliage with discard.
            description.depthStencil = { format: "depth32float", depthWriteEnabled: material.depthWrite && !equal,
                depthCompare: equal ? "equal" : material.depthTest ? "greater-equal" : "always" };
        }
        const pipeline = device.createRenderPipelineAsync(description).then(gpu => {
            const bindings = source.vert.bindings.concat(fragment.bindings);
            return { gpu, bindings, bind(resources) {
                const groups = Array.from({ length: Math.max(-1, ...bindings.map(item => item.group)) + 1 }, () => ({}));
                for (const { group, slot, name } of bindings)
                {
                    const resource = resources[name] ?? (name.startsWith("sailor_") ? white :
                        name.startsWith("sailorSampler_") ? repeat : null);
                    if (!resource)
                    {
                        throw new Error(source.name + " requires an unsupported resource " + name);
                    }
                    groups[group][slot] = resource;
                }
                const sets = groups.map((entries, index) => bind(gpu, index, entries));
                return pass => {
                    pass.setPipeline(gpu);
                    sets.forEach((set, index) => pass.setBindGroup(index, set));
                };
            }};
        });
        pipelines.set(key, pipeline);
        return pipeline;
    }

    let order, indices, objects, models, modelFlags, drawIndices, draws, alphaObjects, bindMeshes;
    let activeMaterials, boundRevision, boundProbes;
    const frame = uniform("FrameData", 240);
    const previousFrame = uniform("Previous frame", 240);
    const lastFrame = new Float32Array(58);
    let hasHistory = false;
    let light, culledLights, lightCount;
    const shadowFormat = device.features.has("float32-filterable") ? "r32float" : "r16float";
    const targets = await createTargets(device, scene, module, shadowFormat, hdr);
    const multi = targets.samples > 1;
    const prepassFormat = multi ? "r16float" : shadowFormat;
    const cull = visibility();
    const shadows = await createShadows(scene, device, shadowFormat, texture, uniform, storage);
    const contact = scene.graphics.contact[0] > 0;
    const occlusion = scene.screenPasses.some(pass => pass.target === "g_AO");
    const reads = name => scene.materials.some(m => programs[m.program].frag.bindings.some(b => b.name === name));
    const cullLights = programs.lightCulling && reads("lightsGrid");
    const prepass = contact || cullLights || scene.materials.some(m => {
        const { vert, frag } = programs[m.program];
        return vert.bindings.concat(frag.bindings).some(b => (occlusion && b.name === "g_aoSampler") ||
            (b.name === "g_sceneDepthSampler" && m.queue !== "Transparent"));
    });
    const readsDepth = pass => Object.values(pass.inputs).includes("LinearDepth");
    const linearPrepass = contact || cullLights || (prepass && (scene.sceneDepth === "LinearDepth" || scene.screenPasses.some(readsDepth)));
    const postDepth = scene.postPasses.some(readsDepth) || readsDepth(scene.exposure) || scene.geometryPasses.some(readsDepth);
    const drawBuffers = new Map();
    const depthPipeline = programs.linearize && await program("linearize", null, shadowFormat);
    const screen = buffer("Fullscreen triangle", VERTEX, new Float32Array([
        -1, 1, 0, 0, 0,  -1, -3, 0, 0, 2,  3, 1, 0, 2, 0
    ]));
    const brdf = texture("BRDF LUT", hdr, 128, 128, STORAGE_BINDING | TEXTURE_BINDING).createView();
    const compute = source => device.createComputePipelineAsync({ layout: "auto", label: source.name,
        compute: { module: module(source.name, source.comp.code) } });
    const lightPipeline = cullLights && await compute(programs.lightCulling);
    const integrate = await compute(programs.brdf);
    const setup = device.createCommandEncoder();
    const lut = setup.beginComputePass({ label: "BRDF LUT" });
    lut.setPipeline(integrate);
    lut.setBindGroup(0, bind(integrate, 0, { 0: brdf }));
    lut.dispatchWorkgroups(16, 16);
    lut.end();
    queue.submit([setup.finish()]);

    const volumes = scene.sky && (assets.volumes ??= new Uint8Array(await (await load("Clouds.bin")).arrayBuffer()));
    let offset = 0;
    function noise() {
        const size = volumes[offset++];
        const image = device.createTexture({ label: "Cloud noise", size: [size, size, size], dimension: "3d",
            format: "r8unorm", mipLevelCount: Math.log2(size), usage: COPY_DST | TEXTURE_BINDING });
        for (let n = size, level = 0; n > 1; n >>= 1, ++level)
        {
            queue.writeTexture({ texture: image, mipLevel: level }, volumes,
                { offset, bytesPerRow: n, rowsPerImage: n }, [n, n, n]);
            offset += n * n * n;
        }
        return image.createView();
    }
    const bones = scene.materials.some(material => material.skinned) &&
        { buffer: buffer("Bone matrices", STORAGE | GPUBufferUsage.COPY_SRC, 65535 * 64) };
    const previousBones = bones && scene.motion && storage("Previous bones", bones.buffer.size);
    const common = { frame, previousFrame, bones, previousBones, sailorLinear: linear, sailorRepeat: repeat };
    const depthInput = scene.screenTextures[scene.sceneDepth];
    const depthTexture = prepass && depthInput && await map(depthInput);
    async function screenPass(pass) {
        const pipeline = await program(pass.program, null, pass.format);
        const resources = { ...common };
        const block = pipeline.bindings.find(b => b.name === "data");
        if (block)
        {
            resources.data = uniform(pass.target, pack(block, pass.uniforms));
        }
        for (const [slot, name] of Object.entries(pass.inputs))
        {
            const info = scene.screenTextures[name];
            if (!info)
            {
                continue;
            }
            resources[slot] = await map(info);
            if (slot === "noiseSampler")
            {
                resources.sailorRepeat = sampler(info);
            }
        }
        return { ...pass, pipeline, resources, label: programs[pass.program].name };
    }
    const screenPasses = prepass ? await Promise.all(scene.screenPasses.map(screenPass)) : [];
    const geometryPasses = await Promise.all(scene.geometryPasses.map(screenPass));
    const motion = scene.motion && await screenPass(scene.motion);
    const copy = await program("blit", null, hdr, 1, true);
    const restore = targets.samples > 1 && await program("blit", null, hdr, targets.samples, true);
    const postPasses = await Promise.all(scene.postPasses.map(screenPass));
    const skyUniform = uniform("Sky", 128);
    const phase = scene.dither && new Uint32Array(4);
    const pattern = phase && uniform("Cloud phase", phase);
    const background = { background: true, depthWrite: false, depthTest: true };
    const sky = scene.sky && {
        blit: await program("blit", background),
        fill: await program("skyFILL"), clouds: await program("skyCLOUDS"),
        dither: scene.dither && await program("skyDither"),
        sun: await program("skySUN"), compose: await program("skyCOMPOSE", background),
        resources: { ...common, data: skyUniform, cloudsMapSampler: await map(scene.sky),
            g_ditherPatternSampler: scene.dither && await map(scene.dither), PushConstants: pattern,
            cloudsNoiseLowSampler: noise(), cloudsNoiseHighSampler: noise() }
    };
    const tone = await screenPass({ ...scene.exposure, program: "tone", target: "Tonemapping", format: display });
    const { metering, adaptation } = scene.exposure;
    const luminance = texture("Average luminance", "r32float", 1, 1, STORAGE_BINDING | TEXTURE_BINDING).createView();
    const histogram = storage("Histogram", 256 * 4);
    const minEV = Math.min(adaptation[0], adaptation[1]), maxEV = Math.max(adaptation[0], adaptation[1]);
    const low = Math.min(.99, Math.max(0, metering[1])), high = Math.min(1, Math.max(low + .01, metering[2]));
    const meter = uniform("Metering", new Float32Array([-16, 1 / 32, Math.max(0, metering[0]), 2 ** minEV / 8]));
    const exposure = new Float32Array([-16, 32, low, high, minEV, maxEV, 0,
        Math.max(0, adaptation[2]), Math.max(0, adaptation[3]), 1, 0, 0]);
    const history = uniform("Exposure", exposure);
    const [measure, adapt] = await Promise.all([programs.histogram, programs.luminance].map(compute));
    const adaptBinding = bind(adapt, 0, { 0: histogram, 1: luminance, 30: history });
    let measureBinding;
    const bloom = scene.bloom;
    const downscale = bloom && await compute(programs.downscale);
    const upscale = bloom && await compute(programs.upscale);
    const dirt = bloom?.dirt ? await upload(bloom.dirt, null, 1024).then(pin) : white;
    const bloomSteps = [];
    function prepareBloom(input, output) {
        bloomSteps.length = 0;
        const mip = (image, baseMipLevel) => image.createView({ baseMipLevel, mipLevelCount: 1 });
        const step = (pipeline, level, resources, constants) => {
            const source = pipeline === downscale ? programs.downscale : programs.upscale;
            const block = source.comp.bindings.find(binding => binding.slot === 30);
            resources[30] = uniform(source.name, pack(block, constants));
            const group = bind(pipeline, 0, resources);
            const groups = size => Math.ceil(Math.max(1, size >> level) / 8);
            bloomSteps.push({ pipeline, group, x: groups(input.width), y: groups(input.height) });
        };
        const t = bloom.threshold, k = Math.max(.0001, bloom.knee);
        for (let level = 1; level < input.mipLevelCount; ++level)
        {
            step(downscale, level, { 0: mip(input, level - 1), 1: mip(input, level), 2: luminance },
                { u_threshold: [t, t - k, 2 * k, .25 / k], u_use_threshold: Number(level === 1) });
        }
        let smaller = mip(input, input.mipLevelCount - 1);
        for (let level = input.mipLevelCount - 2; level >= 0; --level)
        {
            const result = mip(output, level);
            step(upscale, level, { 0: smaller, 1: result, 2: dirt, 3: luminance, 4: mip(input, level), 31: linear },
                { u_mip_level: level + 1, u_bloom_intensity: bloom.intensity,
                    u_dirt_intensity: bloom.dirt ? bloom.dirtIntensity : 0, u_scatter: bloom.scatter });
            smaller = result;
        }
        // Film lens dirt samples the broad illumination from the coarsest mip.
        return input.mipLevelCount > 1 ? output.createView() : smaller;
    }

    const cube = (label, size, usage, mipLevelCount = 1) => device.createTexture({
        label, size: [size, size, 6], format: hdr, usage: usage | TEXTURE_BINDING, mipLevelCount
    });
    const skySize = Math.min(scene.graphics.skyResolution, device.limits.maxTextureDimension2D);
    const environment = cube("Distant environment", skySize, RENDER_ATTACHMENT | COPY_SRC);
    const environmentView = environment.createView({ dimension: "cube" });
    const environmentFaces = [];
    const filters = [], filteredMaps = [];
    const lightSky = environmentLighting(scene.cacheSkyEnvironmentMaps, filteredMaps, cube);
    const specularPipeline = await compute(programs.specular);
    const sheenPipeline = reads("g_sheenEnvCubemap") || reads("reflectionSheen") ? await compute(programs.sheen) : null;
    function filterCube(passes, raw, output, pipeline, baseArrayLayer = 0, first = 0) {
        const size = output.width >> first, levels = output.mipLevelCount - first;
        const input = raw.createView({ dimension: "cube" });
        if (levels > 1)
        {
            passes.push(encoder => encoder.copyTextureToTexture({ texture: raw },
                { texture: output, mipLevel: first, origin: [0, 0, baseArrayLayer] }, [size, size, 6]));
        }
        for (let level = levels > 1 ? 1 : 0; level < levels; ++level)
        {
            const view = output.createView({ dimension: "2d-array", baseMipLevel: first + level, mipLevelCount: 1,
                baseArrayLayer, arrayLayerCount: 6 });
            const resources = { 0: input, 1: view, 31: linear };
            if (level)
            {
                resources[30] = uniform("Roughness", new Float32Array([0, level / (levels - 1), 0, 0]));
            }
            const group = bind(pipeline, 0, resources);
            const n = Math.ceil((size >> level) / 16);
            passes.push(encoder => {
                const pass = encoder.beginComputePass({ label: pipeline.label });
                pass.setPipeline(pipeline);
                pass.setBindGroup(0, group);
                pass.dispatchWorkgroups(n, n, 6);
                pass.end();
            });
        }
    }
    async function filterEnvironment(name, pipeline, size, levels = 1) {
        if (!sky || (!reads(name) && !(scene.fog && name === "g_irradianceCubemap")))
        {
            return environmentView;
        }
        const output = cube(name, size, STORAGE_BINDING | COPY_DST | (scene.cacheSkyEnvironmentMaps ? COPY_SRC : 0), levels);
        filteredMaps.push(output);
        filterCube(filters, environment, output, pipeline ?? await compute(programs.irradiance));
        return output.createView({ dimension: "cube" });
    }
    const probes = assets.probes ??= await createReflections(device, storage, uniform, bind, (raw, spec, sheen, base, mip) => {
        const passes = [];
        filterCube(passes, raw, spec, specularPipeline, base, mip);
        if (sheen)
        {
            filterCube(passes, raw, sheen, sheenPipeline, base, mip);
        }
        return passes;
    }, reads("reflectionSheen"), scene.hasPanoramas);
    const irradiance = await filterEnvironment("g_irradianceCubemap", null, 16);
    const fog = scene.fog && await program("fog");
    const fogData = fog && new Float32Array(24);
    if (fog)
    {
        fogData.set(scene.fog.density);
        fogData.set(scene.fog.scattering, 4);
        fogData[7] = 1; // Only the current environment is resident.
    }
    const fogUniform = fog && uniform("FogData", fogData);
    const specular = await filterEnvironment("g_envCubemap", specularPipeline, skySize, Math.log2(skySize) + 1);
    const sheen = await filterEnvironment("g_sheenEnvCubemap", sheenPipeline, skySize, Math.log2(skySize) + 1);
    if (sky)
    {
        // Render the same atmospheric shader along each cubemap face.
        for (let i = 0; i < 6; ++i)
        {
            const face = cubeFrame(i, skySize);
            const view = environment.createView({ dimension: "2d", baseArrayLayer: environmentFaces.length, arrayLayerCount: 1 });
            environmentFaces.push({ view, apply: sky.fill.bind({ data: skyUniform, frame: uniform("Cubemap face", face) }) });
        }
    }
    // Shadow casters use a separate instance layout for per-submesh alpha masks.
    async function shadowPass(id, cull, resources) {
        if (!id)
        {
            return null;
        }
        const pipeline = await program(id, { cull, depthWrite: true, depthTest: true }, shadowFormat);
        const stride = pipeline.bindings.find(binding => binding.name === "data").stride / 4;
        if (!drawBuffers.has(stride))
        {
            drawBuffers.set(stride, {});
        }
        let instances;
        const slots = [];
        const apply = (pass, slot = 0) => {
            const data = drawBuffers.get(stride).data;
            if (instances !== data)
            {
                slots.length = 0;
                instances = data;
            }
            if (!slots[slot])
            {
                const projection = shadows.projection(slot);
                slots[slot] = pipeline.bind({ ...common, ...resources, shadow: projection, PushConstants: projection,
                    instanceIndices: drawIndices, data });
            }
            slots[slot](pass);
        };
        // A project shader can displace vertices with a texture even when
        // the material is opaque. Check both reflected stages.
        if (pipeline.bindings.some(({ name }) => name.startsWith("sailor_") || name === "baseColorSampler"))
        {
            apply.invalidate = () => { slots.length = 0; };
        }
        return apply;
    }
    const materials = await Promise.all(scene.materials.map(async (material, index) => {
        const pipeline = await program(material.program, material);
        const uniforms = { ...material.uniforms };
        const resources = assets.materials[index] ??= {};
        for (const [name, texture] of Object.entries(material.textures))
        {
            uniforms[name] = 1;
            resources["sailorSampler_" + name] = sampler(texture);
            if (texture.target >= 0)
            {
                resources["sailor_" + name] = resources[name] = assets.outputs[texture.target].createView();
            }
        }
        const block = pipeline.bindings.find(binding => binding.group === 3 && binding.slot === 0 && binding.fields);
        if (block)
        {
            resources[block.name] ??= (block.uniform ? uniform : storage)("Material", pack(block, uniforms));
        }
        const shadow = await shadowPass(material.shadow, material.shadow?.endsWith("Masked") ? "None" : "Back", resources);
        const coverage = prepass && material.depth && await program(material.program, {
            coverage: true, cull: material.cull, depthWrite: true, depthTest: true
        }, prepassFormat, targets.samples);
        const transparent = material.queue === "Transparent";
        const pass = transparent ? "transparent" : material.queue === "Viewmodel" ? "viewmodel" : "opaque";
        const capture = context && pass === "opaque" && await program(material.program, material, hdr, 1, false, true);
        return { pipeline, resources, shadow, coverage, capture, transparent, pass, pages: new Set() };
    }));
    if (!assets.streaming)
    {
        assets.materialTextures = createTextureStream(scene, materials, upload, pinnedBytes);
        // A single write near maxBufferSize can exceed the device limit when
        // the browser rounds up its staging buffer. Bound the staging copies.
        function uploadMesh(name, data) {
            const result = buffer(name, VERTEX | INDEX, data.byteLength);
            const chunk = 16 * 1024 * 1024;
            for (let offset = 0; offset < data.byteLength; offset += chunk)
            {
                queue.writeBuffer(result, offset, data, offset, Math.min(chunk, data.byteLength - offset));
            }
            return result;
        }
        assets.streaming = await createStreaming(game, scene, load, uploadMesh("Shared geometry", geometry),
            uploadMesh, assets.materialTextures);
    }
    function prepareDraw(draw, first) {
        draw.first = first;
        const material = scene.materials[draw.material];
        if (!material.shadow)
        {
            return;
        }
        const stride = programs[material.shadow].vert.bindings.find(binding => binding.name === "data").stride / 4;
        if (stride === 32)
        {
            const { values, flags } = drawBuffers.get(stride);
            for (let i = first; i < first + draw.objects.length; ++i)
            {
                values[i * stride + 28] = material.uniforms.baseColorFactor?.[3] ?? 1;
                flags[i * stride + 29] = material.textures.baseColorSampler ? 1 : 0;
                values[i * stride + 30] = material.uniforms.alphaCutoff?.[0] ?? .5;
            }
        }
    }
    const sorted = [];
    function refreshMeshes(batches, count) {
        pages.length = sorted.length = 0;
        draws = batches;
        activeMaterials = new Set(draws.map(draw => draw.material));
        for (const material of materials)
        {
            material.pages.clear();
        }
        // A visibility change should only re-record the affected range of
        // commands. Keep the scene's draw order, including alpha passes.
        for (let i = 0; i < draws.length; i += 128)
        {
            const page = { draws: draws.slice(i, i + 128), commands: new Map() };
            pages.push(page);
            for (const draw of page.draws)
            {
                draw.page = page;
                draw.pass = materials[draw.material].pass;
                if (scene.sortTransparent && draw.pass === "transparent")
                {
                    draw.depths = new Float32Array(draw.objects.length);
                    draw.objects.forEach((object, index) => sorted.push({ draw, object, index }));
                }
                materials[draw.material].pages.add(page);
            }
        }
        order = new Uint32Array(draws.flatMap(draw => draw.objects));
        // Publishing a chunk changes the indices far more often than their
        // capacity. Keep the same bindings while the new frame fits.
        if (!indices || indices.buffer.size < order.byteLength)
        {
            indices?.buffer.destroy();
            drawIndices?.buffer.destroy();
            const capacity = Math.max(1, order.length * 2);
            indices = storage("Instance indices", capacity * 4);
            drawIndices = scene.shadows ?
                storage("Draw indices", Uint32Array.from({ length: capacity }, (_, i) => i)) : null;
            for (const [stride, item] of drawBuffers)
            {
                item.data?.buffer.destroy();
                item.values = new Float32Array(capacity * stride);
                item.flags = new Uint32Array(item.values.buffer);
                item.data = storage("Depth instances", item.values.byteLength);
            }
            boundRevision = undefined;
        }
        if (order.length)
        {
            queue.writeBuffer(indices.buffer, 0, order);
        }
        if (!models || models.length < count * 48)
        {
            objects?.buffer.destroy();
            const next = new Float32Array(Math.max(count, models?.length / 24 || 0) * 48);
            if (models)
            {
                next.set(models);
            }
            models = next;
            modelFlags = new Uint32Array(models.buffer);
            objects = storage("PerInstanceData", models.byteLength);
            boundRevision = undefined;
        }
        if (boundRevision === undefined)
        {
            for (const material of materials)
            {
                material.revision = undefined;
            }
        }
        let first = 0;
        alphaObjects = new Set();
        for (const draw of draws)
        {
            prepareDraw(draw, first);
            first += draw.objects.length;
            if (materials[draw.material].transparent)
            {
                for (const index of draw.objects)
                {
                    alphaObjects.add(index);
                }
            }
        }
    }
    const transparent = materials.some(material => material.transparent);
    const viewmodel = materials.some(material => material.pass === "viewmodel");
    const mipPasses = [];
    let restoreColor;
    const frameTextures = [];
    let lightsGrid, depth, color, transmission, depthBinding, cloudBinding, fogBinding;
    let tileGrid, tileIndices, tileParams, lightDispatch;
    let preDepth, preSamples, captureResources;
    let skyFill, skyClouds, skyDither, skySun, skyCompose, toneMap, skyColor, skyLayer, sunColor, viewDepth;
    // Mesh bindings survive transform updates. Re-record only when resizing
    // or a change in light count replaces the resources behind those bindings.
    const pages = [];
    function resize(width, height) {
        for (const page of pages)
        {
            page.commands.clear();
        }
        for (const image of frameTextures)
        {
            image.destroy();
        }
        frameTextures.length = 0;
        function target(label, format, scale = 1, usage = imageUsage, levels = 1, samples = 1) {
            const image = texture(label, format, Math.max(1, Math.ceil(width * scale)), Math.max(1, Math.ceil(height * scale)), usage, levels, samples);
            frameTextures.push(image);
            return image;
        }
        depth = target("Reverse Z", "depth32float");
        if (fog)
        {
            fogBinding = fog.bind({ ...common, data: fogUniform, depthSampler: depth.createView(),
                environmentSampler: irradiance, previousEnvironmentSampler: irradiance });
        }
        const levels = bloom ? Math.min(8, 1 + Math.floor(Math.log2(Math.max(width, height)))) : 1;
        const sceneColor = target("HDR scene", hdr, 1, imageUsage | COPY_SRC | COPY_DST | STORAGE_BINDING, levels);
        color = sceneColor.createView({ mipLevelCount: 1 });
        hasHistory = false;
        const outputs = targets.resize(target, color, depth);
        restoreColor = restore && restore.bind({ ...common, colorSampler: color });
        measureBinding = bind(measure, 0, { 0: histogram, 1: color, 30: meter });
        if (transparent || geometryPasses.length)
        {
            const levels = Math.min(8, 1 + Math.floor(Math.log2(Math.max(width, height))));
            transmission = target("Refraction", hdr, 1, COPY_DST | imageUsage, levels);
            const mip = baseMipLevel => transmission.createView({ baseMipLevel, mipLevelCount: 1 });
            mipPasses.length = 0;
            for (let i = 1; i < levels; ++i)
            {
                mipPasses.push({ output: mip(i), apply: copy.bind({ ...common, colorSampler: mip(i - 1) }) });
            }
        }
        if (transparent || linearPrepass || postDepth)
        {
            viewDepth = target("View depth", shadowFormat).createView();
            depthBinding = depthPipeline.bind({ frame, depthSampler: depth.createView() });
        }
        if (sky)
        {
            skyColor = target("Atmosphere", hdr, .5).createView();
            skyLayer = target("Clouds", hdr, scene.graphics.cloudsResolutionMultiplier).createView();
            sunColor = target("Solar disk", hdr, 128 / width).createView();
            const inputs = { ...sky.resources, skySampler: skyColor, sunSampler: sunColor, cloudsSampler: skyLayer };
            skyFill = sky.fill.bind(inputs);
            skyClouds = sky.clouds.bind(inputs);
            skyDither = sky.dither && sky.dither.bind(inputs);
            skySun = sky.sun.bind(inputs);
            skyCompose = sky.compose.bind(inputs);
            cloudBinding = sky.blit.bind({ ...common, colorSampler: skyLayer });
        }
        const cols = Math.ceil(width / 16), rows = Math.ceil(height / 16);
        // Capture faces use their own camera. Transparent fragments can be
        // closer than the opaque depth interval used by ComputeLightCulling.
        const tiles = new Uint32Array(Math.max(32 * 32, cols * rows) * 2);
        for (let i = 1; i < tiles.length; i += 2)
        {
            tiles[i] = lightCount > 128 ? lightCount | 0x80000000 : lightCount;
        }
        lightsGrid?.buffer.destroy();
        lightsGrid = storage("Light tiles", tiles);
        tileGrid?.buffer.destroy();
        tileIndices?.buffer.destroy();
        tileParams?.buffer.destroy();
        lightDispatch = null;
        if (lightPipeline && lightCount > 1)
        {
            tileGrid = storage("Culled tiles", cols * rows * 8);
            tileIndices = storage("Tile light indices", cols * rows * 128 * 4);
            const constants = new Uint32Array(24);
            constants.set([width, height, cols, rows, lightCount], 16);
            tileParams = uniform("Light culling", constants);
            const sets = [bind(lightPipeline, 0, { 0: light, 30: tileParams }),
                bind(lightPipeline, 1, { 0: tileIndices, 1: tileGrid, 2: viewDepth }), bind(lightPipeline, 2, { 0: frame })];
            lightDispatch = encoder => {
                const pass = encoder.beginComputePass({ label: "Light culling" });
                pass.setPipeline(lightPipeline);
                sets.forEach((group, i) => pass.setBindGroup(i, group));
                pass.dispatchWorkgroups(cols, rows);
                pass.end();
            };
        }
        const surfaces = new Map([["LinearDepth", viewDepth]]);
        function connect(pass) {
            const inputs = { ...pass.resources, light };
            for (const [slot, name] of Object.entries(pass.inputs))
            {
                inputs[slot] ??= surfaces.get(name);
            }
            return pass.pipeline.bind(inputs);
        }
        function prepare(passes) {
            for (const pass of passes)
            {
                pass.apply = connect(pass);
                pass.output = target(pass.target, pass.format, pass.scale).createView();
                surfaces.set(pass.target, pass.output);
            }
        }
        if (prepass)
        {
            preDepth = outputs.depth;
            preSamples = target("Prepass reverse Z", prepassFormat, 1,
                multi ? RENDER_ATTACHMENT : imageUsage, 1, targets.samples).createView();
            const sampled = multi ? outputs.raw : preSamples;
            surfaces.set("DepthBuffer", sampled).set("HalfDepth", sampled);
            prepare(screenPasses);
        }
        surfaces.set("Main", color).set("Secondary", transmission?.createView()).set("DepthBuffer", outputs.raw)
            .set("MotionVectors", outputs.motion).set(scene.surface, outputs.surface).set(scene.fallback, outputs.fallback);
        prepare(geometryPasses);
        for (const pass of geometryPasses)
        {
            if (pass.target === "Main")
            {
                pass.output = color;
            }
        }
        if (motion)
        {
            surfaces.set("Main", color);
            motion.apply = connect(motion);
            motion.output = target("Motion blur", hdr, 1, imageUsage | COPY_SRC);
        }
        const shared = { ...common, light, lights: light, lightsGrid,
            culledLights, ...shadows.resources(lightCount), g_contactShadowDepth: contact ? viewDepth : white,
            g_brdfSampler: brdf, g_aoSampler: surfaces.get("g_AO") ?? white,
            g_irradianceCubemap: irradiance, g_envCubemap: specular, g_sheenEnvCubemap: sheen,
            g_transmissionFramebufferSampler: transmission?.createView() };
        const opaqueDepth = depthTexture || surfaces.get(scene.sceneDepth);
        bindMeshes = (all = true) => {
            const { revisions, revision } = assets.materialTextures;
            boundRevision = revision;
            boundProbes = probes.resources.reflectionProbes;
            if (all)
            {
                for (const material of materials)
                {
                    material.revision = undefined;
                    material.apply = null;
                }
            }
            shared.data = objects;
            shared.instanceIndices = indices;
            Object.assign(shared, probes.resources);
            captureResources = { ...shared, g_aoSampler: white, g_contactShadowDepth: white, g_sceneDepthSampler: white };
            for (const index of activeMaterials)
            {
                const material = materials[index];
                if (!all && material.revision === revisions[index])
                {
                    continue;
                }
                material.revision = revisions[index];
                if (material.coverage)
                {
                    material.depth = material.coverage.bind({ ...common, ...material.resources, instanceIndices: indices, data: objects });
                }
                material.shadow?.invalidate?.();
                for (const { commands } of material.pages)
                {
                    commands.delete(material.pass);
                    // Retire old bindings without invalidating the shadow texels.
                    if (material.coverage)
                    {
                        commands.delete("depth");
                    }
                    if (material.shadow?.invalidate)
                    {
                        for (const key of commands.keys())
                        {
                            if (key.startsWith("shadow") || key.startsWith("moving"))
                            {
                                commands.delete(key);
                            }
                        }
                    }
                }
                const sceneDepth = material.transparent ? viewDepth : opaqueDepth;
                const tiled = lightDispatch && !material.transparent;
                material.apply = material.pipeline.bind({ ...shared, ...material.resources, g_sceneDepthSampler: sceneDepth,
                    lightsGrid: tiled ? tileGrid : lightsGrid, culledLights: tiled ? tileIndices : culledLights });
            }
        };
        bindMeshes();
        const colorSampler = bloom ? prepareBloom(sceneColor,
            target("Bloom", hdr, 1, TEXTURE_BINDING | STORAGE_BINDING, Math.max(1, levels - 1))) : color;
        surfaces.set("Main", colorSampler).set("AverageLuminance", luminance);
        prepare(postPasses);
        toneMap = connect(tone);
        return sceneColor;
    }

    let previousSky, previousSources = new Uint32Array();
    const priorCamera = new Float32Array(32);
    function update(view) {
        queue.writeBuffer(previousFrame.buffer, 0, hasHistory ? lastFrame : view.frame);
        lastFrame.set(view.frame);
        queue.writeBuffer(frame.buffer, 0, view.frame);
        if (bones && view.bones.byteLength)
        {
            queue.writeBuffer(bones.buffer, 0, view.bones);
        }
        // ECS slots may be reused by a new chunk. Track the model currently
        // on screen, including the previous model while a replacement streams.
        const resident = assets.streaming.sources;
        for (let i = 0; i < resident.length; ++i)
        {
            const start = i * 16, index = i * 48;
            models.copyWithin(index + 28, index, index + 16);
            modelFlags[index + 44] = modelFlags[index + 21];
            modelFlags[index + 45] = hasHistory && previousSources[i] === resident[i] ? 1 : 0;
            modelFlags[index + 46] = alphaObjects.has(i) ? 1 : 0;
            models.set(view.models.subarray(start, start + 16), index);
            modelFlags[index + 21] = resident[i] === view.sources[i] ? view.skeletons[i] : 0xffffffff;
            modelFlags[index + 23] = 0xffffffff;
        }
        if (previousSources.length !== resident.length)
        {
            previousSources = new Uint32Array(resident.length);
        }
        previousSources.set(resident);
        queue.writeBuffer(objects.buffer, 0, models, 0, resident.length * 48);
        if (view.lights.byteLength)
        {
            queue.writeBuffer(light.buffer, 0, view.lights);
        }
        if (fog)
        {
            queue.writeBuffer(fogUniform.buffer, 32, view.fogSun);
        }
        for (const [stride, { values, flags, data }] of drawBuffers)
        {
            for (let i = 0; i < order.length; ++i)
            {
                const index = order[i] * 48;
                values.set(models.subarray(index, index + 16), i * stride);
                flags[i * stride + 21] = modelFlags[index + 21];
            }
            if (order.length)
            {
                queue.writeBuffer(data.buffer, 0, values, 0, order.length * stride);
            }
        }
        if (sky && view.sky && (!previousSky || view.sky.some((value, i) => value !== previousSky[i])))
        {
            previousSky = view.sky.slice();
            queue.writeBuffer(skyUniform.buffer, 0, view.sky);
        }
    }
    function renderBatch(pass, batch, selection, start = 0, limit = selection.length) {
        pass.setVertexBuffer(0, batch.buffer, batch.vertexOffset, batch.skinOffset - batch.vertexOffset);
        if (batch.skinOffset !== batch.indexOffset)
        {
            pass.setVertexBuffer(1, batch.buffer, batch.skinOffset, batch.indexOffset - batch.skinOffset);
        }
        pass.setIndexBuffer(batch.buffer, "uint32", batch.indexOffset);
        for (let first = start; first < limit;)
        {
            const level = selection[first];
            let end = first + 1;
            while (end < limit && selection[end] === level)
            {
                ++end;
            }
            if (level)
            {
                const range = batch.lods?.[level - 1];
                const offset = range ? (range.offset - batch.indexOffset) / 4 : 0;
                pass.drawIndexed(range?.count ?? batch.count, end - first, offset, 0, batch.first + first);
            }
            first = end;
        }
    }
    function recordMeshes(draws, kind, slot) {
        const isShadow = kind === "shadow" || kind === "moving";
        const isDepth = isShadow || kind === "depth";
        let pass;
        for (const batch of draws)
        {
            if (isShadow ? !batch.casters[slot] || batch.moving !== (kind === "moving") : !batch.pixels)
            {
                continue;
            }
            const material = materials[batch.material];
            const apply = isShadow ? material.shadow : isDepth ? material.depth :
                material.pass === kind && material.apply;
            if (!apply)
            {
                continue;
            }
            pass ??= device.createRenderBundleEncoder({
                label: kind, colorFormats: isDepth ? [isShadow ? shadowFormat : prepassFormat] : targets.formats,
                depthStencilFormat: "depth32float", sampleCount: isShadow ? 1 : targets.samples
            });
            apply(pass, slot);
            renderBatch(pass, batch, isShadow ? batch.shadows[slot] : batch.visible);
        }
        return pass?.finish();
    }
    function drawMeshes(pass, kind, slot) {
        // Transparent instances may interleave across meshes and chunks.
        // Use per-camera depth and the same deterministic tie break as RenderSceneNode.
        if (kind === "transparent" && sorted.length)
        {
            sorted.sort((a, b) => b.draw.depths[b.index] - a.draw.depths[a.index] ||
                a.object - b.object || a.draw.first - b.draw.first);
            let previous;
            for (const { draw, index } of sorted)
            {
                if (!draw.visible[index])
                {
                    continue;
                }
                if (previous !== draw.material)
                {
                    materials[draw.material].apply(pass);
                    previous = draw.material;
                }
                renderBatch(pass, draw, draw.visible, index, index + 1);
            }
            pass.end();
            return;
        }
        const key = kind + (slot ?? "");
        const bundles = [];
        for (const { commands, draws } of pages)
        {
            if (!commands.has(key))
            {
                commands.set(key, recordMeshes(draws, kind, slot));
            }
            const bundle = commands.get(key);
            if (bundle)
            {
                bundles.push(bundle);
            }
        }
        if (bundles.length)
        {
            pass.executeBundles(bundles);
        }
        if (slot === undefined)
        {
            pass.end();
        }
    }
    const ui = programs.ui && await program("ui", null, format);
    let uiBindings, uiTransform, uiVertexBuffer, uiIndexBuffer;
    function drawOverlay(pass, frame) {
        const [atlas, width, height, vtx, vBytes, idx, iBytes, cmd, count] = frame;
        const heap = frame.buffer;
        if (!uiBindings)
        {
            const font = texture("ImGui fonts", "rgba8unorm", width, height, COPY_DST | TEXTURE_BINDING);
            queue.writeTexture({ texture: font }, new Uint8Array(heap, atlas, width * height * 4),
                { bytesPerRow: width * 4 }, [width, height]);
            uiTransform = uniform("ImGui projection", 16);
            uiBindings = ui.bind({ pc: uiTransform, sTexture: font.createView(), sailorLinear: linear });
        }
        function upload(previous, usage, offset, bytes) {
            if (!previous || previous.size < bytes)
            {
                previous?.destroy();
                previous = buffer("ImGui geometry", usage, bytes + 16384);
            }
            queue.writeBuffer(previous, 0, heap, offset, bytes);
            return previous;
        }
        uiVertexBuffer = upload(uiVertexBuffer, VERTEX, vtx, vBytes);
        uiIndexBuffer = upload(uiIndexBuffer, INDEX, idx, iBytes);
        queue.writeBuffer(uiTransform.buffer, 0, new Float32Array([
            2 / (canvas.clientWidth || canvas.width), -2 / (canvas.clientHeight || canvas.height), -1, 1]));
        uiBindings(pass);
        pass.setVertexBuffer(0, uiVertexBuffer);
        pass.setIndexBuffer(uiIndexBuffer, "uint16");
        const draws = new Uint32Array(heap, cmd, count * 7);
        for (let i = 0; i < draws.length; i += 7)
        {
            pass.setScissorRect(draws[i + 3], draws[i + 4], draws[i + 5], draws[i + 6]);
            pass.drawIndexed(draws[i], 1, draws[i + 1], draws[i + 2]);
        }
        pass.end();
    }
    let sceneColor, lastBatches, historyRevision;
    return function draw(view, batches) {
        const { width, height } = canvas;
        const changed = batches !== lastBatches;
        if (changed)
        {
            lastBatches = batches;
            refreshMeshes(batches.map(batch => ({ ...batch })), view.sources.length);
        }
        if (historyRevision !== view.history)
        {
            historyRevision = view.history;
            hasHistory = false;
        }
        const shadowChanged = cull(view, draws, models, changed);
        for (let i = 0; i < draws.length; ++i)
        {
            batches[i].pixels = Math.max(batches[i].pixels, draws[i].pixels);
        }
        const count = view.lights.length / 24;
        const lightsChanged = count !== lightCount;
        if (lightsChanged)
        {
            light?.buffer.destroy();
            culledLights?.buffer.destroy();
            lightCount = count;
            light = storage("LightData", Math.max(1, count) * 96);
            culledLights = storage("Visible lights", Uint32Array.from({ length: count }, (_, i) => i));
        }
        if (shadows.configure(view, shadowChanged) || lightsChanged || depth.width !== width || depth.height !== height)
        {
            sceneColor = resize(width, height);
        }
        else if (changed || boundProbes !== probes.resources.reflectionProbes || boundRevision !== assets.materialTextures.revision)
        {
            bindMeshes(boundProbes !== probes.resources.reflectionProbes);
        }
        update(view);
        const encoder = device.createCommandEncoder();
        function render(label, view, load = false, depthView, loadDepth = false) {
            return encoder.beginRenderPass({ label, colorAttachments: [{ view, loadOp: load ? "load" : "clear",
                clearValue: [0, 0, 0, 1], storeOp: "store" }], depthStencilAttachment: depthView && {
                view: depthView, depthLoadOp: loadDepth ? "load" : "clear", depthClearValue: 0, depthStoreOp: "store" } });
        }
        function triangle(pass, apply) {
            apply(pass);
            pass.setVertexBuffer(0, screen);
            pass.draw(3);
        }
        function full(label, view, apply, load = false) {
            const pass = render(label, view, load);
            triangle(pass, apply);
            pass.end();
        }
        if (sky && filteredMaps.length)
        {
            lightSky(encoder, view.sky, view.solarMinute, () => {
                for (const face of environmentFaces)
                {
                    full("Environment", face.view, face.apply);
                }
                for (const filter of filters)
                {
                    filter(encoder);
                }
            });
        }
        shadows.draw(encoder, view, shadowChanged, drawMeshes);
        const upload = context && probes.draw(encoder, view, (color, depth, camera, resources) => {
            if (sky)
            {
                full("Reflection sky", color, sky.fill.bind({ data: skyUniform, frame: resources.frame }));
            }
            const pass = render("Reflection face", color, !!sky, depth);
            const bindings = [];
            for (const batch of draws)
            {
                const material = materials[batch.material];
                const selection = material.capture && faceSelection(batch, view.models, camera);
                if (!selection)
                {
                    continue;
                }
                const apply = bindings[batch.material] ??= material.capture.bind({
                    ...captureResources, ...resources, ...material.resources });
                apply(pass);
                renderBatch(pass, batch, selection);
            }
            pass.end();
        });
        if (prepass)
        {
            drawMeshes(render("Depth prepass", preSamples, false, preDepth), "depth");
            if (multi)
            {
                targets.resolve(encoder);
            }
            if (linearPrepass)
            {
                full("Scene depth", viewDepth, depthBinding);
            }
            lightDispatch?.(encoder);
            for (const pass of screenPasses)
            {
                full(pass.label, pass.output, pass.apply);
            }
        }
        if (sky)
        {
            full("Atmosphere", skyColor, skyFill);
            const interleave = skyDither && hasHistory && view.frame.subarray(0, 32).every((f, i) => f === priorCamera[i]);
            if (skyDither)
            {
                priorCamera.set(view.frame.subarray(0, 32));
                phase[0] = (phase[0] + 1) % 4;
                queue.writeBuffer(pattern.buffer, 0, phase);
            }
            full("Clouds", skyLayer, interleave ? skyDither : skyClouds, !!interleave);
            full("Sun", sunColor, skySun);
        }
        // Start from a cleared color target and resolve the entire MSAA image
        // once. A load-only sky tile can otherwise retain the last camera's color.
        const opaque = targets.pass(encoder, "Opaque", false, prepass);
        if (sky)
        {
            triangle(opaque, skyCompose);
            triangle(opaque, cloudBinding);
        }
        drawMeshes(opaque, "opaque");
        targets.resolve(encoder);
        if (transparent || postDepth)
        {
            full("View depth", viewDepth, depthBinding);
        }
        if (transmission)
        {
            encoder.copyTextureToTexture({ texture: sceneColor }, { texture: transmission }, [width, height]);
            for (const mip of mipPasses)
            {
                full("Scene mip", mip.output, mip.apply);
            }
        }
        for (const pass of geometryPasses)
        {
            full(pass.label, pass.output, pass.apply);
        }
        if (transparent)
        {
            if (geometryPasses.length && restoreColor)
            {
                full("Restore color", targets.background(), restoreColor);
            }
            drawMeshes(targets.pass(encoder, "Transparent", true, true), "transparent");
            targets.resolve(encoder);
        }
        if (fog)
        {
            full("Atmospheric fog", color, fogBinding, true);
        }
        if (motion)
        {
            full("Motion blur", motion.output.createView(), motion.apply);
            encoder.copyTextureToTexture({ texture: motion.output }, { texture: sceneColor }, [width, height]);
        }
        if (viewmodel)
        {
            if (restoreColor)
            {
                full("Restore viewmodel color", targets.background(), restoreColor);
            }
            drawMeshes(targets.pass(encoder, "Viewmodel", true, true), "viewmodel");
        }
        if (previousBones && view.bones.byteLength)
        {
            encoder.copyBufferToBuffer(bones.buffer, 0, previousBones.buffer, 0, view.bones.byteLength);
        }
        hasHistory = true;
        // Preserve the native histogram and temporal exposure order. The second
        // dispatch clears the bins for the next frame.
        exposure[6] = Math.max(0, view.frame[57]);
        queue.writeBuffer(history.buffer, 0, exposure);
        exposure[9] = 0;
        const eye = encoder.beginComputePass({ label: "Eye adaptation" });
        eye.setPipeline(measure);
        eye.setBindGroup(0, measureBinding);
        eye.dispatchWorkgroups(Math.ceil(width / 32), Math.ceil(height / 32));
        eye.setPipeline(adapt);
        eye.setBindGroup(0, adaptBinding);
        eye.dispatchWorkgroups(1);
        for (const { pipeline, group, x, y } of bloomSteps)
        {
            eye.setPipeline(pipeline);
            eye.setBindGroup(0, group);
            eye.dispatchWorkgroups(x, y);
        }
        eye.end();
        for (const pass of postPasses)
        {
            full(pass.label, pass.output, pass.apply);
        }
        const output = context ? context.getCurrentTexture() : canvas;
        full("Tonemapping", output.createView({ format: display }), toneMap);
        if (ui && view.ui)
        {
            drawOverlay(render("ImGui", output.createView(), true), view.ui);
        }
        queue.submit([encoder.finish()]);
        upload?.destroy();
    };
}
