import assert from "node:assert/strict";
import { test } from "node:test";
import { createTextureStream } from "../../../Runtime/GraphicsDriver/WebGPU/Textures.mjs";
import { visibility } from "../../../Runtime/GraphicsDriver/WebGPU/Shadows.mjs";
import { environmentLighting } from "../../../Runtime/GraphicsDriver/WebGPU/Reflections.mjs";

function textures(budget, hysteresis = 0, wait) {
    const files = ["road", "car"];
    const scene = {
        textureBudgetMiB: budget, textureHysteresisMiB: hysteresis, graphics: { lodBias: 0 },
        materials: files.map(file => ({ textures: { albedo: { file, mips: true } } })),
        meshes: files, terrainMaterials: [], draws: files.map((_, i) => ({ source: i, material: i })),
        images: Object.fromEntries(files.map(file => [file, [512, 256, 128, 64].map(width =>
            ({ file: file + width, width, height: width }))]))
    };
    const materials = files.map(() => ({ resources: {} }));
    const requests = [], live = new Set();
    const stream = createTextureStream(scene, materials, async ({ file }) => {
        requests.push(file);
        await wait?.(file);
        live.add(file);
        return { createView: () => file, destroy: () => live.delete(file) };
    }, 0);
    let now = performance.now();
    return { ...stream, requests, live, view: i => materials[i].resources.albedo,
        async tick(road, car, dt = 125) {
            stream.update([{ material: 0, pixels: road }, { material: 1, pixels: car }], now += dt);
            await new Promise(resolve => setImmediate(resolve));
        }
    };
}

test("A pending mip reserves its bytes and keeps the previous bound view usable", async () => {
    const hold = Promise.withResolvers();
    const t = textures(2, 0, file => file === "road512" && hold.promise);
    await t.prepare(0);
    await t.prepare(1);
    for (let i = 0; i < 3; ++i)
    {
        await t.tick(512, 0);
    }
    assert.deepEqual(t.requests.slice(0, 5), ["road64", "car64", "road128", "road256", "road512"]);
    assert.equal(t.view(0), "road256");
    for (let i = 0; i < 4; ++i)
    {
        await t.tick(0, 512);
    }
    assert.equal(t.view(1), "car256");
    assert.ok(!t.requests.includes("car512"));
    hold.resolve();
    await t.tick(0, 512);
    assert.equal(t.view(0), "road512");
    t.release(0);
    await t.tick(0, 512, 2000);
    assert.deepEqual([...t.live], ["car512"]);
    await t.prepare(0);
    assert.equal(t.view(0), "road64");
});

test("Texture pressure trims to the low watermark and never drops a held preview", async () => {
    const t = textures(2, 1);
    await t.prepare(0);
    await t.prepare(1);
    for (let i = 0; i < 6; ++i)
    {
        await t.tick(512, 512);
    }
    assert.deepEqual(t.live, new Set(["road256", "car256"]));
    const requests = t.requests.length;
    await t.tick(512, 512);
    assert.equal(t.requests.length, requests);

    const tight = textures(1, 1);
    await tight.prepare(0);
    await tight.tick(512, 0);
    assert.equal(tight.view(0), "road64");
    const unlimited = textures(0);
    await unlimited.prepare(1);
    assert.equal(unlimited.view(1), "car512");
});

test("Sky updates accumulate across midnight, with a separate threshold for the sun", () => {
    const sky = new Float32Array(31);
    const update = environmentLighting(false, []);
    let captures = 0;
    function set(degrees, minute) {
        sky[0] = Math.sin(degrees * Math.PI / 180);
        sky[1] = -Math.cos(degrees * Math.PI / 180);
        update(null, sky, minute, () => ++captures);
        return captures;
    }
    assert.equal(set(0, 1435), 1);
    sky[15] = .7; // Cloud coverage alone does not change irradiance.
    assert.equal(set(3, 24), 1);
    assert.equal(set(3, 25), 2);
    assert.equal(set(7, 26), 2);
    assert.equal(set(8, 26), 3);
    sky[8] = 1;
    assert.equal(set(8, 26), 4);
    sky[29] = .01;
    assert.equal(set(8, 26), 5);
});

