import assert from "node:assert/strict";
import { test } from "node:test";
import { createCache } from "../../../Runtime/Platform/Web/Cache.mjs";

function setup() {
    const entries = new Map();
    const store = {
        match: async key => entries.get(key)?.clone(),
        put: async (key, response) => entries.set(key, response.clone())
    };
    globalThis.location = { href: "https://example.test/games/demo/" };
    globalThis.caches = { open: async () => store };
    return { entries, store };
}

test("restart reuses all unchanged files, replacing only the changed FileId", async () => {
    const { entries } = setup();
    const bodies = { "a.glb": "first", "b.png": "image", "c.world": "chunk" };
    const hashes = { "a.glb": "h1", "b.png": "h2", "c.world": "h3" };
    const requests = [];
    const fetcher = async (file, options) => {
        assert.equal(options.cache, "no-store");
        assert.equal(options.integrity, hashes[file]);
        requests.push(file);
        return new Response(bodies[file]);
    };
    async function launch() {
        const cache = createCache(fetcher);
        for (const file in bodies)
        {
            assert.equal(await (await cache.load(file, hashes)).text(), bodies[file]);
        }
        return requests.splice(0);
    }
    assert.deepEqual(await launch(), Object.keys(bodies));
    assert.deepEqual(await launch(), []);
    bodies["a.glb"] = "changed";
    hashes["a.glb"] = "h4";
    assert.deepEqual(await launch(), ["a.glb"]);
    assert.equal(entries.size, 3);
    assert.deepEqual(await launch(), []);
    location.href = "https://example.test/games/other/";
    assert.deepEqual(await launch(), Object.keys(bodies));
});

test("failed and partial downloads can be retried without evicting a previous version", async () => {
    const { entries } = setup();
    const old = { file: "old" }, next = { file: "new" };
    const cache = createCache(async () => new Response("first"));
    await cache.load("file", old);
    const offline = createCache(async () => { throw new Error("offline"); });
    await assert.rejects(offline.load("file", next), /offline/);
    for (const status of [404, 206])
    {
        const failure = createCache(async () => new Response("error", { status }));
        assert.equal((await failure.load("file", next)).status, status);
        assert.equal(await (await offline.load("file", old)).text(), "first");
    }
    await createCache(async () => new Response("second")).load("file", next);
    assert.equal(await (await offline.load("file", next)).text(), "second");
    assert.equal(entries.size, 1);
});

test("abort while looking up the cache does not start a transfer", async () => {
    const { entries } = setup();
    const controller = new AbortController();
    const cache = createCache(() => assert.fail("unexpected network request"));
    const load = cache.load("file", { file: "hash" }, { signal: controller.signal });
    controller.abort();
    await assert.rejects(load, { name: "AbortError" });
    assert.equal(entries.size, 0);
});

for (const failure of ["open", "match", "put", "disabled"])
{
    test("network fallback on storage failure: " + failure, async () => {
        const { store } = setup();
        if (failure === "disabled") delete globalThis.caches;
        else (failure === "open" ? caches : store)[failure] = async () => { throw new Error(failure); };
        const cache = createCache(async () => new Response("data"));
        assert.equal(await (await cache.load("file", { file: "hash" })).text(), "data");
    });
}
