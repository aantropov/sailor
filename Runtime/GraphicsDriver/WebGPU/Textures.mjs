// Include the complete mip chain and round each allocation to a page. Render
// targets and shadow maps have independent lifetimes and aren't material assets.
function imageBytes({ width, height }, mips) {
    let pixels = width * height;
    while (mips && (width > 1 || height > 1))
    {
        width = Math.max(1, width >> 1);
        height = Math.max(1, height >> 1);
        pixels += width * height;
    }
    return Math.ceil(pixels / 1024) * 4096;
}

export function createTextureStream(scene, materials, upload, pinnedBytes) {
    const budget = scene.textureBudgetMiB * 1048576;
    const available = Math.max(0, budget - pinnedBytes);
    const low = Math.max(0, available - scene.textureHysteresisMiB * 1048576);
    const bias = 2 ** -scene.graphics.lodBias;
    const catalog = new Map(), resident = new Set();
    const dependencies = scene.materials.map(({ textures }, index) => {
        const result = [];
        for (const [name, info] of Object.entries(textures))
        {
            if (info.target >= 0)
            {
                continue;
            }
            let entry = catalog.get(info.file);
            if (!entry)
            {
                const levels = scene.images[info.file].map(level => ({ ...level, bytes: imageBytes(level, info.mips),
                    edge: Math.max(level.width, level.height) }));
                entry = { info, levels, preview: levels.length - 1, bindings: [], seen: 0, held: 0, retry: 0 };
                catalog.set(info.file, entry);
            }
            entry.bindings.push({ index, name });
            result.push(entry);
        }
        return result;
    });
    const revisions = new Uint32Array(materials.length);
    const sources = scene.meshes.map(() => new Set());
    for (const { source, material } of scene.draws)
    {
        for (const entry of dependencies[material])
        {
            sources[source].add(entry);
        }
    }

    for (const material of scene.terrainMaterials)
    {
        sources.push(new Set(dependencies[material]));
    }
    let inflight = 0, revision = 0, trimming = false, sample = 0;
    async function replace(entry, level) {
        ++inflight;
        entry.reserved = entry.levels[level].bytes;
        try
        {
            const image = await upload({ ...entry.info, ...entry.levels[level] }, entry.image);
            const view = image.createView();
            ++revision;
            for (const { index, name } of entry.bindings)
            {
                revisions[index] = revision;
                const { resources } = materials[index];
                resources[name] = resources["sailor_" + name] = view;
            }
            entry.image?.destroy();
            entry.image = image;
            entry.level = level;
            resident.add(entry);
        }
        finally
        {
            entry.reserved = 0;
            entry.pending = null;
            --inflight;
        }
    }

    function prepare(source) {
        const promises = [];
        for (const entry of sources[source])
        {
            ++entry.held;
            entry.seen = performance.now();
            if (!entry.image)
            {
                promises.push(entry.pending ??= replace(entry, budget ? entry.preview : 0));
            }
        }
        return Promise.all(promises);
    }
    function release(source) {
        for (const entry of sources[source])
        {
            --entry.held;
        }
    }

    function plan(draws, now) {
        for (const entry of resident)
        {
            entry.pixels = 0;
        }
        for (const draw of draws)
        {
            const textures = dependencies[draw.material];
            if (!textures.length)
            {
                continue;
            }
            const pixels = draw.pixels;
            for (const entry of textures)
            {
                entry.pixels = Math.max(entry.pixels, pixels * bias);
                if (pixels)
                {
                    entry.seen = now;
                }
            }
        }
        const entries = [...resident];
        let wanted = 0, used = 0;
        for (const entry of entries)
        {
            let target = entry.preview;
            while (target && entry.levels[target].edge < entry.pixels)
            {
                --target;
            }
            entry.needed = target;
            entry.target = Math.min(target, entry.level);
            wanted += entry.levels[entry.target].bytes;
            used += Math.max(entry.reserved, entry.levels[entry.level].bytes);
        }
        trimming = wanted > available || (trimming && used > low);
        entries.sort((a, b) => a.pixels - b.pixels || a.seen - b.seen);
        if (trimming)
        {
            function reduce(entry, level) {
                if (entry.target < level)
                {
                    wanted += (entry.levels[level]?.bytes ?? 0) - entry.levels[entry.target].bytes;
                    entry.target = level;
                }
            }
            // Evict idle assets before reducing detail. A referenced model always
            // retains its own preview, even if the visible minimum exceeds the budget.
            for (const entry of entries)
            {
                if (wanted <= low)
                {
                    break;
                }
                if (!entry.pixels && now - entry.seen > 1500)
                {
                    reduce(entry, entry.preview + (entry.held ? 0 : 1));
                }
            }
            for (const entry of entries)
            {
                if (wanted <= low)
                {
                    break;
                }
                reduce(entry, entry.needed);
            }
            // Share reductions across visible surfaces. Sacrifice the most
            // over-sampled levels first instead of stripping a facade to 64 px.
            const levels = [];
            for (const entry of entries)
            {
                for (let mip = entry.target; mip < entry.preview; ++mip)
                {
                    levels.push({ entry, mip, cost: entry.pixels / entry.levels[mip].edge });
                }
            }
            levels.sort((a, b) => a.cost - b.cost);
            for (const { entry, mip } of levels)
            {
                if (wanted <= low)
                {
                    break;
                }
                reduce(entry, mip + 1);
            }
        }
        const schedule = (entry, level) => {
            entry.pending = replace(entry, level).catch(error => {
                entry.retry = performance.now() + 5000;
                console.warn("Keeping the previous mip for " + entry.info.file, error);
            });
        };
        for (const entry of entries)
        {
            if (entry.pending || entry.retry > now)
            {
                continue;
            }
            if (entry.target > entry.preview)
            {
                used -= entry.levels[entry.level].bytes;
                entry.image.destroy();
                entry.image = null;
                resident.delete(entry);
            }
            else if (entry.target > entry.level && inflight < 4)
            {
                schedule(entry, entry.target);
            }
        }
        for (let i = entries.length - 1; i >= 0 && inflight < 4; --i)
        {
            const entry = entries[i];
            if (!entry.pending && entry.retry <= now && entry.target < entry.level)
            {
                const level = entry.level - 1;
                const extra = entry.levels[level].bytes - entry.levels[entry.level].bytes;
                if (used + extra <= available)
                {
                    schedule(entry, level);
                    used += extra;
                }
            }
        }
    }
    return { prepare, release, revisions, get revision() { return revision; }, update(draws, now = performance.now()) {
        if (budget && now >= sample)
        {
            plan(draws, now);
            sample = now + 100;
        }
    } };
}
