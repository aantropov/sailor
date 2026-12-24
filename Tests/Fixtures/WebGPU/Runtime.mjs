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
    game._SailorStartPackage = (...args) => {
        assert.equal(args.length, 6);
        assert.equal(files.size, 11);
        assert.deepEqual(files.get("/ProjectSettings.yaml"), [1, 2]);
        assert.deepEqual(files.get("/Content/house.mat"), [...new TextEncoder().encode(content["house.mat"].text)]);
        assert.deepEqual(files.get("/Content/StreamingAssets/таблица.txt"), [1, 2]);
        return 3;
    };
    const content = Object.fromEntries(Array.from({ length: 8 }, (_, i) => ["actors/" + i + ".glb", file]));
    content["StreamingAssets/таблица.txt"] = file;
    content["house.mat"] = { text: "name: Кућа\n" };
    const read = async id => {
        assert.ok(id === file || id === "ProjectSettings.yaml");
        peak = Math.max(peak, ++running);
        await setImmediate();
        --running;
        return data;
    };
    assert.equal(await startGame(game, data, data, content, read, 10, 10), 3);
    assert.ok(peak > 1 && peak <= 6);
    for (const bad of ["../escape", "/Content/bad", "a/./b", "C:/bad", "a\\b", "a//b", "x\0y"])
    {
        for (const entry of [file, { text: "test" }])
        {
            await assert.rejects(startGame(game, data, data, { [bad]: entry }, assert.fail), /Invalid content entry/);
        }
    }
    for (const entry of ["../x.data", { text: 3 }, null, [file]])
    {
        await assert.rejects(startGame(game, data, data, { valid: entry }, assert.fail), /Invalid content entry/);
    }
    await assert.rejects(startGame(game, data, data, { valid: file }, async () => { throw new Error("missing file"); }), /missing file/);
});

const road = "0123456789abcdef0123456789abcdef.glb";

function transport() {
    const game = wasm();
    const requests = [], completed = [];
    let next = 1024;
    const allocate = game._malloc;
    game._malloc = count => {
        allocate();
        const result = next;
        next += count;
        return result;
    };
    game._SailorStreamProgress = () => 8;
    game._SailorWorldReady = (id, ptr, size) => {
        const key = game.HEAPU8.subarray(id, game.HEAPU8.indexOf(0, id));
        completed.push([new TextDecoder().decode(key), ...game.HEAPU8.subarray(ptr, ptr + size)]);
        return true;
    };
    const mounted = new Map();
    game.FS = {
        writeFile: (path, data, options) => mounted.set(path, options.canOwn ? data : data.slice()),
        unlink: path => assert.ok(mounted.delete(path)),
        mkdirTree() {},
        symlink: (path, name) => mounted.set(name, mounted.get(path))
    };
    game._SailorModelReady = (id, loaded) => {
        completed.push([id, ...loaded ? mounted.get("/Cache/" + road) : []]);
        return true;
    };
    const files = assets(game, (file, signal) => {
        const { promise, resolve, reject } = Promise.withResolvers();
        function finish(...values) {
            const bytes = Uint8Array.of(...values).buffer;
            resolve({ arrayBuffer: async () => bytes });
            return bytes;
        }
        requests.push({ file, signal, reject, finish });
        return promise;
    }, assert.fail);
    return { game, requests, completed, files, mounted };
}

test("A canceled HTTP response cannot complete a new load of the same world", async () => {
    const { game, requests, completed } = transport();
    game.requestWorld("road", "road.world");
    game.cancelWorld("road");
    game.requestWorld("road", "road.world");
    assert.equal(requests[0].signal.aborted, true);
    requests[1].finish(2);
    requests[0].finish(1);
    await setImmediate();
    assert.deepEqual(completed, [["road", 2]]);
    assert.equal(game.freed.length, 2);
});

test("A retired model cannot complete or fail a newer request for its slot", async () => {
    const { game, requests, completed, files } = transport();
    game.requestWorld("1", "cell.world");
    for (let i = 0; i < 2; i++)
    {
        game.requestModel(1, road);
        game.cancelModel(1);
        assert.equal(requests.at(-1).signal.aborted, true);
    }
    game.requestModel(1, road);
    assert.equal(requests[0].signal.aborted, false);
    const stale = requests[1].finish(1);
    requests[2].reject(new Error("late failure"));
    const current = requests[3].finish(3);
    await files.ready();
    if (ArrayBuffer.prototype.transfer)
    {
        assert.equal(stale.byteLength, 0);
        assert.equal(current.byteLength, 0);
    }
    assert.deepEqual(completed, [[1, 3]]);
    assert.equal(game.freed.length, 0);
    assert.equal(files.progress().error, false);
    requests[0].finish(7);
    await setImmediate();
    assert.deepEqual(completed[1], ["1", 7]);
});

test("An empty startup mesh reports a failed upload even without world streaming", async t => {
    t.mock.method(console, "warn", () => {});
    const { game, requests, completed, files } = transport();
    game._SailorStreamProgress = () => 0;
    game.requestModel(1, road);
    requests[0].finish();
    await files.ready();
    assert.deepEqual(completed, [[1]]);
    assert.ok(files.progress().error.message.includes(road));
});

