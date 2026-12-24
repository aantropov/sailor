import { setup } from "./Controls.mjs";
import createSailor from "./SailorWeb.mjs";
import { createCache } from "./Cache.mjs";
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

const cache = createCache();
let hashes = {};

async function load(file, signal) {
    const response = await cache.load(file, hashes, { signal });
    if (!response.ok)
    {
        throw new Error("Cannot load " + file + " (HTTP " + response.status + ").");
    }
    return response;
}

function bindInput(game, controls) {
    const desktop = fn => event => {
        if (!controls.touch || event.pointerType !== "touch")
        {
            fn(event);
        }
    };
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
    game.isMouseCaptured = () => capture && (controls.looking || document.pointerLockElement === canvas ||
        pointer !== undefined && canvas.hasPointerCapture(pointer));
    game.captureMouse = async value => {
        capture = value;
        if (capture && !controls.looking)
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
    listen(canvas, "pointermove", desktop(mouse));
    listen(canvas, "pointerdown", desktop(event => {
        canvas.focus();
        pointer = event.pointerId;
        canvas.setPointerCapture(pointer);
        mouse(event);
        game._SailorButton([0, 2, 1][event.button] ?? 3, true);
    }));
    listen(canvas, "pointerup", desktop(event => {
        mouse(event);
        game._SailorButton([0, 2, 1][event.button] ?? 3, false);
        pointer = undefined;
    }));
    listen(canvas, "pointercancel", desktop(() => {
        reset();
        if (document.hasFocus())
        {
            game._SailorFocus(true);
        }
    }));
    listen(canvas, "contextmenu", event => event.preventDefault());
    listen(canvas, "wheel", event => { event.preventDefault(); mouse(event); }, { passive: false });
}

// Keep the borrowed upload buffers out of the animation loop's closure.
function initRenderer(game, programs, clouds) {
    const data = new TextEncoder().encode(JSON.stringify(programs));
    return withBytes(game, data, (pointer, length) =>
        withBytes(game, clouds, (volume, size) =>
            game._SailorInitRenderer(pointer, length, volume, size)));
}

async function start() {
    if (!navigator.gpu)
    {
        throw new Error("WebGPU is unavailable. Open this game in a WebGPU browser on localhost or HTTPS.");
    }
    const params = new URLSearchParams(location.search);
    const mobile = navigator.maxTouchPoints > 0 && matchMedia("(pointer: coarse)").matches;
    const low = params.get("quality") === "low" || mobile;
    let diagnostic;
    // Fetch a fresh index on every launch, in parallel with the WASM runtime.
    const index = load("hashes.json").then(r => r.json()).then(value => { hashes = value; });
    const [adapter, game] = await Promise.all([
        navigator.gpu.requestAdapter({ powerPreference: "high-performance" }),
        createSailor({ canvas, printErr: text => { diagnostic = text; console.error(text); } }),
        index
    ]);
    const [content, scene, catalog, { programs, requiredLimits }] = await Promise.all([
        load("files.json").then(r => r.json()), load("scene.world").then(r => r.arrayBuffer()),
        load("assets.yaml").then(r => r.arrayBuffer()),
        load("shaders.json").then(r => r.json())
    ]);
    if (!adapter)
    {
        throw new Error("No WebGPU device is available. Check browser hardware acceleration.");
    }
    progress.value = 1;
    message.textContent = "Preparing graphics…";
    const features = ["float32-filterable"];
    // Apple WebKit can reuse one Metal argument slot across draws in a packet (WebKit #321876).
    // Leave mesh selection and direct draws to the existing RHI fallback on that backend.
    if (navigator.vendor !== "Apple Computer, Inc.")
    {
        features.push("indirect-first-instance");
    }
    const requiredFeatures = features.filter(name => adapter.features.has(name));
    requiredLimits.maxBufferSize = adapter.limits.maxBufferSize;
    for (const [limit, value] of Object.entries(requiredLimits))
    {
        if (value > adapter.limits[limit])
        {
            throw new Error("This game requires " + limit + " = " + value + ". The GPU supports " + adapter.limits[limit] + ".");
        }
    }
    const device = await adapter.requestDevice({ requiredFeatures, requiredLimits });
    run.signal.addEventListener("abort", () => device.destroy(), { once: true });
    device.lost.then(info => {
        if (run.signal.aborted)
        {
            return;
        }
        stop(new Error("WebGPU device lost (" + info.reason + "). " + info.message));
        const retry = document.createElement("button");
        retry.textContent = "Restart in Low quality";
        retry.style.cssText = "padding:14px 20px;border:0;border-radius:22px;background:#95ede5;font:600 16px system-ui";
        retry.onclick = () => {
            params.set("quality", "low");
            location.search = params.toString();
        };
        message.after(retry);
    });
    listen(device, "uncapturederror", event => stop(event.error));
    const resize = () => {
        const maxDimension = device.limits.maxTextureDimension2D / Math.max(1, game._SailorDisplayScale());
        const scale = Math.min(devicePixelRatio, 2,
            (low ? (mobile ? 1440 : 1280) : Infinity) / Math.max(1, canvas.clientWidth, canvas.clientHeight),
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
    const files = prepareAssets(game, load, stop, Math.min(device.limits.maxTextureDimension2D, mobile ? 1024 : Infinity));
    const clouds = programs.sky ? await (await load("Clouds.bin")).arrayBuffer() : new ArrayBuffer(0);
    if (run.signal.aborted)
    {
        return;
    }
    progress.value = 3;
    message.textContent = "Starting world…";
    const objects = await startGame(game, scene, catalog, content,
        file => load(file).then(response => response.arrayBuffer()), canvas.width, canvas.height);
    if (objects < 0)
    {
        throw new Error(diagnostic || "The scene does not match the build.");
    }
    document.title = loading.querySelector("h1").textContent = game.worldName;
    run.signal.addEventListener("abort", () => game._SailorCloseAudio(), { once: true });
    if (!initRenderer(game, programs, clouds))
    {
        throw new Error(diagnostic || "Could not initialize WebGPU.");
    }
    await files.ready();
    const controls = setup({ canvas, game, listen, signal: run.signal, mobile, low });
    bindInput(game, controls);
    const cap = game._SailorFpsCap();
    const fpsCap = mobile ? Math.min(cap || 30, 30) : cap;
    let stats, frames = 0, startTime = 0;
    if (params.get("stats") === "1")
    {
        stats = document.createElement("output");
        stats.style.cssText = "position:fixed;top:max(6px,env(safe-area-inset-top));right:6px;background:#071320da;color:#aef8e7;padding:6px;font:12px monospace;pointer-events:none;max-width:90%";
        if (mobile)
        {
            stats.style.top = "max(90px, env(safe-area-inset-top))";
        }
        document.body.append(stats);
        run.signal.addEventListener("abort", () => stats.remove(), { once: true });
    }
    const interval = fpsCap > 0 ? 1000 / fpsCap : 0;
    let previous, elapsed = 0, nextFrame = 0;
    if (document.hidden)
    {
        game._SailorSetAudioSuspended(true);
    }
    listen(document, "visibilitychange", () => {
        game._SailorSetAudioSuspended(document.hidden);
        previous = undefined;
        frames = startTime = 0;
        nextFrame = 0;
    });
    function frame(now) {
        if (run.signal.aborted)
        {
            return;
        }
        try
        {
            if (document.hidden || !game._SailorCanRender())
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
            if (loading.hidden)
            {
                controls.flush?.();
            }
            const rendered = game._SailorTick(Math.round(elapsed), canvas.clientWidth, canvas.clientHeight, warming);
            if (!game._SailorRunning())
            {
                return stop();
            }
            if (!rendered)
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
            if (stats && loading.hidden)
            {
                if (startTime)
                {
                    frames++;
                }
                else
                {
                    startTime = now;
                }
                if (now - startTime >= 1000)
                {
                    const info = adapter.info ?? {};
                    const gpu = [info.vendor, info.architecture, info.device, info.description].filter(Boolean).join(" ") || "GPU undisclosed";
                    const fps = (frames * 1000 / (now - startTime)).toFixed(1);
                    stats.textContent = gpu + (info.isFallbackAdapter ? " (fallback)" : "") +
                        " · " + canvas.width + "×" + canvas.height + " × " + game._SailorDisplayScale().toFixed(2) + " · " + fps + " FPS";
                    frames = 0;
                    startTime = now;
                }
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
