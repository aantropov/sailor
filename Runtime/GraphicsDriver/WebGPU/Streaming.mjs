const empty = 0xffffffff;
const meshMask = 0x3fffffff;
const dynamic = 0x40000000;
const noShadows = 0x80000000;

function worldStream(game, stream, { chunks, maxConcurrentLoads, maxPublicationsPerFrame }, load, request) {
    const cells = chunks.map((levels, index) => ({ levels, index, resident: 0, desired: 0, retry: 0 }));
    function publish(cell) {
        const data = cell.pending?.bytes;
        const address = data?.length && game._malloc(data.length);
        if (data && !address)
        {
            throw new Error("No memory for streamed world.");
        }
        try
        {
            if (data)
            {
                game.HEAPU8.set(data, address);
            }
            if (!game._SailorPublishChunk(stream, cell.index, cell.desired, address || 0, data?.length || 0))
            {
                throw new Error("Cannot publish world chunk " + cell.index);
            }
            cell.resident = cell.desired;
            cell.pending = null;
        }
        finally
        {
            if (address)
            {
                game._free(address);
            }
        }
    }
    function start(cell, level) {
        const controller = new AbortController();
        const pending = cell.pending = { controller, sources: level.sources };
        Promise.all([load(level.file, controller.signal).then(r => r.arrayBuffer()), ...level.sources.map(request)])
            .then(([data]) => { pending.bytes = new Uint8Array(data); })
            .catch(error => {
                if (cell.pending === pending)
                {
                    cell.pending = null;
                    cell.retry = performance.now() + 2000;
                    cell.error = error;
                    console.warn("Retrying " + level.file, error);
                }
            });
    }
    return progress => {
        const pointer = game._SailorChunkRequests(stream);
        const heap = game.HEAPU8.buffer;
        const distances = new Float32Array(heap, pointer, cells.length * 2);
        const details = new Uint32Array(heap, pointer, cells.length * 2);
        const candidates = [];
        let loading = 0;
        // Read the whole request list before publishing. WASM allocations can move the heap.
        for (const cell of cells)
        {
            const desired = pointer ? details[cell.index * 2 + 1] : 0;
            if (cell.desired !== desired)
            {
                cell.pending?.controller.abort();
                cell.pending = null;
                cell.desired = desired;
                cell.retry = 0;
                cell.error = null;
            }
            if (cell.pending)
            {
                for (const source of cell.pending.sources)
                {
                    request(source);
                }
                ++loading;
            }
            if (cell.desired !== cell.resident && performance.now() >= cell.retry)
            {
                cell.distance = distances[cell.index * 2];
                candidates.push(cell);
            }
            if (desired)
            {
                ++progress.total;
                if (desired === cell.resident)
                {
                    ++progress.loaded;
                }
                else if (cell.error)
                {
                    progress.error = cell.error;
                }
            }
        }
        candidates.sort((a, b) => a.distance - b.distance);
        let budget = maxPublicationsPerFrame;
        for (const cell of candidates)
        {
            if (!cell.desired)
            {
                if (pointer)
                {
                    publish(cell);
                }
                cell.resident = 0;
            }
            else if (cell.pending?.bytes && budget)
            {
                publish(cell);
                --budget;
                --loading;
            }
            else if (!cell.pending && loading < maxConcurrentLoads)
            {
                start(cell, cell.levels[cell.desired]);
                ++loading;
            }
        }
    };
}

