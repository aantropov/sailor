import assert from "node:assert/strict";
import { test } from "node:test";
import { setImmediate } from "node:timers/promises";
import { assets, startGame, withBytes } from "../../../Runtime/Platform/Web/Assets.mjs";

function wasm() {
    const memory = new WebAssembly.Memory({ initial: 1 });
    return {
        get HEAPU8() { return new Uint8Array(memory.buffer); },
        _malloc() {
            // Every borrowed JS view into the old memory becomes detached.
            memory.grow(1);
            return 1024;
        },
        freed: [],
        _free(pointer) { this.freed.push(pointer); }
    };
}

test("The upload borrows a subrange after WASM memory growth and frees it on failure", () => {
    const game = wasm();
    const range = new Uint8Array([0, 10, 20, 30]).subarray(1, 3);
    assert.throws(() => withBytes(game, range, (address, size) => {
        assert.deepEqual([...game.HEAPU8.subarray(address, address + size)], [10, 20]);
        throw new Error("rejected");
    }), /rejected/);
    assert.deepEqual(game.freed, [1024]);
    game._malloc = () => 0;
    assert.throws(() => withBytes(game, range, assert.fail), /Insufficient memory/);
    assert.equal(withBytes(game, new ArrayBuffer(0), (ptr, size) => ptr + size), 0);
    assert.deepEqual(game.freed, [1024]);
});

test("Content is mounted by virtual path before game startup, without a packed byte stream", async () => {
    const file = "0234567890abcdef0123456789abcdef.data";
    const data = new Uint8Array([0, 1, 2, 0]).subarray(1, 3);
    const files = new Map();
    const game = wasm();
    let running = 0, peak = 0;
    game.FS = { mkdirTree() {}, writeFile(path, bytes) { files.set(path, [...bytes]); } };
    game._SailorStartPackage = (world, length, width, height, catalog, size, address, bytes) => {
        const manifest = JSON.parse(new TextDecoder().decode(game.HEAPU8.subarray(address, address + bytes)));
        assert.deepEqual(manifest, { models: [] });
        assert.equal(files.size, 10);
        assert.deepEqual(files.get("/Content/house.mat"), [...new TextEncoder().encode(content["house.mat"].text)]);
        assert.deepEqual(files.get("/Content/StreamingAssets/таблица.txt"), [1, 2]);
        return 3;
    };
    const content = Object.fromEntries(Array.from({ length: 8 }, (_, i) => ["actors/" + i + ".glb", file]));
    content["StreamingAssets/таблица.txt"] = file;
    content["house.mat"] = { text: "name: Кућа\n" };
    const read = async id => {
        assert.equal(id, file);
        peak = Math.max(peak, ++running);
        await setImmediate();
        --running;
        return data;
    };
    assert.equal(await startGame(game, data, data, { files: content, models: [] }, read, 10, 10), 3);
    assert.ok(peak > 1 && peak <= 6);
    for (const bad of ["../escape", "/Content/bad", "a/./b", "C:/bad", "a\\b", "a//b", "x\0y"])
    {
        for (const entry of [file, { text: "test" }])
        {
            await assert.rejects(startGame(game, data, data, { files: { [bad]: entry } }, assert.fail), /Invalid content entry/);
        }
    }
    for (const entry of ["../x.data", { text: 3 }, null, [file]])
    {
        await assert.rejects(startGame(game, data, data, { files: { valid: entry } }, assert.fail), /Invalid content entry/);
    }
    await assert.rejects(startGame(game, data, data, { files: { valid: file } }, async () => { throw new Error("missing file"); }), /missing file/);
});

function stream(count, maxConcurrentLoads = count) {
    const game = wasm();
    const requests = [], published = [];
    const chunks = Array.from({ length: count }, (_, index) => [null,
        { file: "near" + index, sources: [2 * index, 2 * index + 1] },
        { file: "far" + index, sources: [2 * index] }]);
    function set(index, distance, detail) {
        const view = new DataView(game.HEAPU8.buffer, 8 + index * 8);
        view.setFloat32(0, distance, true);
        view.setUint32(4, detail, true);
    }
    game._SailorChunkRequests = () => 8;
    game._SailorRequestMesh = () => 1;
    game._SailorPublishChunk = (world, index, detail, ptr, size) => {
        published.push([index, detail, ...game.HEAPU8.subarray(ptr, ptr + size)]);
        return true;
    };
    const { publish } = assets(game, { streams: [{ chunks, maxConcurrentLoads, maxPublicationsPerFrame: 1 }] },
        (file, signal) => {
            const { promise, resolve, reject } = Promise.withResolvers();
            requests.push({ file, signal, reject, finish: value => resolve(new Response(Uint8Array.of(value))) });
            return promise;
        }, assert.fail);
    return { game, requests, set, published, publish };
}

