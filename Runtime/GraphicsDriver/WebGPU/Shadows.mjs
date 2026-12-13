// Extract inward WebGPU clip planes once per projection. The depth range is
// [0, w], including for the reverse-Z matrices used by Sailor.
function planes(m, start) {
    const result = new Float32Array(24);
    for (let side = 0; side < 6; ++side)
    {
        const row = side >> 1, sign = side & 1 ? -1 : 1, p = side * 4;
        for (let column = 0; column < 4; ++column)
        {
            const index = start + column * 4;
            result[p + column] = (side === 4 ? 0 : m[index + 3]) + sign * m[index + row];
        }
        const n = Math.hypot(result[p], result[p+1], result[p+2]);
        if (n > 0)
        {
            for (let k = 0; k < 4; ++k)
            {
                result[p+k] /= n;
            }
        }
    }
    return result;
}

function intersects(planes, x, y, z, r) {
    for (let p = 0; p < 24; p += 4)
    {
        if (planes[p] * x + planes[p+1] * y + planes[p+2] * z + planes[p+3] < -r)
        {
            return false;
        }
    }
    return true;
}

function projectedRadius(v, x, y, z, r, height) {
    const distance = -(v[2] * x + v[6] * y + v[10] * z + v[14]);
    const right = v[0] * x + v[4] * y + v[8] * z + v[12];
    const up = v[1] * x + v[5] * y + v[9] * z + v[13];
    if (distance + r < v[54] || distance - r > v[55] ||
        Math.abs(right * v[16]) > distance + r * Math.hypot(1, v[16]) ||
        Math.abs(up * v[21]) > distance + r * Math.hypot(1, v[21]))
    {
        return 0;
    }
    return Math.ceil(Math.abs(v[21]) * height * r / Math.max(.01, distance));
}

function worldSphere(m, index, bounds, out) {
    const o = index * 16;
    const [x, y, z, radius] = bounds;
    out[0] = m[o] * x + m[o+4] * y + m[o+8] * z + m[o+12];
    out[1] = m[o+1] * x + m[o+5] * y + m[o+9] * z + m[o+13];
    out[2] = m[o+2] * x + m[o+6] * y + m[o+10] * z + m[o+14];
    out[3] = radius * Math.sqrt(Math.max(
        m[o] ** 2 + m[o+1] ** 2 + m[o+2] ** 2, m[o+4] ** 2 + m[o+5] ** 2 + m[o+6] ** 2,
        m[o+8] ** 2 + m[o+9] ** 2 + m[o+10] ** 2));
    return out;
}

export function faceSelection(batch, models, camera) {
    const sphere = [];
    const list = batch.face ??= new Uint8Array(batch.objects.length);
    let visible = false;
    for (let i = 0; i < batch.objects.length; ++i)
    {
        const [x, y, z, radius] = worldSphere(models, batch.objects[i], batch.bounds, sphere);
        const pixels = projectedRadius(camera, x, y, z, radius, camera.size);
        list[i] = pixels > 0 ? Math.min(batch.lods?.length ?? 1, pixels < 8 ? 3 : pixels < 32 ? 2 : 1) : 0;
        visible ||= pixels > 0;
    }
    return visible && list;
}

