import createSailor from "./SailorWeb.mjs";
import { createRenderer } from "./Renderer.mjs";

const canvas = document.querySelector("#sailor");
const loading = document.querySelector("#loading");
const progress = loading.querySelector("progress");
const message = loading.querySelector("p");
const run = new AbortController();
const listen = (target, event, fn, options) => target.addEventListener(event, fn, { ...options, signal: run.signal });

function stop(error) {
    if (run.signal.aborted)
    {
        return;
    }
    run.abort();
    if (error)
    {
        console.error(error);
    }
    loading.hidden = false;
    progress.hidden = true;
    message.textContent = error ? error.message || String(error) : "Game ended. Reload the page to restart.";
}

async function load(file, signal) {
    const response = await fetch(file, { signal });
    if (!response.ok)
    {
        throw new Error("Cannot load " + file + " (HTTP " + response.status + ").");
    }
    return response;
}

function bindInput(game) {
    // Sailor input uses virtual key codes. Preserve the physical WASD layout on non-Latin keyboards.
    const keys = { ShiftLeft: 160, ShiftRight: 161, ControlLeft: 162, ControlRight: 163,
        AltLeft: 164, AltRight: 165, ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40, Space: 32 };
    const key = event => {
        if (event.type === "keydown" && (event.metaKey || event.ctrlKey && !event.code.startsWith("Control")))
        {
            return;
        }
        const code = /^Key[A-Z]$|^Digit[0-9]$/.test(event.code) ? event.code.at(-1).charCodeAt(0)
            : keys[event.code] ?? event.keyCode;
        const captured = code > 0 && code < 256 && game._SailorKey(code, event.type === "keydown");
        if (event.type === "keydown" && !event.altKey && [...event.key].length === 1)
        {
            for (let i = 0; i < event.key.length; i++)
            {
                game._SailorCharacter(event.key.charCodeAt(i));
            }
        }
        if (captured || event.code === "Space" || event.code === "Backspace" || event.code.startsWith("Arrow"))
        {
            event.preventDefault();
        }
    };
    listen(window, "keydown", key);
    listen(window, "keyup", key);
    let pointer, previousX, previousY;
    let capture = false;
    game.isMouseCaptured = () => capture && (document.pointerLockElement === canvas ||
        pointer !== undefined && canvas.hasPointerCapture(pointer));
    game.captureMouse = async value => {
        capture = value;
        if (capture)
        {
            // Tick runs after the press. WebKit may deny pointer lock outside
            // a gesture, but pointer capture still lets the user drag.
            try
            {
                await canvas.requestPointerLock?.();
            }
            catch
            {
                // Continue with the captured pointer's client coordinates.
            }
        }
        if (!capture && document.pointerLockElement === canvas)
        {
            document.exitPointerLock();
        }
    };
    const reset = () => {
        pointer = previousX = previousY = undefined;
        game.captureMouse(false);
        game._SailorFocus(false);
    };
    run.signal.addEventListener("abort", () => game.captureMouse(false), { once: true });
    listen(window, "blur", reset);
    listen(window, "focus", () => game._SailorFocus(true));
    const mouse = event => {
        const bounds = canvas.getBoundingClientRect();
        const x = canvas.width / bounds.width, y = canvas.height / bounds.height;
        const locked = document.pointerLockElement === canvas;
        const move = event.type === "pointermove";
        const dx = locked ? event.movementX : event.clientX - previousX;
        const dy = locked ? event.movementY : event.clientY - previousY;
        previousX = event.clientX;
        previousY = event.clientY;
        game._SailorMouse((event.clientX - bounds.left) * x, (event.clientY - bounds.top) * y,
            move && dx || 0, move && dy || 0, -event.deltaY / 100 || 0);
    };
    listen(canvas, "pointermove", mouse);
    listen(canvas, "pointerdown", event => {
        canvas.focus();
        pointer = event.pointerId;
        canvas.setPointerCapture(pointer);
        mouse(event);
        game._SailorButton([0, 2, 1][event.button] ?? 3, true);
    });
    listen(canvas, "pointerup", event => {
        mouse(event);
        game._SailorButton([0, 2, 1][event.button] ?? 3, false);
        pointer = undefined;
    });
    listen(canvas, "pointercancel", () => {
        reset();
        if (document.hasFocus())
        {
            game._SailorFocus(true);
        }
    });
    listen(canvas, "contextmenu", event => event.preventDefault());
    listen(canvas, "wheel", event => { event.preventDefault(); mouse(event); }, { passive: false });
}