export async function createStreaming(game, scene, load, shared, upload, textures) {
    const passes = scene.materials.map(m => scene.queues.length ? scene.queues.indexOf(m.queue) : 0);
    const meshes = scene.meshes.map((mesh, index) => ({ ...mesh, index, draws: [], buffer: mesh.file ? null : shared }));
    for (const draw of scene.draws)
    {
        meshes[draw.source].draws.push(draw);
    }
    await Promise.all(meshes.filter(mesh => !mesh.file).map(mesh => textures.prepare(mesh.index)));
    await Promise.all(scene.terrainMaterials.map((_, i) => textures.prepare(meshes.length + i)));
    // Terrain vertices and the different LOD index ranges share one GPU buffer
    // per chunk. Switching LOD only changes the draw range.
    function terrainMeshes(data) {
        const count = data.length / 12;
        const base = scene.meshes.length;
        let changed = false;
        while (meshes.length > base + count)
        {
            meshes.pop().buffer.destroy();
            changed = true;
        }
        for (let i = 0; i < count; ++i)
        {
            const source = base + i, start = i * 12;
            const revision = data[start + 6];
            if (meshes[source]?.revision !== revision)
            {
                meshes[source]?.buffer.destroy();
                const [address, size, vertexBytes, first, counts, material] = data.subarray(start, start + 6);
                const bounds = Array.from(new Float32Array(data.buffer, data.byteOffset + (start + 7) * 4, 4));
                const buffer = upload("Landscape", new Uint8Array(data.buffer, address, size));
                const levels = data[start + 11];
                const offsets = new Uint32Array(data.buffer, first, levels);
                const lods = Array.from(new Uint32Array(data.buffer, counts, levels),
                    (count, level) => ({ offset: vertexBytes + offsets[level] * 4, count }));
                meshes[source] = { revision, buffer, draws: [{ material, bounds, source, lods,
                    vertexOffset: 0, skinOffset: vertexBytes, indexOffset: vertexBytes }] };
                changed = true;
            }
        }
        return changed;
    }
    const active = new Set();
    let epoch = 0;
    function request(index) {
        const mesh = meshes[index];
        mesh.used = epoch;
        if (!mesh.file)
        {
            return;
        }
        if (mesh.buffer)
        {
            return;
        }
        if (!mesh.loading)
        {
            active.add(mesh);
            const controller = mesh.controller = new AbortController();
            mesh.loading = Promise.all([load(mesh.file, controller.signal).then(response => response.arrayBuffer()),
                textures.prepare(index)]).then(([data]) => {
                if (data.byteLength !== mesh.bytes)
                {
                    throw new Error("Truncated " + mesh.file);
                }
                if (!controller.signal.aborted)
                {
                    mesh.buffer = upload(mesh.file, data);
                }
            }).catch(error => {
                if (mesh.controller === controller)
                {
                    active.delete(mesh);
                    textures.release(index);
                    mesh.loading = null;
                    mesh.retry = performance.now() + 2000;
                    console.warn("Retrying " + mesh.file, error);
                }
                throw error;
            });
            // Game components also request meshes independently of a world stream.
            mesh.loading.catch(() => {});
        }
        return mesh.loading;
    }
    const worlds = scene.streams.map((world, index) => worldStream(game, index, world, load, request));
    let slots = new Uint32Array();
    const progress = { loaded: 0, total: 0 };
    return {
        get sources() { return slots; },
        publish() {
            ++epoch;
            progress.loaded = progress.total = 0;
            progress.error = null;
            for (const update of worlds)
            {
                update(progress);
            }
            // Scripts establish the initial camera during BeginPlay. Wait for
            // that transform to reach the streaming component before presenting.
            progress.pending = progress.loaded < progress.total || worlds.length > 0 && epoch <= 2;
            return progress;
        },
        instances(sources, terrain) {
            let changed = terrainMeshes(terrain);
            if (slots.length !== sources.length)
            {
                changed = true;
                const next = new Uint32Array(sources.length).fill(empty);
                next.set(slots.subarray(0, sources.length));
                slots = next;
            }
            for (let i = 0; i < sources.length; ++i)
            {
                let source = sources[i];
                if (source !== empty)
                {
                    const index = source & meshMask;
                    if (!meshes[index].retry || performance.now() >= meshes[index].retry)
                    {
                        request(index);
                    }
                    if (!meshes[index].buffer)
                    {
                        // Keep the old model on screen during an asynchronous LoadModel.
                        source = slots[i];
                        if (source !== empty && (source & meshMask) < scene.meshes.length)
                        {
                            meshes[source & meshMask].used = epoch;
                        }
                        else
                        {
                            source = empty;
                        }
                    }
                }
                if (slots[i] !== source)
                {
                    changed = true;
                    slots[i] = source;
                }
            }
            for (const mesh of active)
            {
                if (mesh.used !== epoch)
                {
                    active.delete(mesh);
                    textures.release(mesh.index);
                    mesh.controller.abort();
                    mesh.controller = mesh.loading = null;
                    mesh.buffer?.destroy();
                    mesh.buffer = null;
                }
            }
            if (!changed)
            {
                return;
            }
            const groups = new Map();
            for (let i = 0; i < slots.length; ++i)
            {
                if (slots[i] === empty)
                {
                    continue;
                }
                if (!groups.has(slots[i]))
                {
                    groups.set(slots[i], []);
                }
                groups.get(slots[i]).push(i);
            }
            const batches = [];
            for (const [source, objects] of groups)
            {
                const { draws, buffer } = meshes[source & meshMask];
                for (const draw of draws)
                {
                    if (passes[draw.material] >= 0)
                    {
                        batches.push({ ...draw, geometry: draw, buffer, objects, castsShadow: !(source & noShadows),
                            moving: !!(source & dynamic) || draw.indexOffset !== draw.skinOffset });
                    }
                }
            }
            return batches.sort((a, b) => passes[a.material] - passes[b.material]);
        }
    };
}