export function visibility() {
    let staticCasters = new Map();
    const projections = new Float32Array(64 * 16), frusta = [];
    let lastCamera = new Float32Array(), lastHeight = 0, lods = new Uint8Array();
    return (view, draws, models, batches) => {
        const m = view.models, v = view.frame;
        const cameraMoved = lastHeight !== view.height || v.subarray(0, 32).some((f, i) => f !== lastCamera[i]);
        const redraw = new Uint8Array(view.shadowSizes.length);
        let lightsMoved = frusta.length !== redraw.length;
        frusta.length = redraw.length;
        for (let slot = 0; slot < redraw.length; ++slot)
        {
            const offset = 16 * slot;
            const matrix = view.shadowMatrices.subarray(offset, offset + 16);
            if (!frusta[slot] || matrix.some((n, i) => n !== projections[offset + i]))
            {
                projections.set(matrix, offset);
                frusta[slot] = planes(projections, offset);
                redraw[slot] = 3;
                lightsMoved = true;
            }
        }
        // A grass patch or a streamed cell can change every instance offset.
        // Reuse static selections by geometry, independent of buffer slots.
        const priorCasters = batches && staticCasters;
        if (batches)
        {
            staticCasters = new Map();
            for (let slot = 0; slot < redraw.length; ++slot)
            {
                redraw[slot] |= 2;
            }
        }
        if (cameraMoved)
        {
            lastCamera = v.slice(0, 32);
            lastHeight = view.height;
        }
        const sphere = [];
        const lodsChanged = batches || view.lods.length !== lods.length || view.lods.some((lod, i) => lod !== lods[i]);
        if (lodsChanged)
        {
            lods = view.lods.slice();
        }
        for (const draw of draws)
        {
            const bundles = draw.page.commands;
            const animated = draw.indexOffset !== draw.skinOffset;
            const layer = draw.moving ? 2 : 1;
            let previousObjects = draw.objects;
            if (batches && draw.castsShadow && !draw.moving)
            {
                const old = priorCasters.get(draw.geometry);
                if (old && old.objects.length === draw.objects.length && old.buffer === draw.buffer)
                {
                    previousObjects = old.objects;
                    draw.casters = old.casters;
                    draw.shadows = old.shadows;
                    priorCasters.delete(draw.geometry);
                }
                staticCasters.set(draw.geometry, draw);
            }
            const moved = draw.objects.some((i, j) => {
                for (let k = 0; k < 16; ++k)
                {
                    if (m[i * 16 + k] !== models[previousObjects[j] * 48 + k])
                    {
                        return true;
                    }
                }
                return false;
            });
            if (!moved && !lightsMoved && !cameraMoved && !lodsChanged)
            {
                if (animated)
                {
                    for (let i = 0; i < redraw.length; ++i)
                    {
                        if (draw.casters[i])
                        {
                            redraw[i] |= layer;
                        }
                    }
                }
                continue;
            }
            const count = draw.objects.length;
            draw.visible ??= new Uint8Array(count);
            // Keep unchanged slots and their bundles when a local light
            // enters or leaves the view. New projections retest each caster.
            draw.casters ??= [];
            draw.shadows ??= [];
            while (draw.casters.length > frusta.length)
            {
                draw.casters.pop();
                draw.shadows.pop();
                bundles.delete((draw.moving ? "moving" : "shadow") + draw.casters.length);
            }
            while (draw.casters.length < frusta.length)
            {
                draw.casters.push(0);
                draw.shadows.push(new Uint8Array(count));
            }
            let pixels = 0, changed = false;
            for (let j = 0; j < count; ++j)
            {
                const index = draw.objects[j];
                const [wx, wy, wz, radius] = worldSphere(m, index, draw.bounds, sphere);
                // An animated limb can reach beyond the bind-pose bounds.
                const r = animated ? radius * 2 : radius;
                const size = projectedRadius(v, wx, wy, wz, r, view.height);
                const lod = Math.min(lods[index] + 1, draw.lods?.length ?? 1);
                const selected = size > 0 ? lod : 0;
                pixels = Math.max(pixels, size);
                changed ||= draw.visible[j] !== selected;
                draw.visible[j] = selected;
                if (draw.depths)
                {
                    draw.depths[j] = -(v[2] * wx + v[6] * wy + v[10] * wz + v[14]);
                }
                for (let i = 0; draw.castsShadow && i < frusta.length; ++i)
                {
                    const shadowLod = lods[(i + 1) * view.sources.length + index];
                    const caster = intersects(frusta[i], wx, wy, wz, r) ? Math.min(shadowLod + 1, draw.lods?.length ?? 1) : 0;
                    const previous = draw.shadows[i][j];
                    if (previous !== caster)
                    {
                        draw.shadows[i][j] = caster;
                        draw.casters[i] += Number(!!caster) - Number(!!previous);
                        bundles.delete((draw.moving ? "moving" : "shadow") + i);
                        redraw[i] |= layer;
                    }
                    if (caster && (moved || animated))
                    {
                        redraw[i] |= layer;
                    }
                }
            }
            if (changed)
            {
                bundles.delete(draw.pass);
                bundles.delete("depth");
            }
            draw.pixels = pixels;
        }
        if (priorCasters)
        {
            // Remove silhouettes belonging to unloaded or replaced objects.
            for (const draw of priorCasters.values())
            {
                for (let slot = 0; slot < redraw.length; ++slot)
                {
                    if (draw.casters[slot])
                    {
                        redraw[slot] |= 1;
                    }
                }
            }
        }
        return redraw;
    };
}