function prepareAudio(sources) {
    if (!sources.length || !window.AudioContext)
    {
        return;
    }
    const context = new AudioContext();
    run.signal.addEventListener("abort", () => context.close(), { once: true });
    const sounds = new Map();
    const spatial = [];
    const resume = () => {
        context.resume();
        window.removeEventListener("keydown", resume);
        canvas.removeEventListener("pointerdown", resume);
    };
    listen(window, "keydown", resume);
    listen(canvas, "pointerdown", resume);
    listen(document, "visibilitychange", () => {
        if (document.hidden)
        {
            context.suspend();
        }
        else
        {
            context.resume();
        }
    });
    for (const clip of sources)
    {
        if (!sounds.has(clip.file))
        {
            sounds.set(clip.file, load(clip.file).then(response => response.arrayBuffer())
                .then(data => context.decodeAudioData(data)));
        }
        sounds.get(clip.file).then(buffer => {
            if (run.signal.aborted)
            {
                return;
            }
            const source = new AudioBufferSourceNode(context, { buffer, loop: clip.loop, playbackRate: clip.pitch });
            const gain = new GainNode(context, { gain: clip.volume });
            source.connect(gain);
            if (clip.spatial)
            {
                const panner = new PannerNode(context, { refDistance: clip.minDistance, maxDistance: clip.maxDistance });
                spatial.push({ panner, index: clip.node * 16 });
                gain.connect(panner).connect(context.destination);
            }
            else
            {
                gain.connect(context.destination);
            }
            source.start();
        }).catch(error => console.warn("Audio playback failed", clip.file, error));
    }
    return ({ camera, models }) => {
        if (!spatial.length)
        {
            return;
        }
        const listener = context.listener;
        for (let i = 0; i < 3; i++)
        {
            const axis = "XYZ"[i];
            listener["position" + axis].value = camera[12 + i];
            listener["forward" + axis].value = -camera[8 + i];
            listener["up" + axis].value = camera[4 + i];
            for (const { panner, index } of spatial)
            {
                panner["position" + axis].value = models[index + 12 + i];
            }
        }
    };
}