test("Enabling the environment cache restores the previous filtered result", () => {
    const update = environmentLighting(true, []);
    let captures = 0;
    const sky = new Float32Array(31);
    sky[1] = -1;
    for (const intensity of [1, 2, 1, 3, 4, 5, 1, 2])
    {
        sky[4] = intensity;
        update(null, sky, -1, () => ++captures);
    }
    assert.equal(captures, 6);
});

test("Reusing a static cascade leaves moving skinned casters active", () => {
    const cull = visibility();
    const identity = [1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1];
    const frame = new Float32Array(58);
    frame.set(identity);
    frame.set(identity, 16);
    frame.set([.01, 100], 54);
    const model = new Float32Array(identity);
    const view = { models: model, frame, height: 720, sources: new Uint32Array(1), lods: new Uint8Array(3),
        shadowMatrices: new Float32Array([...identity, ...identity]), shadowSizes: new Uint32Array([1024,512]) };
    const fixed = { page: { commands: new Map() }, objects: [0], moving: false, castsShadow: true, bounds: [0,0,.5,.2] };
    const draws = [fixed, { ...fixed, moving: true, skinOffset: 0, indexOffset: 24 }];
    assert.deepEqual([...cull(view, draws, model, true)], [3,3]);
    assert.deepEqual([...cull(view, draws, model, false)], [2,2]);
    fixed.page.commands.set("shadow0", "directional");
    const single = { ...view, shadowSizes: view.shadowSizes.subarray(0, 1),
        shadowMatrices: view.shadowMatrices.subarray(0, 16), lods: view.lods.subarray(0, 2) };
    assert.deepEqual([...cull(single, draws, model, false)], [2]);
    assert.deepEqual([...cull(view, draws, model, false)], [2,3]);
    assert.equal(fixed.page.commands.get("shadow0"), "directional");
    view.shadowMatrices[12] = .1;
    assert.deepEqual([...cull(view, draws, model, false)], [3,2]);
    view.shadowMatrices[12] = 2;
    assert.deepEqual([...cull(view, draws, model, false)], [3,2]);
    assert.deepEqual([...cull(view, draws, model, false)], [0,2]);

    fixed.page.commands.set("shadow1", "previous spot light");
    const off = { ...view, shadowSizes: new Uint32Array(), shadowMatrices: new Float32Array() };
    assert.deepEqual([...cull(off, draws, model, false)], []);
    assert.equal(fixed.page.commands.has("shadow1"), false);
    assert.equal(fixed.casters.length, 0);
    assert.deepEqual([...cull(view, draws, model, false)], [3,3]);
    assert.deepEqual([...fixed.casters], [0,1]);
});

test("Camera LOD and a streamed instance offset do not invalidate fixed light projections", () => {
    const cull = visibility();
    const identity = new Float32Array([1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]);
    const frame = new Float32Array(58);
    frame.set(identity);
    frame.set(identity, 16);
    frame.set([.01, 100], 54);
    const view = { frame, height: 720, models: identity, sources: new Uint32Array(1),
        shadowMatrices: identity, shadowSizes: new Uint32Array([512]), lods: new Uint8Array([0,1]) };
    const geometry = {};
    const batch = index => ({ geometry, objects: [index], page: { commands: new Map() }, moving: false,
        castsShadow: true, bounds: [0,0,0,1], lods: [{},{}] });
    const old = new Float32Array(96);
    old.set(identity);
    let draw = batch(0);
    assert.deepEqual([...cull(view, [draw], old, true)], [3]);
    assert.equal(draw.visible[0], 1);
    assert.equal(draw.shadows[0][0], 2);
    view.lods[0] = 1;
    assert.deepEqual([...cull(view, [draw], old, false)], [0]);
    assert.equal(draw.visible[0], 2);
    view.models = new Float32Array([...identity, ...identity]);
    view.sources = new Uint32Array(2);
    view.lods = new Uint8Array([0,1,0,1]);
    draw = batch(1);
    assert.deepEqual([...cull(view, [draw], old, true)], [2]);
    old.set(identity, 48);
    view.lods[3] = 0;
    assert.deepEqual([...cull(view, [draw], old, false)], [1]);
    assert.equal(draw.shadows[0][0], 1);
    assert.deepEqual([...cull(view, [], old, true)], [3]);
});
