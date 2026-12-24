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
export async function startGame(game, scene, catalog, files, read, width, height) {
    if (!game._SailorStartPackage || !game.FS || !files)
    {
        throw new Error("Rebuild the WebAssembly runtime for the asset catalog.");
    }
    game.FS.mkdirTree("/Cache");
    game.FS.mkdirTree("/Content");
    game.modelSources = new Map();
    const entries = Object.entries(files);
    const queue = entries.values();
    async function mount() {
        for (const [path, file] of queue)
        {
            const inline = typeof file?.text === "string";
            const source = file?.model ?? file;
            const model = typeof source === "string" && /^[a-f0-9]{32}\.glb$/.test(source);
            if ((!inline && !model && (typeof file !== "string" || !/^[a-f0-9]{32}\.data$/i.test(file))) ||
                /[\\:\0]/.test(path) || path.split("/").some(part => !part || part === "." || part === ".."))
            {
                throw new Error("Invalid content entry " + path);
            }
            const dest = "/Content/" + path;
            game.FS.mkdirTree(dest.slice(0, dest.lastIndexOf("/")));
            if (model && file.model)
            {
                // An inactive character's clips follow the lifetime of its model.
                game.FS.symlink("/Cache/" + source, dest);
                game.modelSources.set(source, "streamed");
                continue;
            }
            const bytes = inline ? new TextEncoder().encode(file.text) : await read(file);
            game.FS.writeFile(dest, bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes), { canOwn: true });
            if (model)
            {
                game.FS.symlink(dest, "/Cache/" + source);
                game.modelSources.set(source, "mounted");
            }
        }
    }
    await Promise.all(Array.from({ length: Math.min(6, entries.length) }, mount));
    game.FS.writeFile("/ProjectSettings.yaml", new Uint8Array(await read("ProjectSettings.yaml")), { canOwn: true });
    return withBytes(game, scene, (world, length) =>
        withBytes(game, catalog, (index, size) =>
            game._SailorStartPackage(world, length, width, height, index, size)));
}

export function assets(game, load, fail, limit) {
    const pending = new Set();
    function track(promise) {
        pending.add(promise);
        promise.catch(fail).finally(() => pending.delete(promise));
    }
    // RGB and alpha may encode independent material channels, even at alpha zero.
    // A 2D canvas would premultiply and irreversibly erase the RGB payload.
    const decodeOptions = { colorSpaceConversion: "none", premultiplyAlpha: "none" };
    async function decode(id, file) {
        let bitmap;
        try
        {
            const response = await load(file);
            const blob = await response.blob();
            bitmap = await createImageBitmap(blob, decodeOptions);
            const scale = Math.min(1, limit / Math.max(bitmap.width, bitmap.height));
            if (scale < 1)
            {
                const original = bitmap;
                try
                {
                    bitmap = await createImageBitmap(original, {
                        ...decodeOptions,
                        resizeWidth: Math.max(1, Math.round(original.width * scale)),
                        resizeHeight: Math.max(1, Math.round(original.height * scale))
                    });
                }
                finally
                {
                    original.close();
                }
            }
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
            const { width, height } = bitmap;
            game.decodedImage = bitmap;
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
    // Numeric model slots and string world FileIds occupy distinct keys.
    const requests = new Map();
    let error;
    game.cancelModel = game.cancelWorld = id => {
        requests.get(id)?.abort();
        requests.delete(id);
    };
    async function transfer(id, file, complete) {
        const request = new AbortController();
        requests.set(id, request);
        let bytes, failure;
        try
        {
            const response = await load(file, request.signal);
            bytes = await response.arrayBuffer();
        }
        catch (reason)
        {
            failure = reason;
        }
        // A late response can arrive after this slot was requested again.
        if (requests.get(id) === request)
        {
            requests.delete(id);
            if (!bytes?.byteLength)
            {
                complete(null);
                error = failure || new Error("Empty asset " + file);
                console.warn("Cannot load " + file, error);
            }
            else if (!complete(bytes))
            {
                throw new Error("Invalid asset " + file);
            }
        }
        // The engine copied its payload synchronously. Retire large downloads even
        // when the browser keeps the fetch promise reachable for several frames.
        bytes?.transfer?.(0);
    }
    game.requestModel = (id, file) => {
        if (!/^[a-f0-9]{32}\.glb$/.test(file))
        {
            throw new Error("Invalid model filename " + file);
        }
        if (requests.has(id))
        {
            return;
        }
        if (game.modelSources?.get(file) === "mounted")
        {
            if (!game._SailorModelReady(id, true))
            {
                throw new Error("Invalid model " + file);
            }
            return;
        }
        track(transfer(id, file, bytes => {
            if (!bytes)
            {
                return game._SailorModelReady(id, false);
            }
            const path = "/Cache/" + file;
            const streamed = game.modelSources?.get(file) === "streamed";
            // Static geometry borrows the download only for the synchronous import.
            game.FS.writeFile(path, new Uint8Array(bytes), { canOwn: !streamed });
            try
            {
                return game._SailorModelReady(id, true);
            }
            finally
            {
                if (!streamed)
                {
                    game.FS.unlink(path);
                }
            }
        }));
    };
    game.releaseModel = file => {
        if (game.modelSources?.get(file) === "streamed")
        {
            game.FS.unlink("/Cache/" + file);
        }
    };
    game.requestWorld = (id, file) => transfer(id, file, bytes => {
        const key = new TextEncoder().encode(id + "\0");
        return withBytes(game, key, uid => withBytes(game, bytes,
            (ptr, length) => game._SailorWorldReady(uid, ptr, length)));
    }).catch(fail);
    return {
        ready: () => Promise.all(pending),
        progress() {
            const pointer = game._SailorStreamProgress();
            if (!pointer)
            {
                return { pending: false, error };
            }
            const [loaded, queued, failed] = new Uint32Array(game.HEAPU8.buffer, pointer, 3);
            return { loaded, total: loaded + queued, pending: queued > 0, error: error || !!failed };
        }
    };
}