// Tile indices match Lighting.glsl. Morton order packs power-of-two squares
// without a free list. Equal sizes keep their original order across frames.
function packAtlas(sizes, extent, directional) {
    const cells = sizes.map(size => Math.max(1, Math.min(64, size * 64 / extent)));
    const area = () => cells.reduce((total, n) => total + n * n, 0);
    while (area() > 4096)
    {
        let largest = -1;
        for (let i = directional; i < cells.length; ++i)
        {
            if (cells[i] > 1 && (largest < 0 || cells[i] >= cells[largest]))
            {
                largest = i;
            }
        }
        if (largest < 0)
        {
            largest = cells.indexOf(Math.max(...cells));
        }
        cells[largest] >>= 1;
    }
    const indices = cells.map((_, i) => i).sort((a, b) => cells[b] - cells[a]);
    const tiles = [];
    let cursor = 0;
    for (const i of indices)
    {
        let x = 0, y = 0;
        for (let bit = 0; bit < 6; ++bit)
        {
            x |= (cursor >> bit) & (1 << bit);
            y |= (cursor >> (bit + 1)) & (1 << bit);
        }
        const n = cells[i], unit = extent / 64;
        tiles[i] = { x: x * unit, y: y * unit, size: n * unit, packed: x | y << 6 | Math.log2(n) << 12 };
        cursor += n * n;
    }
    return tiles;
}

// Only cascade zero uses exponential variance. Merge reverse-Z depth before
// exponentiation and apply a separable Gaussian to the four linear moments.
const moments = `
@group(0) @binding(0) var source: texture_2d<f32>;
@group(0) @binding(1) var moving: texture_2d<f32>;
@group(0) @binding(2) var outputMap: texture_storage_2d<rgba32float,write>;
@group(0) @binding(3) var<uniform> tile: vec4i;
const weights = array(1.,4.,6.,4.,1.);
@compute @workgroup_size(8, 8)
fn horizontal(@builtin(global_invocation_id) id: vec3u) {
    let pos = vec2i(id.xy);
    let size = vec2i(textureDimensions(outputMap));
    let center = tile.xy + pos * tile.z / size;
    var sum = vec4f(0);
    for (var i = -2; i <= 2; i++) {
        let uv = clamp(center + vec2i(i,0), tile.xy, tile.xy + tile.z - 1);
        let z = max(textureLoad(source, uv, 0).r, textureLoad(moving, uv, 0).r);
        let a = exp(40. * z);
        let b = -exp(-40. * z);
        sum += vec4f(a, a*a, b, b*b) * weights[i+2];
    }
    textureStore(outputMap, pos, sum * .0625);
}
@compute @workgroup_size(8, 8)
fn vertical(@builtin(global_invocation_id) id: vec3u) {
    let pos = vec2i(id.xy);
    let size = vec2i(textureDimensions(outputMap));
    var sum = vec4f(0);
    for (var i = -2; i <= 2; i++) {
        let uv = clamp(pos + vec2i(0,i), vec2i(0), size - 1);
        sum += textureLoad(source, uv, 0) * weights[i+2];
    }
    textureStore(outputMap, pos, sum * .0625);
}`;

