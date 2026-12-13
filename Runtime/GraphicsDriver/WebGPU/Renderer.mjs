const hdr = "rgba16float";
const shadowSize = 2048;
const vertices = [{ arrayStride: 72, attributes: [3, 3, 2, 4, 3, 3].map((width, i) =>
    ({ shaderLocation: i, offset: [0, 12, 24, 32, 48, 60][i], format: "float32x" + width })) }];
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
const dot = (a, b) => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
const normalize = v => {
    const length = Math.hypot(...v) || 1;
    return v.map(value => value / length);
};
const cross = (a, b) => [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]];

function sunProjection(matrix, sun, camera) {
    const x = normalize(cross(Math.abs(sun[1]) > .99 ? [0, 0, 1] : [0, 1, 0], sun));
    const y = cross(sun, x);
    const radius = 55;
    const center = [0, 1, 2].map(i => camera[12 + i] - camera[8 + i] * radius * .5);
    const snap = value => Math.round(value * shadowSize * .5) * 2 / shadowSize;
    for (let i = 0; i < 3; i++)
    {
        matrix[i * 4] = x[i] / radius;
        matrix[i * 4 + 1] = y[i] / radius;
        matrix[i * 4 + 2] = sun[i] / (radius * 4);
    }
    matrix.set([-snap(dot(center, x) / radius), -snap(dot(center, y) / radius),
        .5 - dot(center, sun) / (radius * 4), 1], 12);
}

// Offsets and integer types come from the actual SPIR-V for this permutation.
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

