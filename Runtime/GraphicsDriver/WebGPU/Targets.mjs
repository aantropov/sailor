// The color attachment order is shared with RenderSceneNode and Motions.glsl.
// The raster depth is reverse-Z. The nearest covered sample wins the resolve.
export async function createTargets(device, scene, module, depthFormat, hdr) {
    const samples = scene.graphics.msaaSamples > 1 ? 4 : 1;
    const reflections = !!scene.surface;
    const motion = !!scene.motion;
    const formats = [hdr];
    if (motion || reflections)
    {
        formats.push(hdr);
    }
    if (reflections)
    {
        formats.push("rgba8unorm", hdr);
    }
    const multi = samples > 1;
    const copyDepth = multi || motion;
    const shader = copyDepth && module("Resolve reverse Z", `
        @group(0) @binding(0) var source: texture_depth_${multi ? "multisampled_" : ""}2d;
        @vertex fn vertex(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
            return vec4f(vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0, 0.0, 1.0);
        }
        struct Depth { @location(0) value: f32, ${multi ? "@builtin(frag_depth) z: f32," : ""} }
        @fragment fn fragment(@builtin(position) p: vec4f) -> Depth {
            var d = textureLoad(source, vec2i(p.xy), 0);
            ${multi ? "for (var i = 1; i < 4; i++) { d = max(d, textureLoad(source, vec2i(p.xy), i)); }" : ""}
            return Depth(d${multi ? ", d" : ""});
        }`);
    const resolve = copyDepth && await device.createRenderPipelineAsync({
        label: "Resolve reverse Z", layout: "auto", vertex: { module: shader, entryPoint: "vertex" },
        fragment: { module: shader, entryPoint: "fragment", targets: [{ format: depthFormat }] },
        depthStencil: multi ? { format: "depth32float", depthWriteEnabled: true, depthCompare: "always" } : undefined
    });
    let colors, resolved, depth, resolvedDepth, depthData, resolveGroup;
    return {
        samples, formats,
        outputs(material, blend) {
            const result = [{ format: hdr, blend }];
            if (motion || reflections)
            {
                result.push({ format: hdr, writeMask: material.motion ? GPUColorWrite.ALL : 0,
                    blend: material.motion && material.queue === "Transparent" ? blend : undefined });
            }
            if (reflections)
            {
                const writeMask = material.surface ? GPUColorWrite.ALL : 0;
                result.push({ format: formats[2], writeMask }, { format: hdr, writeMask });
            }
            return result;
        },
        resize(target, main, singleDepth) {
            resolved = [main, ...formats.slice(1).map((format, i) =>
                target(["Motion vectors", "Reflection surface", "Reflection fallback"][i], format).createView())];
            colors = multi ? formats.map((format, i) => target("MSAA color " + i, format, 1,
                GPUTextureUsage.RENDER_ATTACHMENT, 1, samples).createView()) : resolved;
            resolvedDepth = singleDepth.createView();
            depth = multi ? target("MSAA depth", "depth32float", 1,
                GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING, 1, samples).createView() : resolvedDepth;
            if (copyDepth)
            {
                depthData = target("Sampled reverse Z", depthFormat).createView();
                resolveGroup = device.createBindGroup({ layout: resolve.getBindGroupLayout(0),
                    entries: [{ binding: 0, resource: depth }] });
            }
            return { motion: resolved[1], surface: resolved[2], fallback: resolved[3], raw: depthData, depth };
        },
        pass(encoder, name, loadColor, loadDepth) {
            return encoder.beginRenderPass({ label: name, colorAttachments: colors.map((view, i) => ({
                view, resolveTarget: multi ? resolved[i] : undefined, clearValue: [0,0,0,0],
                loadOp: loadColor ? "load" : "clear", storeOp: "store"
            })), depthStencilAttachment: { view: depth, depthLoadOp: loadDepth ? "load" : "clear",
                depthClearValue: 0, depthStoreOp: "store" } });
        },
        background() { return colors[0]; },
        resolve(encoder) {
            if (!copyDepth)
            {
                return;
            }
            const pass = encoder.beginRenderPass({ label: "Resolve reverse Z",
                colorAttachments: [{ view: depthData, loadOp: "clear", storeOp: "store" }],
                depthStencilAttachment: multi ? { view: resolvedDepth, depthLoadOp: "clear", depthClearValue: 0,
                    depthStoreOp: "store" } : undefined });
            pass.setPipeline(resolve);
            pass.setBindGroup(0, resolveGroup);
            pass.draw(3);
            pass.end();
        }
    };
}
