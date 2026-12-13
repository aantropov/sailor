// Match SkyNode's environment capture policy. Cloud motion and the visible
// sky still use current parameters on every frame.
export function environmentLighting(cacheEnabled, outputs, cube) {
    let anchor, minute = -1;
    const cache = new Map();
    const radiance = [4, 5, 6, 8, 9, 10, 29];
    function copy(encoder, from, to) {
        from.forEach((texture, i) => {
            for (let mipLevel = 0; mipLevel < texture.mipLevelCount; ++mipLevel)
            {
                const size = texture.width >> mipLevel;
                encoder.copyTextureToTexture({ texture, mipLevel }, { texture: to[i], mipLevel }, [size, size, 6]);
            }
        });
    }
    return (encoder, sky, time, capture) => {
        time = time < 0 ? -1 : time % 1440;
        if (time < 0 || minute < 0)
        {
            minute = time;
        }
        const elapsed = Math.abs(time - minute);
        const sun = sky[1] < .85;
        if (anchor && sun === (anchor[1] < .85) && Math.min(elapsed, 1440 - elapsed) < 30 &&
            radiance.every(i => anchor[i] === sky[i]) && (!sun ||
            anchor[0] * sky[0] + anchor[1] * sky[1] + anchor[2] * sky[2] > Math.cos(Math.PI / 36) + 1e-7))
        {
            return;
        }
        anchor = sky.slice(0, 30);
        minute = time;
        if (!cacheEnabled)
        {
            capture();
            return;
        }
        const key = [sun ? sky.subarray(0, 3) : "night", ...radiance.map(i => sky[i])].join("/");
        let saved = cache.get(key);
        if (saved)
        {
            cache.delete(key);
            copy(encoder, saved, outputs);
        }
        else
        {
            capture();
            if (cache.size === 4)
            {
                const oldest = cache.keys().next().value;
                saved = cache.get(oldest);
                cache.delete(oldest);
            }
            saved ??= outputs.map(image => cube("Cached " + image.label, image.width,
                GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST, image.mipLevelCount));
            copy(encoder, outputs, saved);
        }
        cache.set(key, saved);
    };
}

// Face order and axes match textureCube and ComputeEnvMap_IBL.shader.
// WebGPU's first raster row is the top of a face. This reverses winding.
const axes = [
    [[0,0,-1], [0,1,0], [-1,0,0]], [[0,0,1], [0,1,0], [1,0,0]],
    [[1,0,0], [0,0,-1], [0,-1,0]], [[1,0,0], [0,0,1], [0,1,0]],
    [[1,0,0], [0,1,0], [0,0,-1]], [[-1,0,0], [0,1,0], [0,0,1]]
];

export function cubeFrame(index, size, position = [0,0,0], time = 0) {
    const [x, y, z] = axes[index];
    const offset = a => -(a[0] * position[0] + a[1] * position[1] + a[2] * position[2]);
    const face = new Float32Array(60);
    face.set([x[0],y[0],z[0],0, x[1],y[1],z[1],0, x[2],y[2],z[2],0, offset(x),offset(y),offset(z),1]);
    face.set([1,0,0,0, 0,1,0,0, 0,0,0,-1, 0,0,.01,0], 16);
    face.set([1,0,0,0, 0,1,0,0, 0,0,0,100, 0,0,-1,0], 32);
    face.set([position[0], position[1], position[2], 1], 48);
    new Uint32Array(face.buffer).set([size, size], 52);
    face.size = size;
    face.set([.01, Math.max(1000, (position[3] || 0) * 2), time], 54);
    return face;
}

// A static probe uses the same equirectangular, linear RGBA source decoded
// by the asset importer. Only the panorama upload crosses the CPU/GPU boundary.
const panorama = `
@group(0) @binding(0) var image: texture_2d<f32>;
@group(0) @binding(1) var result: texture_storage_2d_array<rgba16float,write>;
@compute @workgroup_size(8,8)
fn main(@builtin(global_invocation_id) id: vec3u) {
    let uv = 2.0 * (vec2f(id.xy) + .5) / vec2f(textureDimensions(result)) - 1.;
    let rays = array(vec3f(1,-uv.y,-uv.x), vec3f(-1,-uv.y,uv.x), vec3f(uv.x,1,uv.y),
        vec3f(uv.x,-1,-uv.y), vec3f(uv.x,-uv.y,1), vec3f(-uv.x,-uv.y,-1));
    let d = normalize(rays[id.z]);
    let st = vec2f(atan2(d.z,d.x) * .159154943 + .5, .5 - asin(d.y) * .318309886);
    let size = textureDimensions(image);
    let pos = min(vec2u(st * vec2f(size)), size - 1u);
    textureStore(result, id.xy, id.z, textureLoad(image, pos, 0));
}`;