async function start() {
    if (!navigator.gpu)
    {
        throw new Error("WebGPU is unavailable. Open this game in a WebGPU browser on localhost or HTTPS.");
    }
    let diagnostic;
    const [adapter, game, manifest, scene, geometry, assets, { programs, requiredLimits }] = await Promise.all([
        navigator.gpu.requestAdapter({ powerPreference: "high-performance" }),
        createSailor({ canvas, printErr: text => { diagnostic = text; console.error(text); } }),
        load("game.json").then(r => r.json()), load("scene.world").then(r => r.arrayBuffer()),
        load("geometry.bin").then(r => r.arrayBuffer()), load("assets.bin").then(r => r.arrayBuffer()),
        load("shaders.json").then(r => r.json())
    ]);
    if (!adapter)
    {
        throw new Error("No WebGPU device is available. Check browser hardware acceleration.");
    }
    document.title = loading.querySelector("h1").textContent = manifest.name;
    progress.value = 1;
    message.textContent = "Preparing graphics…";
    const requiredFeatures = adapter.features.has("float32-filterable") ? ["float32-filterable"] : [];
    requiredLimits.maxBufferSize = manifest.meshes.reduce((max, mesh) => Math.max(max, mesh.bytes),
        Math.max(Math.min(256 * 1024 * 1024, adapter.limits.maxBufferSize), geometry.byteLength));
    for (const [limit, value] of Object.entries(requiredLimits))
    {
        if (value > adapter.limits[limit])
        {
            throw new Error("This game requires " + limit + " = " + value + ". The GPU supports " + adapter.limits[limit] + ".");
        }
    }
    const device = await adapter.requestDevice({ requiredFeatures, requiredLimits });
    run.signal.addEventListener("abort", () => device.destroy(), { once: true });
    device.lost.then(info => stop(new Error("WebGPU device lost. Reload the page. " + info.message)));
    listen(device, "uncapturederror", event => stop(event.error));
    const maxDimension = device.limits.maxTextureDimension2D / Math.max(1, manifest.graphics.resolutionFactor);
    const resize = () => {
        const scale = Math.min(devicePixelRatio, 2,
            maxDimension / Math.max(1, canvas.clientWidth, canvas.clientHeight));
        const width = Math.max(1, Math.round(canvas.clientWidth * scale));
        const height = Math.max(1, Math.round(canvas.clientHeight * scale));
        if (canvas.width === width && canvas.height === height)
        {
            return false;
        }
        canvas.width = width;
        canvas.height = height;
        return true;
    };
    resize();
    const renderer = await createRenderer(device, canvas, manifest, geometry, programs, load, game);
    if (run.signal.aborted)
    {
        return;
    }
    progress.value = 3;
    message.textContent = "Starting world…";
    const pointer = game._malloc(scene.byteLength);
    const packed = assets.byteLength && game._malloc(assets.byteLength);
    if (!pointer || (assets.byteLength && !packed))
    {
        throw new Error("Not enough memory to open the scene.");
    }
    game.HEAPU8.set(new Uint8Array(scene), pointer);
    game.HEAPU8.set(new Uint8Array(assets), packed);
    bindInput(game);
    const objects = game._SailorStart(pointer, scene.byteLength, canvas.width, canvas.height, packed, assets.byteLength);
    game._free(packed);
    game._free(pointer);
    if (objects !== manifest.objects)
    {
        throw new Error(diagnostic || "The scene does not match the build.");
    }
    const audio = prepareAudio(manifest.audio);
    const interval = manifest.graphics.fpsCap > 0 ? 1000 / manifest.graphics.fpsCap : 0;
    let previous, elapsed = 0, nextFrame = 0;
    listen(document, "visibilitychange", () => {
        previous = undefined;
        nextFrame = 0;
    });
    function frame(now) {
        if (run.signal.aborted)
        {
            return;
        }
        try
        {
            // Advance the deadline by whole intervals so 60 Hz RAF timestamps
            // just under 16.667 ms apart do not halve the requested frame rate.
            if (loading.hidden && interval)
            {
                if (now + 0.5 < nextFrame)
                {
                    requestAnimationFrame(frame);
                    return;
                }
                nextFrame = (now - nextFrame >= interval ? now : nextFrame) + interval;
            }
            if (resize())
            {
                game._SailorResize(canvas.width, canvas.height);
            }
            if (loading.hidden && previous !== undefined)
            {
                elapsed += Math.min(now - previous, 100);
            }
            previous = now;
            const chunks = renderer.publish();
            const warming = !loading.hidden && chunks.pending;
            if (warming && chunks.error)
            {
                throw chunks.error;
            }
            const address = game._SailorTick(Math.round(elapsed), canvas.clientWidth, canvas.clientHeight);
            if (!game._SailorRunning())
            {
                return stop();
            }
            if (!address)
            {
                throw new Error(diagnostic || "The engine stopped.");
            }
            const fogSun = manifest.fog && game._SailorFogSun(...manifest.fog.sceneSun);
            // WebFrame in App.cpp. Reacquire these views after each Tick because the heap can grow.
            const heap = game.HEAPU8.buffer;
            const [frameData, camera, models, sky, lights, count, shadowLight, ui, bones, boneCount, skeletons, shadows,
                sources, countObjects, terrain, terrainCount, cameras, cameraCount, history, probes, solarMinute, lods] =
                new Uint32Array(heap, address, 22);
            const projections = (pointer, levels) => {
                const [matrices, indices, sizes, maps] = new Uint32Array(heap, pointer, 4);
                return { lods: new Uint8Array(heap, levels, countObjects * (maps + 1)),
                    shadowMatrices: new Float32Array(heap, matrices, maps * 16),
                    shadowSizes: new Uint32Array(heap, sizes, maps), shadowIndices: new Uint32Array(heap, indices, count) };
            };
            const [width, height] = new Uint32Array(heap, frameData + 52 * 4, 2); // UboFrameData::m_viewportSize
            const view = {
                ...projections(shadows, lods), history, cameras: [], solarMinute: solarMinute | 0,
                probes: new Uint32Array(heap, probes, 32 * 12),
                bones: new Float32Array(heap, bones, boneCount * 16), skeletons: new Uint32Array(heap, skeletons, countObjects),
                sources: new Uint32Array(heap, sources, countObjects),
                terrain: new Uint32Array(heap, terrain, terrainCount * 12),
                frame: new Float32Array(heap, frameData, 58), camera: new Float32Array(heap, camera, 16),
                width, height,
                models: new Float32Array(heap, models, countObjects * 16), sky: sky && new Float32Array(heap, sky, 31),
                lights: new Float32Array(heap, lights, count * 24), shadowLight, ui: ui && new Uint32Array(heap, ui, 9),
                fogSun: fogSun && new Float32Array(heap, fogSun, 8)
            };
            for (let i = 0; i < cameraCount; ++i)
            {
                const start = cameras + i * 78 * 4;
                const [target, matrices, revision, selection] = new Uint32Array(heap, start + 74 * 4, 4);
                view.cameras.push({ ...view, ...projections(matrices, selection), target, history: revision, ui: null, cameras: null,
                    frame: new Float32Array(heap, start, 58), camera: new Float32Array(heap, start + 58 * 4, 16),
                    width: manifest.renderTargets[target].width, height: manifest.renderTargets[target].height });
            }
            renderer.draw(view, warming);
            if (warming)
            {
                if (chunks.total)
                {
                    progress.value = 3 + chunks.loaded / chunks.total;
                    message.textContent = "Loading world… " + chunks.loaded + " / " + chunks.total;
                }
                requestAnimationFrame(frame);
                return;
            }
            audio?.(view);
            if (!loading.hidden)
            {
                loading.hidden = true;
                canvas.focus({ preventScroll: true });
            }
            requestAnimationFrame(frame);
        }
        catch (error)
        {
            stop(error);
        }
    }
    requestAnimationFrame(frame);
}

start().catch(stop);
