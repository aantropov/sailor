// Fetch and decode the payloads selected by the engine. The borrowed addresses
// remain valid only within the synchronous call into WebAssembly.
export function withBytes(game, bytes, receive) {
    if (!bytes?.byteLength)
    {
        return receive(0, 0);
    }
    const pointer = game._malloc(bytes.byteLength);
    if (!pointer)
    {
        throw new Error("Insufficient memory for the packaged asset.");
    }
    try
    {
        game.HEAPU8.set(bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes), pointer);
        return receive(pointer, bytes.byteLength);
    }
    finally
    {
        game._free(pointer);
    }
}

// Node validation and the player mount identical, read-only content before BeginPlay.
export async function startGame(game, scene, catalog, manifest, read, width, height) {
    const { files, ...layout } = manifest;
    if (!game._SailorStartPackage || !game.FS || !files)
    {
        throw new Error("Rebuild the WebAssembly runtime for the asset catalog.");
    }
    game.FS.mkdirTree("/Cache");
    game.FS.mkdirTree("/Content");
    const entries = Object.entries(files);
    const queue = entries.values();
    async function mount() {
        for (const [path, file] of queue)
        {
            const inline = typeof file?.text === "string";
            if ((!inline && (typeof file !== "string" || !/^[a-f0-9]{32}\.data$/i.test(file))) || /[\\:\0]/.test(path) ||
                path.split("/").some(part => !part || part === "." || part === ".."))
            {
                throw new Error("Invalid content entry " + path);
            }
            const dest = "/Content/" + path;
            const bytes = inline ? new TextEncoder().encode(file.text) : await read(file);
            game.FS.mkdirTree(dest.slice(0, dest.lastIndexOf("/")));
            game.FS.writeFile(dest, bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes), { canOwn: true });
        }
    }
    await Promise.all(Array.from({ length: Math.min(6, entries.length) }, mount));
    const resources = new TextEncoder().encode(JSON.stringify(layout));
    return withBytes(game, scene, (world, length) =>
        withBytes(game, catalog, (index, size) =>
            withBytes(game, resources, (data, bytes) =>
                game._SailorStartPackage(world, length, width, height, index, size, data, bytes))));
}

export function assets(game, scene, load, fail, limit) {
    const pending = new Set();
    function track(promise) {
        pending.add(promise);
        promise.catch(fail).finally(() => pending.delete(promise));
    }
    game.requestMesh = (id, file) => track(load(file).then(r => r.arrayBuffer()).then(bytes => {
        if (!withBytes(game, bytes, (ptr, length) => game._SailorMeshReady(id, ptr, length)))
        {
            throw new Error("Failed to upload " + file);
        }
    }));
    async function decode(id, file) {
        let bitmap;
        try
        {
            const response = await load(file);
            const blob = await response.blob();
            bitmap = await createImageBitmap(blob, { colorSpaceConversion: "none" });
        }
        catch (error)
        {
            if (!game._SailorImageReady(id, 0, 0))
            {
                throw error;
            }
            console.warn("Keeping the current mip for " + file, error);
            return;
        }
        try
        {
            const scale = Math.min(1, limit / Math.max(bitmap.width, bitmap.height));
            const width = Math.max(1, Math.round(bitmap.width * scale));
            const height = Math.max(1, Math.round(bitmap.height * scale));
            if (scale < 1)
            {
                game.decodedImage = new OffscreenCanvas(width, height);
                game.decodedImage.getContext("2d").drawImage(bitmap, 0, 0, width, height);
            }
            else
            {
                game.decodedImage = bitmap;
            }
            if (!game._SailorImageReady(id, width, height))
            {
                throw new Error("Failed to upload " + file);
            }
        }
        finally
        {
            game.decodedImage = null;
            bitmap.close();
        }
    }
    game.requestImage = (id, file) => track(decode(id, file));
    const worlds = scene.streams.map((world, index) => worldStream(game, index, world, load));
    let ticks = 0;
    return {
        ready: () => Promise.all(pending),
        publish() {
            const progress = { loaded: 0, total: 0 };
            for (const update of worlds)
            {
                update(progress);
            }
            // BeginPlay can move the camera before the first streaming tick.
            ++ticks;
            progress.pending = progress.loaded < progress.total || worlds.length > 0 && ticks <= 2;
            return progress;
        }
    };
}

function worldStream(game, stream, { chunks, maxConcurrentLoads, maxPublicationsPerFrame }, load) {
    const cells = chunks.map((levels, index) => ({ levels, index, resident: 0, desired: 0, retry: 0 }));
    function publish(cell) {
        const published = withBytes(game, cell.pending?.bytes, (address, size) =>
            game._SailorPublishChunk(stream, cell.index, cell.desired, address, size));
        if (!published)
        {
            throw new Error("Cannot publish world chunk " + cell.index);
        }
        cell.resident = cell.desired;
        cell.pending = null;
    }
    function start(cell, level) {
        const controller = new AbortController();
        const pending = cell.pending = { controller, sources: level.sources };
        load(level.file, controller.signal).then(r => r.arrayBuffer())
            .then(data => { pending.bytes = new Uint8Array(data); })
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
        // This may grow WASM memory, so finish reading the request array first.
        for (const cell of candidates)
        {
            if (cell.pending)
            {
                cell.pending.ready = true;
                for (const id of cell.pending.sources)
                {
                    const status = game._SailorRequestMesh(id);
                    if (status < 0)
                    {
                        throw new Error("Invalid chunk mesh " + id);
                    }
                    cell.pending.ready &&= status === 1;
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
            else if (cell.pending?.bytes && cell.pending.ready && budget)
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