test("A GLB is shared by simultaneous users and the temporary mount is released", async () => {
    const { game, requests, completed, files, mounted } = transport();
    game.requestModel(1, road);
    game.requestModel(1, road);
    assert.equal(requests.length, 1);
    requests[0].finish(1, 2, 3);
    await files.ready();
    assert.deepEqual(completed, [[1, 1, 2, 3]]);
    assert.equal(mounted.size, 0);
    assert.throws(() => game.requestModel(1, "../" + road), /Invalid model/);
});

test("The model importer reuses a GLB mounted for animation", async () => {
    const { game, requests, completed } = transport();
    game._SailorStartPackage = () => 1;
    const bytes = Uint8Array.of(7, 8);
    await startGame(game, bytes, bytes, { "character.glb": road }, async file => {
        assert.ok(file === road || file === "ProjectSettings.yaml");
        return bytes;
    }, 1, 1);
    game.requestModel(1, road);
    assert.deepEqual(requests, []);
    assert.deepEqual(completed, [[1, 7, 8]]);
});

test("An inactive character mounts its clips only while the GLB is resident", async () => {
    const { game, requests, completed, files, mounted } = transport();
    game._SailorStartPackage = () => 1;
    const bytes = Uint8Array.of(7, 8);
    await startGame(game, bytes, bytes, { "actor.glb": { model: road } }, async file => {
        assert.equal(file, "ProjectSettings.yaml");
        return bytes;
    }, 1, 1);
    assert.equal(requests.length, 0);
    assert.ok(!mounted.has("/Cache/" + road));
    game.requestModel(2, road);
    requests[0].finish(4, 5);
    await files.ready();
    assert.deepEqual(completed, [[2, 4, 5]]);
    assert.deepEqual([...mounted.get("/Cache/" + road)], [4, 5]);
    game.releaseModel(road);
    assert.ok(!mounted.has("/Cache/" + road));
});

test("World transport reports failures to the importer and leaves retries to the engine", async t => {
    t.mock.method(console, "warn", () => {});
    const { game, requests, completed, files } = transport();
    const failure = new Error("offline");
    game.requestWorld("road", "road.world");
    requests[0].reject(failure);
    await setImmediate();
    assert.equal(files.progress().error, failure);
    assert.deepEqual(completed, [["road"]]);
    assert.equal(requests.length, 1);
    game.requestWorld("road", "road.world");
    requests[1].finish(3);
    await setImmediate();
    assert.deepEqual(completed, [["road"], ["road", 3]]);
});

test("Warmup waits for the engine queue after manifest parsing, even across heap growth", () => {
    const { game, files } = transport();
    new Uint32Array(game.HEAPU8.buffer, 8, 3).set([0, 1, 0]);
    assert.equal(files.progress().pending, true);
    new Uint32Array(game.HEAPU8.buffer, 8, 2).set([3, 2]);
    game._malloc(1);
    assert.deepEqual(files.progress(), { loaded: 3, total: 5, pending: true, error: false });
    new Uint32Array(game.HEAPU8.buffer, 8, 2).set([5, 0]);
    assert.equal(files.progress().pending, false);
    new Uint32Array(game.HEAPU8.buffer, 8, 3).set([4, 1, 1]);
    assert.equal(files.progress().error, true);
    game._SailorStreamProgress = () => 0;
    assert.equal(files.progress().pending, false);
});

test("The decoder closes the bitmap even if the engine rejects the upload", async t => {
    const game = wasm();
    const bitmap = { width: 4, height: 8, close: t.mock.fn() };
    globalThis.createImageBitmap = async () => bitmap;
    t.after(() => delete globalThis.createImageBitmap);
    const errors = [];
    const files = assets(game, async () => new Response(), e => errors.push(e.message), 512);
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

test("Packed texture channels survive decoding and mobile resizing", async t => {
    const game = wasm();
    const original = { width: 2048, height: 1024, close: t.mock.fn() };
    const scaled = { width: 1024, height: 512, close: t.mock.fn() };
    const options = { colorSpaceConversion: "none", premultiplyAlpha: "none" };
    globalThis.createImageBitmap = async (source, request) => {
        if (source instanceof Blob)
        {
            assert.deepEqual(request, options);
            return original;
        }
        assert.equal(source, original);
        assert.deepEqual(request, { ...options, resizeWidth: 1024, resizeHeight: 512 });
        return scaled;
    };
    t.after(() => delete globalThis.createImageBitmap);
    const files = assets(game, async () => new Response(), () => {}, 1024);
    game._SailorImageReady = (id, w, h) => {
        assert.deepEqual([id, w, h], [2, 1024, 512]);
        assert.equal(game.decodedImage, scaled);
        return true;
    };
    game.requestImage(2, "packed.png");
    await files.ready();
    assert.equal(original.close.mock.callCount(), 1);
    assert.equal(scaled.close.mock.callCount(), 1);
    assert.equal(game.decodedImage, null);
});

test("Image failure is recoverable only when the engine accepts the resident mip", async t => {
    t.mock.method(console, "warn", () => {});
    const game = wasm();
    const errors = [];
    const files = assets(game, async () => { throw new Error("offline"); },
        e => errors.push(e.message), 512);
    game._SailorImageReady = (id, width, height) => id === 1 && width === 0 && height === 0;
    game.requestImage(1, "high.png");
    await files.ready();
    assert.deepEqual(errors, []);
    game.requestImage(2, "preview.png");
    await assert.rejects(files.ready(), /offline/);
    assert.deepEqual(errors, ["offline"]);
});