test("Chunk reads prioritize the nearest request and obey both publication budgets across heap growth", async () => {
    const { set, requests, publish, published } = stream(3, 2);
    set(0, 100, 1);
    set(1, 50, 1);
    set(2, 20, 2);
    publish();
    assert.deepEqual(requests.map(r => r.file), ["far2", "near1"]);
    requests[1].finish(45);
    requests[0].finish(30);
    await setImmediate();
    publish();
    assert.deepEqual(published, [[2, 2, 30]]);
    assert.equal(requests[2].file, "near0");
    requests[2].finish(60);
    await setImmediate();
    publish();
    assert.deepEqual(published, [[2, 2, 30], [1, 1, 45]]);
    publish();
    assert.deepEqual(published[2], [0, 1, 60]);
    assert.deepEqual(publish(), { loaded: 3, total: 3, pending: false });
});

test("A late response cannot replace the new detail and a replacement waits for all mesh dependencies", async () => {
    const { game, set, requests, publish, published } = stream(1);
    set(0, 1, 1);
    publish();
    set(0, 80, 2);
    publish();
    assert.equal(requests[0].signal.aborted, true);
    requests[1].finish(20);
    requests[0].finish(10);
    await setImmediate();
    publish();
    assert.deepEqual(published, [[0, 2, 20]]);
    set(0, 1, 1);
    publish();
    requests[2].finish(50);
    await setImmediate();
    game._SailorRequestMesh = id => id === 0 ? 1 : 0;
    publish();
    assert.equal(published.length, 1);
    game._SailorRequestMesh = () => 1;
    publish();
    set(0, 1500, 0);
    publish();
    assert.deepEqual(published, [[0, 2, 20], [0, 1, 50], [0, 0]]);
    assert.equal(game.freed.length, 2);
});

test("A failed chunk fetch is reported and retried with a delay", async t => {
    t.mock.method(console, "warn", () => {});
    let now = 0;
    t.mock.method(performance, "now", () => now);
    const { set, requests, publish, published } = stream(1);
    set(0, 1, 1);
    publish();
    const failure = new Error("offline");
    requests[0].reject(failure);
    await setImmediate();
    assert.equal(publish().error, failure);
    assert.equal(requests.length, 1);
    now = 2100;
    publish();
    requests[1].finish(2);
    await setImmediate();
    publish();
    assert.deepEqual(published, [[0, 1, 2]]);
    assert.equal(publish().error, undefined);
});

test("The decoder closes the bitmap even if the engine rejects the upload", async t => {
    const game = wasm();
    const bitmap = { width: 4, height: 8, close: t.mock.fn() };
    globalThis.createImageBitmap = async () => bitmap;
    t.after(() => delete globalThis.createImageBitmap);
    const errors = [];
    const files = assets(game, { streams: [] }, async () => new Response(), e => errors.push(e.message), 512);
    game._SailorImageReady = (id, w, h) => {
        assert.equal(game.decodedImage, bitmap);
        assert.deepEqual([id, w, h], [1, 4, 8]);
        return false;
    };
    game.requestImage(1, "color.png");
    await assert.rejects(files.ready(), /color.png/);
    assert.deepEqual(errors, ["Failed to upload color.png"]);
    assert.equal(game.decodedImage, null);
    assert.equal(bitmap.close.mock.callCount(), 1);
});

test("Image failure is recoverable only when the engine accepts the resident mip", async t => {
    t.mock.method(console, "warn", () => {});
    const game = wasm();
    const errors = [];
    const files = assets(game, { streams: [] }, async () => { throw new Error("offline"); },
        e => errors.push(e.message), 512);
    game._SailorImageReady = (id, width, height) => id === 1 && width === 0 && height === 0;
    game.requestImage(1, "high.png");
    await files.ready();
    assert.deepEqual(errors, []);
    game.requestImage(2, "preview.png");
    await assert.rejects(files.ready(), /offline/);
    assert.deepEqual(errors, ["offline"]);
});