export async function createRenderer(device, canvas, scene, geometry, programs, load) {
    const context = canvas.getContext("webgpu");
    if (!context)
    {
        throw new Error("Cannot create a WebGPU canvas.");
    }
    const format = navigator.gpu.getPreferredCanvasFormat();
    const display = format + "-srgb";
    context.configure({ device, format, viewFormats: [display] });
    const { queue } = device;
    const { RENDER_ATTACHMENT, TEXTURE_BINDING, STORAGE_BINDING, COPY_SRC, COPY_DST } = GPUTextureUsage;
    const { UNIFORM, STORAGE, VERTEX, INDEX } = GPUBufferUsage;
    const imageUsage = TEXTURE_BINDING | RENDER_ATTACHMENT;
    const texture = (label, format, width, height, usage = imageUsage, mipLevelCount = 1) =>
        device.createTexture({ label, format, size: [width, height], usage, mipLevelCount });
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
    const textures = new Map();
    async function upload({ file, srgb, mips }, limit = device.limits.maxTextureDimension2D) {
        const image = await createImageBitmap(await (await load(file)).blob(), { colorSpaceConversion: "none" });
        const scale = Math.min(1, limit / Math.max(image.width, image.height));
        const width = Math.max(1, Math.round(image.width * scale)), height = Math.max(1, Math.round(image.height * scale));
        const levels = mips ? 1 + Math.floor(Math.log2(Math.max(width, height))) : 1;
        const target = texture(file, srgb ? "rgba8unorm-srgb" : "rgba8unorm", width, height, imageUsage | COPY_DST, levels);
        const source = scale < 1 ? new OffscreenCanvas(width, height) : image;
        if (source !== image)
        {
            source.getContext("2d").drawImage(image, 0, 0, width, height);
        }
        queue.copyExternalImageToTexture({ source }, { texture: target }, [width, height]);
        image.close();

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
        return target.createView();
    }
    function map(info) {
        if (!textures.has(info.file))
        {
            textures.set(info.file, upload(info));
        }
        return textures.get(info.file);
    }
    // Let WebGPU derive each pipeline layout from the translated shader. Bind only
    // resources that survived optimization, including custom material samplers.
    function bind(pipeline, index, resources) {
        const entries = Object.entries(resources).map(([slot, resource]) => ({ binding: +slot, resource }));
        return device.createBindGroup({ layout: pipeline.getBindGroupLayout(index), entries });
    }
    const pipelines = new Map();
    async function program(id, material = null, target = hdr) {
        const key = [id, target, material?.cull, material?.blend, material?.depthTest, material?.depthWrite].join("/");
        if (pipelines.has(key))
        {
            return pipelines.get(key);
        }
        const source = programs[id];
        const blend = id === "ui" || (id === "blit" && target === hdr) ? alpha :
            id === "fog" ? blending.AlphaBlendingPreserveAlpha : blending[material?.blend];
        const description = {
            label: source.name, layout: "auto",
            vertex: { module: module(source.name + " vertex", source.vert.code),
                buffers: id === "ui" ? uiVertices : material ? vertices : fullscreen },
            fragment: { module: module(source.name + " fragment", source.frag.code),
                targets: [{ format: target, blend }] },
            primitive: { cullMode: material?.cull?.toLowerCase() ?? "none" }
        };
        if (material)
        {
            description.depthStencil = { format: "depth32float", depthWriteEnabled: material.depthWrite,
                depthCompare: material.depthTest ? "greater-equal" : "always" };
        }
        const pipeline = device.createRenderPipelineAsync(description).then(gpu => {
            const bindings = source.vert.bindings.concat(source.frag.bindings);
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

    const geometryBuffer = buffer("Shared geometry", VERTEX | INDEX, geometry);
    const order = new Uint32Array(scene.draws.flatMap(draw => draw.objects));
    const indices = storage("Instance indices", order);
    const models = new Float32Array(scene.objects * 48);
    const modelFlags = new Uint32Array(models.buffer);
    const objects = storage("PerInstanceData", models);
    const frame = uniform("FrameData", 240);
    const shadowData = new Float32Array(16);
    const lightsMatrices = storage("LightsMatrices", shadowData);
    let light, culledLights, lightCount;
    const extent = scene.shadows ? shadowSize : 1;
    const shadowFormat = device.features.has("float32-filterable") ? "r32float" : "r16float";
    const shadowColor = texture("Shadow PCF", shadowFormat, extent, extent).createView();
    const shadowDepth = texture("Shadow depth", "depth32float", extent, extent).createView();
    const shadowMatrix = uniform("Shadow projection", shadowData);
    const occlusion = scene.screenPasses.some(pass => pass.target === "g_AO");
    const prepass = scene.materials.some(m => {
        const { vert, frag } = programs[m.program];
        return vert.bindings.concat(frag.bindings).some(b => (occlusion && b.name === "g_aoSampler") ||
            (b.name === "g_sceneDepthSampler" && m.queue !== "Transparent"));
    });
    const readsDepth = pass => Object.values(pass.inputs).includes("LinearDepth");
    const linearPrepass = prepass && (scene.sceneDepth === "LinearDepth" || scene.screenPasses.some(readsDepth));
    const postDepth = scene.postPasses.some(readsDepth) || readsDepth(scene.exposure);
    const drawIndices = (scene.shadows || prepass) && storage("Draw indices", order.map((_, i) => i));
    const drawBuffers = new Map();
    const depthPipeline = programs.linearize && await program("linearize", null, shadowFormat);
    const screen = buffer("Fullscreen triangle", VERTEX, new Float32Array([
        -1, 1, 0, 0, 0,  -1, -3, 0, 0, 2,  3, 1, 0, 2, 0
    ]));
    const brdf = texture("BRDF LUT", hdr, 128, 128, STORAGE_BINDING | TEXTURE_BINDING).createView();
    const compute = source => device.createComputePipelineAsync({ layout: "auto", label: source.name,
        compute: { module: module(source.name, source.comp.code) } });
    const integrate = await compute(programs.brdf);
    const setup = device.createCommandEncoder();
    const lut = setup.beginComputePass({ label: "BRDF LUT" });
    lut.setPipeline(integrate);
    lut.setBindGroup(0, bind(integrate, 0, { 0: brdf }));
    lut.dispatchWorkgroups(16, 16);
    lut.end();
    queue.submit([setup.finish()]);

    const volumes = scene.sky && new Uint8Array(await (await load("Clouds.bin")).arrayBuffer());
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
    const common = { frame, sailorLinear: linear, sailorRepeat: repeat };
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
    const postPasses = await Promise.all(scene.postPasses.map(screenPass));
    const skyUniform = uniform("Sky", 128);
    const sky = scene.sky && {
        blit: await program("blit"),
        fill: await program("skyFILL"), clouds: await program("skyCLOUDS"),
        sun: await program("skySUN"), compose: await program("skyCOMPOSE"),
        resources: { ...common, data: skyUniform, cloudsMapSampler: await map(scene.sky),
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
    const dirt = bloom?.dirt ? await upload(bloom.dirt, 1024) : white;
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
    const environment = cube("Distant environment", 64, RENDER_ATTACHMENT | COPY_SRC);
    const environmentView = environment.createView({ dimension: "cube" });
    const environmentFaces = [];
    const filters = [];
    async function filterEnvironment(name, source, size, levels = 1) {
        const required = (scene.fog && name === "g_irradianceCubemap") ||
            scene.materials.some(m => programs[m.program].frag.bindings.some(b => b.name === name));
        if (!sky || !required)
        {
            return environmentView;
        }
        const output = cube(name, size, STORAGE_BINDING | COPY_DST, levels);
        const pipeline = await compute(source);
        // The base specular level is the unfiltered sky. Bind one writable
        // array view per roughness, in place of Vulkan's array of images.
        if (levels > 1)
        {
            filters.push(encoder =>
                encoder.copyTextureToTexture({ texture: environment }, { texture: output }, [size, size, 6]));
        }
        for (let level = levels > 1 ? 1 : 0; level < levels; ++level)
        {
            const view = output.createView({ dimension: "2d-array", baseMipLevel: level, mipLevelCount: 1 });
            const resources = { 0: environmentView, 1: view, 31: linear };
            if (level)
            {
                resources[30] = uniform("Roughness", new Float32Array([0, level / (levels - 1), 0, 0]));
            }
            const group = bind(pipeline, 0, resources);
            const n = Math.ceil((size >> level) / 16);
            filters.push(encoder => {
                const pass = encoder.beginComputePass({ label: source.name });
                pass.setPipeline(pipeline);
                pass.setBindGroup(0, group);
                pass.dispatchWorkgroups(n, n, 6);
                pass.end();
            });
        }
        return output.createView({ dimension: "cube" });
    }
    const irradiance = await filterEnvironment("g_irradianceCubemap", programs.irradiance, 16);
    const fog = scene.fog && await program("fog");
    const fogData = fog && new Float32Array(24);
    if (fog)
    {
        fogData.set(scene.fog.density);
        fogData.set(scene.fog.scattering, 4);
        fogData[7] = 1; // Only the current environment is resident.
    }
    const fogUniform = fog && uniform("FogData", fogData);
    const specular = await filterEnvironment("g_envCubemap", programs.specular, 64, 7);
    const sheen = await filterEnvironment("g_sheenEnvCubemap", programs.sheen, 64, 7);
    if (sky)
    {
        // Render the same atmospheric shader along each cubemap face.
        for (const direction of [[1,0,0], [-1,0,0], [0,1,0], [0,-1,0], [0,0,1], [0,0,-1]])
        {
            const z = direction.map(v => -v);
            const up = [0, direction[1] ? 0 : 1, direction[1] || 0];
            const x = cross(up, z), y = cross(z, x);
            const face = new Float32Array(60);
            face.set([x[0],y[0],z[0],0, x[1],y[1],z[1],0, x[2],y[2],z[2],0, 0,0,0,1]);
            face.set([1,0,0,0, 0,1,0,0, 0,0,0,-1, 0,0,.1,0], 16);
            face.set([1,0,0,0, 0,1,0,0, 0,0,0,10, 0,0,-1,0], 32);
            const view = environment.createView({ dimension: "2d", baseArrayLayer: environmentFaces.length, arrayLayerCount: 1 });
            environmentFaces.push({ view, apply: sky.fill.bind({ data: skyUniform, frame: uniform("Cubemap face", face) }) });
        }
    }
    // Depth and shadow permutations use different instance strides. Keep one
    // entry per draw instance so that submeshes may have different alpha masks.
    async function depthPass(id, cull, resources) {
        if (!id)
        {
            return null;
        }
        const pipeline = await program(id, { cull, depthWrite: true, depthTest: true }, shadowFormat);
        const stride = pipeline.bindings.find(binding => binding.name === "data").stride / 4;
        if (!drawBuffers.has(stride))
        {
            const values = new Float32Array(order.length * stride);
            drawBuffers.set(stride, { values, flags: new Uint32Array(values.buffer), data: storage("Depth instances", values) });
        }
        return pipeline.bind({ ...common, ...resources, shadow: shadowMatrix, PushConstants: shadowMatrix,
            instanceIndices: drawIndices, data: drawBuffers.get(stride).data });
    }
    const materials = await Promise.all(scene.materials.map(async material => {
        const pipeline = await program(material.program, material);
        const uniforms = { ...material.uniforms };
        const resources = {};
        for (const [name, texture] of Object.entries(material.textures))
        {
            uniforms[name] = 1;
            resources["sailor_" + name] = resources[name] = await map(texture);
            resources["sailorSampler_" + name] = sampler(texture);
        }
        const block = pipeline.bindings.find(binding => binding.group === 3 && binding.slot === 0 && binding.fields);
        if (block)
        {
            resources[block.name] = (block.uniform ? uniform : storage)("Material", pack(block, uniforms));
        }
        const shadow = await depthPass(material.shadow, material.shadow?.endsWith("Masked") ? "None" : "Back", resources);
        const depth = prepass && await depthPass(material.depth, material.cull, resources);
        return { pipeline, resources, shadow, depth, transparent: material.queue === "Transparent" };
    }));
    let first = 0;
    const draws = scene.draws.map(draw => {
        const batch = { ...draw, first };
        const material = scene.materials[draw.material];
        const alpha = material.uniforms.baseColorFactor?.[3] ?? 1;
        const cutoff = material.uniforms.alphaCutoff?.[0] ?? .5;
        const baseColor = material.textures.baseColorSampler ? 1 : 0;
        for (const id of [material.shadow, prepass && material.depth])
        {
            if (!id)
            {
                continue;
            }
            const stride = programs[id].vert.bindings.find(binding => binding.name === "data").stride / 4;
            const { values, flags } = drawBuffers.get(stride);
            for (let i = first; i < first + draw.objects.length; ++i)
            {
                const offset = i * stride;
                flags[offset + 21] = 0xffffffff;
                if (stride === 24)
                {
                    // DepthOnly stores the effective cutoff, as in DepthPrepassNode.
                    flags[offset + 20] = baseColor;
                    values[offset + 22] = alpha > 1e-6 ? cutoff / alpha : 2;
                }
                else if (stride === 32)
                {
                    values[offset + 28] = alpha;
                    flags[offset + 29] = baseColor;
                    values[offset + 30] = cutoff;
                }
            }
        }
        first += draw.objects.length;
        return batch;
    });
    const transparent = materials.some(material => material.transparent);
    const frameTextures = [];
    let lightsGrid, depth, color, transmission, depthBinding, cloudBinding, fogBinding;
    let preDepth, preSamples;
    let skyFill, skyClouds, skySun, skyCompose, toneMap, skyColor, skyLayer, sunColor, viewDepth;
    // Mesh bindings survive transform updates. Re-record only when resizing
    // or a change in light count replaces the resources behind those bindings.
    const bundles = new Map();
    function resize(width, height) {
        bundles.clear();
        for (const image of frameTextures)
        {
            image.destroy();
        }
        frameTextures.length = 0;
        function target(label, format, scale = 1, usage = imageUsage, levels = 1) {
            const image = texture(label, format, Math.max(1, Math.ceil(width * scale)), Math.max(1, Math.ceil(height * scale)), usage, levels);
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
        const sceneColor = target("HDR scene", hdr, 1, imageUsage | COPY_SRC | STORAGE_BINDING, levels);
        color = sceneColor.createView({ mipLevelCount: 1 });
        measureBinding = bind(measure, 0, { 0: histogram, 1: color, 30: meter });
        if (transparent)
        {
            transmission = target("Refraction", hdr, 1, COPY_DST | TEXTURE_BINDING);
        }
        if (transparent || linearPrepass || postDepth)
        {
            viewDepth = target("View depth", shadowFormat).createView();
            depthBinding = depthPipeline.bind({ frame, depthSampler: depth.createView() });
        }
        if (sky)
        {
            skyColor = target("Atmosphere", hdr, .5).createView();
            skyLayer = target("Clouds", hdr, .25).createView();
            sunColor = target("Solar disk", hdr, 128 / width).createView();
            const inputs = { ...sky.resources, skySampler: skyColor, sunSampler: sunColor, cloudsSampler: skyLayer };
            skyFill = sky.fill.bind(inputs);
            skyClouds = sky.clouds.bind(inputs);
            skySun = sky.sun.bind(inputs);
            skyCompose = sky.compose.bind(inputs);
            cloudBinding = sky.blit.bind({ ...common, colorSampler: skyLayer });
        }
        const tiles = new Uint32Array(Math.ceil(width / 16) * Math.ceil(height / 16) * 2);
        for (let i = 1; i < tiles.length; i += 2)
        {
            tiles[i] = lightCount;
        }
        lightsGrid?.buffer.destroy();
        lightsGrid = storage("Light tiles", tiles);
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
            preDepth = linearPrepass ? depth.createView() : target("AO depth", "depth32float", .5, RENDER_ATTACHMENT).createView();
            preSamples = target("AO reverse Z", shadowFormat, linearPrepass ? 1 : .5).createView();
            surfaces.set("DepthBuffer", preSamples).set("HalfDepth", preSamples);
            prepare(screenPasses);
        }
        const shared = { ...common, data: objects, instanceIndices: indices, light, lights: light, lightsGrid,
            culledLights, lightsMatrices, shadowMaps: shadowColor, g_brdfSampler: brdf, g_aoSampler: surfaces.get("g_AO") ?? white,
            g_irradianceCubemap: irradiance, g_envCubemap: specular, g_sheenEnvCubemap: sheen,
            g_transmissionFramebufferSampler: transmission?.createView() };
        for (const material of materials)
        {
            const sceneDepth = material.transparent ? viewDepth : depthTexture || surfaces.get(scene.sceneDepth);
            material.apply = material.pipeline.bind({ ...shared, ...material.resources, g_sceneDepthSampler: sceneDepth });
        }
        const colorSampler = bloom ? prepareBloom(sceneColor,
            target("Bloom", hdr, 1, TEXTURE_BINDING | STORAGE_BINDING, Math.max(1, levels - 1))) : color;
        surfaces.set("Main", colorSampler).set("AverageLuminance", luminance);
        prepare(postPasses);
        toneMap = connect(tone);
        return sceneColor;
    }

    let previousSky;
    function update(view) {
        queue.writeBuffer(frame.buffer, 0, view.frame);
        for (let i = 0; i < scene.objects; ++i)
        {
            const start = i * 16, index = i * 48;
            models.copyWithin(index + 28, index, index + 16);
            models.set(view.models.subarray(start, start + 16), index);
            modelFlags[index + 21] = modelFlags[index + 23] = 0xffffffff;
        }
        queue.writeBuffer(objects.buffer, 0, models);
        if (view.lights.byteLength)
        {
            queue.writeBuffer(light.buffer, 0, view.lights);
        }
        if (fog)
        {
            queue.writeBuffer(fogUniform.buffer, 32, view.fogSun);
        }
        if (scene.shadows && view.shadowLight < lightCount)
        {
            const offset = view.shadowLight * 24 + 8;
            const sun = Array.from(view.lights.subarray(offset, offset + 3), v => -v);
            sunProjection(shadowData, sun, view.camera);
            queue.writeBuffer(lightsMatrices.buffer, 0, shadowData);
            queue.writeBuffer(shadowMatrix.buffer, 0, shadowData);
        }
        for (const [stride, { values, data }] of drawBuffers)
        {
            for (let i = 0; i < order.length; ++i)
            {
                const index = order[i] * 48;
                values.set(models.subarray(index, index + 16), i * stride);
            }
            queue.writeBuffer(data.buffer, 0, values);
        }
        if (sky && view.sky && (!previousSky || view.sky.some((value, i) => value !== previousSky[i])))
        {
            previousSky = view.sky.slice();
            queue.writeBuffer(skyUniform.buffer, 0, view.sky);
            return true;
        }
        return false;
    }
    function recordMeshes(kind) {
        const isDepth = kind === "shadow" || kind === "depth";
        const pass = device.createRenderBundleEncoder({
            label: kind, colorFormats: [isDepth ? shadowFormat : hdr], depthStencilFormat: "depth32float"
        });
        for (const batch of draws)
        {
            const material = materials[batch.material];
            const apply = isDepth ? material[kind] :
                material.transparent === (kind === "transparent") && material.apply;
            if (!apply)
            {
                continue;
            }
            apply(pass);
            pass.setVertexBuffer(0, geometryBuffer, batch.vertexOffset, batch.indexOffset - batch.vertexOffset);
            pass.setIndexBuffer(geometryBuffer, "uint32", batch.indexOffset, batch.count * 4);
            pass.drawIndexed(batch.count, batch.objects.length, 0, 0, batch.first);
        }
        return pass.finish();
    }
    function drawMeshes(pass, kind) {
        if (!bundles.has(kind))
        {
            bundles.set(kind, recordMeshes(kind));
        }
        pass.executeBundles([bundles.get(kind)]);
        pass.end();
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
    let sceneColor;
    return { draw(view) {
        const { width, height } = canvas;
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
        if (lightsChanged || depth.width !== width || depth.height !== height)
        {
            sceneColor = resize(width, height);
        }
        const refreshEnvironment = update(view);
        const encoder = device.createCommandEncoder();
        function render(label, view, load = false, depthView, loadDepth = false) {
            return encoder.beginRenderPass({ label, colorAttachments: [{ view, loadOp: load ? "load" : "clear",
                clearValue: [0, 0, 0, 1], storeOp: "store" }], depthStencilAttachment: depthView && {
                view: depthView, depthLoadOp: loadDepth ? "load" : "clear", depthClearValue: 0, depthStoreOp: "store" } });
        }
        function full(label, view, apply, load = false) {
            const pass = render(label, view, load);
            apply(pass);
            pass.setVertexBuffer(0, screen);
            pass.draw(3);
            pass.end();
        }
        if (refreshEnvironment)
        {
            for (const face of environmentFaces)
            {
                full("Environment", face.view, face.apply);
            }
            for (const filter of filters)
            {
                filter(encoder);
            }
        }
        if (scene.shadows && view.shadowLight < lightCount)
        {
            drawMeshes(render("Shadows", shadowColor, false, shadowDepth), "shadow");
        }
        if (prepass)
        {
            drawMeshes(render("Depth prepass", preSamples, false, preDepth), "depth");
            if (linearPrepass)
            {
                full("Scene depth", viewDepth, depthBinding);
            }
            for (const pass of screenPasses)
            {
                full(pass.label, pass.output, pass.apply);
            }
        }
        if (sky)
        {
            full("Atmosphere", skyColor, skyFill);
            full("Clouds", skyLayer, skyClouds);
            full("Sun", sunColor, skySun);
            full("Sky", color, skyCompose);
            full("Cloud composition", color, cloudBinding, true);
        }
        drawMeshes(render("Opaque", color, !!sky, depth.createView()), "opaque");
        if (transparent || postDepth)
        {
            full("View depth", viewDepth, depthBinding);
        }
        if (transparent)
        {
            encoder.copyTextureToTexture({ texture: sceneColor }, { texture: transmission }, [width, height]);
            drawMeshes(render("Transparent", color, true, depth.createView(), true), "transparent");
        }
        if (fog)
        {
            full("Atmospheric fog", color, fogBinding, true);
        }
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
        const output = context.getCurrentTexture();
        full("Tonemapping", output.createView({ format: display }), toneMap);
        if (ui && view.ui)
        {
            drawOverlay(render("ImGui", output.createView(), true), view.ui);
        }
        queue.submit([encoder.finish()]);
    }};
}
