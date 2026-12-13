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

async function load(file) {
    const response = await fetch(file);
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
    listen(window, "blur", () => game._SailorFocus(false));
    listen(window, "focus", () => game._SailorFocus(true));
    const mouse = event => {
        const bounds = canvas.getBoundingClientRect();
        const x = canvas.width / bounds.width, y = canvas.height / bounds.height;
        game._SailorMouse((event.clientX - bounds.left) * x, (event.clientY - bounds.top) * y,
            event.movementX * x || 0, event.movementY * y || 0, -event.deltaY / 100 || 0);
    };
    listen(canvas, "pointermove", mouse);
    listen(canvas, "pointerdown", event => {
        canvas.focus();
        canvas.setPointerCapture(event.pointerId);
        mouse(event);
        game._SailorButton([0, 2, 1][event.button] ?? 3, true);
    });
    listen(canvas, "pointerup", event => {
        mouse(event);
        game._SailorButton([0, 2, 1][event.button] ?? 3, false);
    });
    listen(canvas, "pointercancel", () => {
        game._SailorFocus(false);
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
    const [adapter, game, manifest, scene, geometry, { programs, requiredLimits }] = await Promise.all([
        navigator.gpu.requestAdapter({ powerPreference: "high-performance" }),
        createSailor({ canvas, printErr: text => { diagnostic = text; console.error(text); } }),
        load("game.json").then(r => r.json()), load("scene.world").then(r => r.arrayBuffer()),
        load("geometry.bin").then(r => r.arrayBuffer()), load("shaders.json").then(r => r.json())
    ]);
    if (!adapter)
    {
        throw new Error("No WebGPU device is available. Check browser hardware acceleration.");
    }
    document.title = loading.querySelector("h1").textContent = manifest.name;
    progress.value = 1;
    message.textContent = "Preparing graphics…";
    const requiredFeatures = adapter.features.has("float32-filterable") ? ["float32-filterable"] : [];
    requiredLimits.maxBufferSize = Math.max(4, geometry.byteLength);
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
        const scale = Math.min(devicePixelRatio, 2,
            device.limits.maxTextureDimension2D / Math.max(1, canvas.clientWidth, canvas.clientHeight));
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
    const renderer = await createRenderer(device, canvas, manifest, geometry, programs, load);
    if (run.signal.aborted)
    {
        return;
    }
    progress.value = 3;
    message.textContent = "Starting world…";
    const pointer = game._malloc(scene.byteLength);
    if (!pointer)
    {
        throw new Error("Not enough memory to open the scene.");
    }
    game.HEAPU8.set(new Uint8Array(scene), pointer);
    const objects = game._SailorStart(pointer, scene.byteLength, canvas.width, canvas.height);
    game._free(pointer);
    if (objects !== manifest.objects)
    {
        throw new Error(diagnostic || "The scene does not match the build.");
    }
    bindInput(game);
    const audio = prepareAudio(manifest.audio);
    let previous, elapsed = 0;
    listen(document, "visibilitychange", () => { previous = undefined; });
    function frame(now) {
        if (run.signal.aborted)
        {
            return;
        }
        try
        {
            if (resize())
            {
                game._SailorResize(canvas.width, canvas.height);
            }
            if (previous !== undefined)
            {
                elapsed += Math.min(now - previous, 100);
            }
            previous = now;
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
            const [frameData, camera, models, sky, lights, count, shadowLight, ui] = new Uint32Array(heap, address, 8);
            const view = {
                frame: new Float32Array(heap, frameData, 58), camera: new Float32Array(heap, camera, 16),
                models: new Float32Array(heap, models, objects * 16), sky: sky && new Float32Array(heap, sky, 31),
                lights: new Float32Array(heap, lights, count * 24), shadowLight, ui: ui && new Uint32Array(heap, ui, 9),
                fogSun: fogSun && new Float32Array(heap, fogSun, 8)
            };
            renderer.draw(view);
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