export async function createShadows(scene, device, format, texture, uniform, storage) {
    const queue = device.queue;
    const cascades = scene.graphics.cascades;
    const atlas = [];
    let extent = 0, color, moving, depth;
    function allocate(name, targetFormat, usage) {
        const image = texture(name, targetFormat, extent, extent, usage);
        atlas.push(image);
        return image.createView();
    }
    // A partial redraw preserves every untouched tile in the atlas.
    const clear = device.createShaderModule({ label: "Clear shadow tile", code: `
        @vertex fn vertex(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
            return vec4f(vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0, 0.0, 1.0);
        }
        @fragment fn fragment() -> @location(0) f32 { return 0.; }
    ` });
    const erase = await device.createRenderPipelineAsync({ layout: "auto", vertex: { module: clear, entryPoint: "vertex" },
        fragment: { module: clear, entryPoint: "fragment", targets: [{ format }] },
        depthStencil: { format: "depth32float", depthWriteEnabled: false, depthCompare: "always" } });
    const module = device.createShaderModule({ label: "EVSM", code: moments });
    const pipelines = await Promise.all(["horizontal", "vertical"].map(entryPoint =>
        device.createComputePipelineAsync({ layout: "auto", compute: { module, entryPoint } })));
    const region = uniform("EVSM tile", 16);
    let size, filtered, scratch, groups, modeChanged;
    const image = () => texture("Shadow moments", "rgba32float", size, size,
        GPUTextureUsage.STORAGE_BINDING | GPUTextureUsage.TEXTURE_BINDING);
    const lightsMatrices = storage("LightsMatrices", 64 * 64);
    const shadowAtlasTiles = storage("Shadow tiles", 64 * 4);
    const stride = device.limits.minUniformBufferOffsetAlignment;
    const bytes = new Float32Array(stride / 4 * 64);
    const projections = uniform("Shadow projections", bytes.byteLength);
    const contact = new Float32Array(8);
    contact.set(scene.graphics.contact);
    new Uint32Array(contact.buffer)[3] = scene.graphics.contact[3];
    const contactShadows = uniform("Contact shadows", contact);
    let shadowIndices, sizes = [], tiles = [], directional = 0;
    return {
        configure(view, redraw) {
            const light = view.shadowLight;
            const count = light < view.shadowIndices.length ? cascades.length : 0;
            const requested = scene.shadows ? view.shadowSizes : [];
            const repack = !extent || count !== directional || sizes.length !== requested.length ||
                requested.some((n, i) => n !== sizes[i]);
            let resized = false;
            if (repack)
            {
                directional = count;
                sizes = Array.from(requested);
                // Allocate only for live shadow casters. Point/spot lights share
                // the remaining atlas and reduce their tiles under pressure.
                const area = sizes.slice(0, count).reduce((sum, n) => sum + n * n, 0);
                const needed = area + (sizes.length > count ? 1024 ** 2 : 0);
                const next = needed ? Math.min(2 ** Math.ceil(Math.log2(Math.sqrt(needed))),
                    device.limits.maxTextureDimension2D) : 1;
                if (next > extent || next === 1 && extent !== 1)
                {
                    resized = true;
                    for (const image of atlas)
                    {
                        image.destroy();
                    }
                    atlas.length = 0;
                    extent = next;
                    color = allocate("Shadow atlas", format);
                    moving = allocate("Moving shadows", format);
                    depth = allocate("Shadow depth", "depth32float", GPUTextureUsage.RENDER_ATTACHMENT);
                }
                const previous = tiles;
                tiles = packAtlas(sizes, extent, count);
                for (let slot = 0; slot < tiles.length; ++slot)
                {
                    if (resized || previous[slot]?.packed !== tiles[slot].packed)
                    {
                        redraw[slot] = 3;
                    }
                }
                if (tiles.length)
                {
                    queue.writeBuffer(shadowAtlasTiles.buffer, 0, Uint32Array.from(tiles, t => t.packed));
                    queue.writeBuffer(region.buffer, 0, new Int32Array([tiles[0].x, tiles[0].y, tiles[0].size, 0]));
                }
            }
            const types = new Uint32Array(view.lights.buffer, view.lights.byteOffset, view.lights.length);
            const evsm = !!count && !!tiles.length && types[light * 24 + 1] === 2;
            size = tiles[0]?.size;
            modeChanged = resized || (evsm ? filtered?.width !== size : !!filtered);
            if (modeChanged)
            {
                filtered?.destroy();
                scratch?.destroy();
                scratch = evsm ? image() : null;
                filtered = evsm ? image() : null;
                groups = evsm && pipelines.map((pipeline, i) => device.createBindGroup({
                    layout: pipeline.getBindGroupLayout(0), entries: i === 0 ? [
                        { binding: 0, resource: color }, { binding: 1, resource: moving },
                        { binding: 2, resource: scratch.createView() }, { binding: 3, resource: region }
                    ] : [{ binding: 0, resource: scratch.createView() }, { binding: 2, resource: filtered.createView() }]
                }));
            }
            return modeChanged;
        },
        resources(count) {
            shadowIndices?.buffer.destroy();
            shadowIndices = storage("Shadow indices", Math.max(1, count) * 4);
            return { shadowMaps: color, webMovingShadows: moving, webShadowMoments: filtered ? filtered.createView() : color,
                lightsMatrices, shadowIndices, shadowAtlasTiles, contactShadows };
        },
        projection(slot) {
            return { buffer: projections.buffer, offset: stride * slot, size: 64 };
        },
        draw(encoder, view, redraw, draw) {
            if (view.shadowIndices.byteLength)
            {
                queue.writeBuffer(shadowIndices.buffer, 0, view.shadowIndices);
            }
            if ((!redraw.some(Boolean) && !modeChanged) || !tiles.length)
            {
                return;
            }
            queue.writeBuffer(lightsMatrices.buffer, 0, view.shadowMatrices);
            for (let i = 0; i < tiles.length; ++i)
            {
                bytes.set(view.shadowMatrices.subarray(i * 16, (i + 1) * 16), i * stride / 4);
            }
            queue.writeBuffer(projections.buffer, 0, bytes.buffer, 0, tiles.length * stride);
            function layer(label, view, kind, mask) {
                if (!redraw.some(flags => flags & mask))
                {
                    return;
                }
                const partial = redraw.some(flags => !(flags & mask));
                const pass = encoder.beginRenderPass({ label, colorAttachments: [
                    { view, loadOp: partial ? "load" : "clear", clearValue: [0,0,0,1], storeOp: "store" }],
                    depthStencilAttachment: { view: depth, depthLoadOp: "clear", depthClearValue: 0, depthStoreOp: "discard" } });
                tiles.forEach(({ x, y, size }, slot) => {
                    if (!(redraw[slot] & mask))
                    {
                        return;
                    }
                    pass.setViewport(x, y, size, size, 0, 1);
                    pass.setScissorRect(x, y, size, size);
                    if (partial)
                    {
                        pass.setPipeline(erase);
                        pass.draw(3);
                    }
                    draw(pass, kind, slot);
                });
                pass.end();
            }
            layer("Shadow atlas", color, "shadow", 1);
            layer("Moving shadows", moving, "moving", 2);
            if (filtered && (redraw[0] || modeChanged))
            {
                const pass = encoder.beginComputePass({ label: "EVSM near cascade" });
                pipelines.forEach((pipeline, i) => {
                    pass.setPipeline(pipeline);
                    pass.setBindGroup(0, groups[i]);
                    pass.dispatchWorkgroups(Math.ceil(size / 8), Math.ceil(size / 8));
                });
                pass.end();
            }
        }
    };
}
