import createSailor from "./SailorWeb.mjs";
import { assets as prepareAssets, startGame, withBytes } from "./Assets.mjs";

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
    for (const [index, clip] of sources.entries())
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
                spatial.push({ panner, index: index * 16 });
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
    const [adapter, game, manifest, scene, catalog, geometry, { programs, requiredLimits }] = await Promise.all([
        navigator.gpu.requestAdapter({ powerPreference: "high-performance" }),
        createSailor({ canvas, printErr: text => { diagnostic = text; console.error(text); } }),
        load("game.json").then(r => r.json()), load("scene.world").then(r => r.arrayBuffer()),
        load("assets.yaml").then(r => r.arrayBuffer()), load("geometry.bin").then(r => r.arrayBuffer()),
        load("shaders.json").then(r => r.json())
    ]);
    if (!adapter)
    {
        throw new Error("No WebGPU device is available. Check browser hardware acceleration.");
    }
    document.title = loading.querySelector("h1").textContent = manifest.name;
    progress.value = 1;
    message.textContent = "Preparing graphics…";
    const requiredFeatures = ["float32-filterable", "indirect-first-instance"].filter(name => adapter.features.has(name));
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
    const resize = () => {
        const maxDimension = device.limits.maxTextureDimension2D / Math.max(1, game._SailorDisplayScale());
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
    game.preinitializedWebGPUDevice = device;
    const files = prepareAssets(game, load, stop, device.limits.maxTextureDimension2D);
    const clouds = manifest.sky ? await (await load("Clouds.bin")).arrayBuffer() : new ArrayBuffer(0);
    if (run.signal.aborted)
    {
        return;
    }
    progress.value = 3;
    message.textContent = "Starting world…";
    bindInput(game);
    const objects = await startGame(game, scene, catalog, manifest,
        file => load(file).then(response => response.arrayBuffer()), canvas.width, canvas.height);
    if (objects !== manifest.objects)
    {
        throw new Error(diagnostic || "The scene does not match the build.");
    }
    const data = new TextEncoder().encode(JSON.stringify(programs));
    const initialized = withBytes(game, data, (pointer, length) =>
        withBytes(game, geometry, (mesh, bytes) =>
            withBytes(game, clouds, (volume, size) =>
                game._SailorInitRenderer(pointer, length, mesh, bytes, volume, size))));
    if (!initialized)
    {
        throw new Error(diagnostic || "Could not initialize WebGPU.");
    }
    await files.ready();
    const audio = prepareAudio(manifest.audio);
    const fpsCap = game._SailorFpsCap();
    const interval = fpsCap > 0 ? 1000 / fpsCap : 0;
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
            if (!game._SailorCanRender())
            {
                requestAnimationFrame(frame);
                return;
            }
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
            const chunks = loading.hidden ? null : files.progress();
            const warming = chunks?.pending ?? false;
            if (chunks?.error)
            {
                throw diagnostic ? new Error(diagnostic) : chunks.error;
            }
            const address = game._SailorTick(Math.round(elapsed), canvas.clientWidth, canvas.clientHeight, warming);
            if (!game._SailorRunning())
            {
                return stop();
            }
            if (!address)
            {
                throw new Error(diagnostic || "The engine stopped.");
            }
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
            if (audio)
            {
                const heap = game.HEAPU8.buffer;
                const [camera, models] = new Uint32Array(heap, address, 2);
                audio({ camera: new Float32Array(heap, camera, 16),
                    models: new Float32Array(heap, models, manifest.audio.length * 16) });
            }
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