export async function createReflections(device, storage, uniform, bind, filter, includeSheen, hasPanoramas) {
    const { TEXTURE_BINDING, STORAGE_BINDING, RENDER_ATTACHMENT, COPY_SRC, COPY_DST } = GPUTextureUsage;
    const { queue } = device;
    const convert = hasPanoramas && await device.createComputePipelineAsync({ label: "Reflection panorama", layout: "auto",
        compute: { module: device.createShaderModule({ code: panorama }) } });
    const tables = new Map();
    const positions = new Float32Array(32 * 12);
    const flags = new Uint32Array(positions.buffer);
    const empty = storage("No recursive reflections", 48);
    const faces = Array.from({ length: 6 }, () => uniform("Reflection face", 240));
    const resources = {};
    const capture = { reflectionProbes: empty, contactShadows: uniform("No screen contacts", 32) };
    const array = label => device.createTexture({ label, size: [extent, extent, slots * 6], format: "rgba16float",
        usage: TEXTURE_BINDING | STORAGE_BINDING | COPY_DST, mipLevelCount: Math.log2(extent) + 1 });
    const generations = new Uint32Array(32);
    let specular, sheen, extent = 0, slots = 0, next = 0;

    function resize(state) {
        let size = 1, count = 1;
        for (let i = 0; i < state.length; i += 12)
        {
            if (state[i+4])
            {
                size = Math.max(size, state[i+4]);
                count = i / 12 + 1;
            }
        }
        if (extent === size && slots === count)
        {
            return false;
        }
        extent = size;
        slots = count;
        specular?.destroy();
        sheen?.destroy();
        resources.reflectionProbes?.buffer.destroy();
        resources.reflectionProbes = storage("Reflection probes", slots * 48);
        specular = array("Local specular");
        resources.reflectionTextures = specular.createView({ dimension: "cube-array" });
        if (includeSheen)
        {
            sheen = array("Local sheen");
            resources.reflectionSheen = sheen.createView({ dimension: "cube-array" });
        }
        for (const item of tables.values())
        {
            item.raw.destroy();
            item.depth.destroy();
        }
        tables.clear();
        positions.fill(0);
        return true;
    }

    function surfaces(size) {
        if (!tables.has(size))
        {
            const raw = device.createTexture({ label: "Local radiance", size: [size, size, 6], format: "rgba16float",
                usage: TEXTURE_BINDING | RENDER_ATTACHMENT | STORAGE_BINDING | COPY_SRC });
            const depth = device.createTexture({ size: [size, size], format: "depth32float", usage: RENDER_ATTACHMENT });
            const colors = faces.map((_, i) => raw.createView({ dimension: "2d", baseArrayLayer: i, arrayLayerCount: 1 }));
            tables.set(size, { raw, depth, colors, z: depth.createView(), filters: [] });
        }
        return tables.get(size);
    }

    function project(encoder, data, source, width, height, raw) {
        const image = device.createTexture({ size: [width, height], format: "rgba32float", usage: TEXTURE_BINDING | COPY_DST });
        queue.writeTexture({ texture: image }, new Uint8Array(data, source, width * height * 16),
            { bytesPerRow: width * 16 }, [width, height]);
        const pass = encoder.beginComputePass({ label: "Reflection panorama" });
        pass.setPipeline(convert);
        pass.setBindGroup(0, bind(convert, 0, { 0: image.createView(), 1: raw.createView({ dimension: "2d-array" }) }));
        pass.dispatchWorkgroups(raw.width / 8, raw.height / 8, 6);
        pass.end();
        return image;
    }

    // Publish a complete cubemap at a time. Other probes retain their last
    // filtered radiance while a burst of weather/streaming requests drains.
    function draw(encoder, view, render) {
        const state = view.probes;
        const spheres = new Float32Array(state.buffer, state.byteOffset, state.length);
        let selected = -1, dirty = false;
        for (let i = 0; i < slots; ++i)
        {
            const slot = (next + i) % slots, p = slot * 12;
            if (!state[p+4])
            {
                if (flags[p+10])
                {
                    positions.fill(0, p, p + 12);
                    dirty = true;
                }
                continue;
            }
            const sphere = spheres.subarray(p, p + 4);
            if (sphere.some((n, k) => positions[p+k] !== n))
            {
                positions.set(sphere, p);
                dirty = true;
            }
            if (selected < 0 &&
                (!flags[p+10] || state[p+6] !== state[p+7] || state[p+5] !== generations[slot]))
            {
                selected = slot;
            }
        }
        let upload;
        if (selected >= 0)
        {
            const p = selected * 12;
            const size = state[p+4], first = Math.log2(extent / size);
            const { raw, z, colors, filters } = surfaces(size);
            const sphere = spheres.subarray(p, p + 4);
            if (state[p+9])
            {
                upload = project(encoder, state.buffer, state[p+9], state[p+10], state[p+11], raw);
            }
            else
            {
                for (let i = 0; i < 6; ++i)
                {
                    const data = cubeFrame(i, size, sphere, view.frame[56]);
                    const frame = faces[i];
                    queue.writeBuffer(frame.buffer, 0, data);
                    render(colors[i], z, data, { ...capture, frame, previousFrame: frame });
                }
            }
            const passes = filters[selected] ??= filter(raw, specular, sheen, selected * 6, first);
            for (const pass of passes)
            {
                pass(encoder);
            }
            positions.set(sphere, p + 4);
            generations[selected] = state[p+5];
            flags.set([selected, selected, 1, first], p + 8);
            state[p+7] = state[p+6];
            ++state[p+8];
            next = (selected + 1) % slots;
            dirty = true;
        }
        if (dirty)
        {
            queue.writeBuffer(resources.reflectionProbes.buffer, 0, positions, 0, slots * 12);
        }
        return upload;
    }
    return { resources, resize, draw };
}
