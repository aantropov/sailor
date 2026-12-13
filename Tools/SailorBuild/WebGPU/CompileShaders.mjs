// Host-only shader cook. The browser receives WGSL and binding metadata, never the compiler.
import { execFileSync } from "node:child_process";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

function glsl(glslc, source, stage, options) {
    return execFileSync(glslc, ["-w", "-fshader-stage=" + stage, ...options, "-o", "-", "-"], {
        input: source, stdio: ["pipe", "pipe", "pipe"], maxBuffer: 32 * 1024 * 1024
    });
}

// WebGPU stage IO consists of scalar/vector locations. Split Sailor interface
// blocks (including tangent matrices) while preserving the GLSL function body.
function flattenInterfaces(source, stage, coverage) {
    if (stage === "comp")
    {
        return source;
    }
    const before = [], after = [];
    const block = /layout\s*\(\s*location\s*=\s*(\d+)\s*\)\s+(in|out)\s+(\w+)\s*\{([^}]+)\}\s*(\w+)\s*;/g;
    source = source.replace(block, (_, start, mode, name, body, variable) => {
        let location = Number(start);
        const lines = ["struct " + name + " {" + body.replace(/\b(flat|smooth)\s+/g, "") + "};", name + " " + variable + ";"];
        for (const field of body.split(";").map(text => text.trim()).filter(Boolean))
        {
            const match = /^(flat\s+|smooth\s+)?(\w+)\s+(\w+)$/.exec(field);
            if (!match)
            {
                throw new Error("Unsupported stage interface member " + field);
            }
            const [, interpolation = "", type, key] = match;
            const columns = /^mat[234]$/.test(type) ? Number(type.at(-1)) : 1;
            for (let i = 0; i < columns; ++i)
            {
                const fieldName = "sailorVarying" + location;
                const element = columns === 1 ? type : "vec" + columns;
                lines.push("layout(location=" + location++ + ") " + interpolation + mode + " " + element + " " + fieldName + ";");
                const member = variable + "." + key + (columns > 1 ? "[" + i + "]" : "");
                if (mode === "in")
                {
                    before.push(member + " = " + fieldName + ";");
                }
                else
                {
                    after.push(fieldName + " = " + member + ";");
                }
            }
        }
        return lines.join("\n");
    });
    if (coverage)
    {
        // Retain the material's actual discard logic. Privatizing its color
        // outputs lets glslc eliminate everything unrelated to coverage.
        source = source.replace(/\blayout\s*\(\s*location\s*=\s*\d+\s*\)\s*out\s+/g, "");
        source += "\nlayout(location=0) out float sailorDepth;\n";
        after.push("sailorDepth = gl_FragCoord.z;");
    }
    // Naga converts Vulkan viewport coordinates. Sailor already uses an upright projection.
    if (stage === "vert")
    {
        // The only point size supported by WebGPU is one device pixel.
        source = source.replace(/\bgl_PointSize\s*=\s*1(?:\.0*)?f?\s*;/g, "");
        after.push("gl_Position.y = -gl_Position.y;");
    }
    return source.replace(/\bvoid\s+main\s*\(\s*(?:void\s*)?\)/, "void sailorMain()") +
        "\nvoid main() {\n" + before.join("\n") + "\nsailorMain();\n" + after.join("\n") + "\n}\n";
}

function lowerMaterialTextures(source, bind) {
    const aliases = new Map([["inBaseColorSampler", "baseColorSampler"]]);
    const compact = s => s.replace(/\b(?:nonuniformEXT|ResolveTextureSamplerIndex)\b|[()\s]/g, "");
    const field = s => /^\w+(?:\.instance\[[^\]]+\])?\.(\w+)$/.exec(s)?.[1] ?? aliases.get(s);
    for (const [, name, value] of source.matchAll(/\buint\s+(\w+)\s*=\s*([^;]+);/g))
    {
        const index = compact(value);
        const choice = /^(\w+)\?([^?:]+):([^?:]+)$/.exec(index);
        const selected = choice ? { test: choice[1], yes: field(choice[2]), no: field(choice[3]) } : field(index);
        if (selected)
        {
            aliases.set(name, selected);
        }
    }
    // WGSL cannot select between opaque sampler handles. Select the sample
    // results instead, preserving coordinates and explicit texture gradients.
    const access = /\b(texture\w*|texelFetch\w*)\s*\(\s*textureSamplers\s*\[((?:[^\[\]]|\[[^\]]*\])+)\]/g;
    let output = "", start = 0, match;
    while ((match = access.exec(source)))
    {
        const [, fn, expression] = match;
        const selected = field(compact(expression));
        output += source.slice(start, match.index);
        start = access.lastIndex;
        if (typeof selected === "string")
        {
            output += fn + "(" + bind(selected);
        }
        else if (typeof selected?.yes === "string" && typeof selected.no === "string")
        {
            let depth = 1;
            while (depth && access.lastIndex < source.length)
            {
                const c = source[access.lastIndex++];
                if (c === "(")
                {
                    depth++;
                }
                if (c === ")")
                {
                    depth--;
                }
            }
            if (depth)
            {
                throw new Error("Unclosed " + fn + " call.");
            }
            const args = source.slice(start, access.lastIndex);
            const sample = name => fn + "(" + bind(name) + args;
            output += "(" + selected.test + " ? " + sample(selected.yes) + " : " + sample(selected.no) + ")";
            start = access.lastIndex;
        }
        else
        {
            throw new Error("Dynamic texture selection needs a material sampler field. Found " + expression);
        }
    }
    return output + source.slice(start);
}

// The portable binding model has no unbounded descriptor arrays. A draw group
// uses one material. Map its named sampler fields to stable slots in group 3.
function lowerBindings(source, slots) {
    let declarations = "#extension GL_EXT_samplerless_texture_functions : enable\n" +
        "layout(set=0,binding=31) uniform sampler sailorLinear;\n" +
        "layout(set=0,binding=29) uniform sampler sailorRepeat;\n";
    source = source.replace(/\bsampler2DMS\b/g, "texture2DMS")
        .replace(/set\s*=\s*5\s*,\s*binding\s*=\s*0(?=\s*\)\s*readonly\s+buffer\s+BoneMatricesSSBO)/g,
            "set=2,binding=28");
    source = source.replace(/layout\s*\(\s*(?:std430\s*,\s*)?push_constant\s*\)/g, "layout(set=0, binding=30, std140)");
    // WGSL storage buffers are read-only or read-write. Storage cubemaps are
    // six-layer 2D views, with the destination mip bound for each dispatch.
    source = source.replace(/\bwriteonly\s+buffer\b/g, "buffer");
    for (const [, name] of source.matchAll(/\bimageCube\s+(\w+)/g))
    {
        source = source.replace(new RegExp("\\b" + name + "\\s*\\[[^\\]]+\\]", "g"), name)
            .replace(new RegExp("imageSize\\(\\s*" + name + "\\s*\\)", "g"), "imageSize(" + name + ").xy")
            .replace(/\blocal_size_x\s*=\s*32\s*,\s*local_size_y\s*=\s*32/g, "local_size_x=16,local_size_y=16");
    }
    source = source.replace(/\bimageCube\b/g, "image2DArray");
    const used = new Set();
    source = source.replace(/layout\s*\([^)]*\)\s+uniform\s+sampler2D\s+textureSamplers\s*\[\s*\]\s*;/g, "");
    source = lowerMaterialTextures(source, field => {
        if (!slots.has(field))
        {
            slots.set(field, slots.size + 1);
        }
        used.add(field);
        return "sailor_" + field;
    });
    for (const field of used)
    {
        declarations += "layout(set=3,binding=" + slots.get(field) + ") uniform sampler2D sailor_" + field + ";\n";
        declarations += "layout(set=3,binding=" + (32 + slots.get(field)) + ") uniform sampler sailorSampler_" + field + ";\n";
    }
    // All light projections use a common tile atlas in WebGPU.
    source = source.replace(/\bshadowMaps\s*\[[^\]]*\]/g, "shadowMaps").replace(/\bnonuniformEXT\b/g, "");
    source = source.replace(/^(?:#[^\n]*\n|\s)+/, prefix => prefix + declarations);
    const textures = new Map();
    source = source.replace(/\b(sampler(?:2D|3D|Cube|CubeArray))\s+(\w+)/g, (_, type, name) => {
        textures.set(name, type);
        return type.replace("sampler", "texture") + " " + name;
    });
    // Size, level queries and texelFetch lower to samplerless WGSL operations.
    // A sampler here would produce an unused layout entry in SPIR-V reflection.
    return source.replace(/\b(texture(?!Size|QueryLevels|Samples)\w*\s*\(\s*)(\w+)(\s*[,)])/g, (original, prefix, name, suffix) => {
        if (!textures.has(name))
        {
            return original;
        }
        const sampler = name.startsWith("sailor_") ? "sailorSampler_" + name.slice(7) :
            /^(cloudsNoise|cloudsMap|g_noise|g_dither|noiseSampler)/.test(name) ? "sailorRepeat" : "sailorLinear";
        return prefix + textures.get(name) + "(" + name + ", " + sampler + ")" + suffix;
    });
}

function lowerMath(source) {
    if (!/\bis(nan|inf)\s*\(/.test(source))
    {
        return source;
    }
    let functions = "";
    for (const [name, operator] of [["isnan", ">"], ["isinf", "=="]])
    {
        const fn = "sailor_" + name;
        functions += "bool " + fn + "(float x){return (floatBitsToUint(x)&0x7fffffffu)" + operator + "0x7f800000u;}\n";
        for (let width = 2; width <= 4; ++width)
        {
            const components = Array.from("xyzw".slice(0, width), axis => fn + "(v." + axis + ")");
            functions += "bvec" + width + " " + fn + "(vec" + width + " v){return bvec" + width + "(" + components + ");}\n";
        }
    }
    return source.replace(/\bis(nan|inf)\s*\(/g, "sailor_is$1(").replace(/^(?:#[^\n]*\n|\s)+/, prefix => prefix + functions);
}

// Keep OpName and OpMemberName for material reflection. Naga's SPIR-V reader
// rejects line records between type declarations, so remove only source/debug records.
function reflect(binary, stage, { name, varyings }) {
    const words = new Uint32Array(binary.buffer, binary.byteOffset, binary.byteLength / 4);
    const depthInput = stage === "frag" && (name === "LinearizeDepth.shader" || name === "AtmosphericFog.shader");
    const locations = new Map(), interstage = new Set();
    const types = new Map(), names = new Map(), decorations = new Map(), fields = new Map();
    const resources = [];
    const decode = data => Buffer.from(data.buffer, data.byteOffset, data.byteLength).toString().split("\0")[0];
    const member = (type, index) => {
        if (!fields.has(type))
        {
            fields.set(type, []);
        }
        return fields.get(type)[index] ??= {};
    };
    let end = 5;
    for (let offset = 5; offset < words.length;)
    {
        const length = words[offset] >>> 16, op = words[offset] & 0xffff;
        if (!length || offset + length > words.length)
        {
            throw new Error("Truncated SPIR-V instruction.");
        }
        const args = words.subarray(offset + 1, offset + length);
        // These passes read the depth attachment as their only 2D image.
        // Mark OpTypeImage Depth=1 for Naga, leaving cubemaps unchanged.
        if (op === 25 && depthInput && args[2] === 1)
        {
            args[3] = 1;
        }
        if (op === 5)
        {
            names.set(args[0], decode(args.subarray(1)));
        }
        if (op === 6)
        {
            member(args[0], args[1]).name = decode(args.subarray(2));
        }
        if (op >= 21 && op <= 32)
        {
            types.set(args[0], { op, args: args.slice(1) });
        }
        if (op === 59 && [0, 2, 12].includes(args[2]))
        {
            resources.push([args[0], args[1]]);
        }
        if (op === 59 && (stage === "vert" && args[2] === 3 || stage === "frag" && args[2] === 1))
        {
            interstage.add(args[1]);
        }
        if (op === 71)
        {
            if (args[1] === 30)
            {
                locations.set(args[0], end + 3);
            }
            if (!decorations.has(args[0]))
            {
                decorations.set(args[0], {});
            }
            decorations.get(args[0])[args[1]] = args[2];
        }
        if (op === 72 && args[2] === 35)
        {
            member(args[0], args[1]).offset = args[3];
        }
        if (![2, 3, 4, 7, 8, 317, 330].includes(op))
        {
            words.copyWithin(end, offset, offset + length);
            end += length;
        }
        offset += length;
    }
    // Compact only when an interstage location exceeds the default 16 slots.
    // Leave vertex attributes and fragment attachments at their declared slots.
    const io = [...interstage].filter(id => locations.has(id)).map(id => locations.get(id));
    if (stage === "vert" && io.some(at => words[at] >= 16))
    {
        io.sort((a, b) => words[a] - words[b]).forEach((at, i) => varyings.set(words[at], i));
    }
    for (const at of io)
    {
        words[at] = varyings.get(words[at]) ?? words[at];
    }
    const bindings = [];
    let textures = 0, samplers = 0;
    for (const [pointer, id] of resources)
    {
        const attributes = decorations.get(id);
        if (attributes?.[33] == null)
        {
            continue;
        }
        const group = attributes[34] ?? 0, slot = attributes[33], name = names.get(id);
        if (group >= 4)
        {
            throw new Error("Descriptor " + name + " exceeds the four WebGPU bind groups.");
        }
        const binding = { group, slot, name };
        let type = types.get(pointer).args[1];
        const block = types.get(type);
        // OpTypeImage with Sampled=1 excludes storage images. Separate samplers
        // (OpTypeSampler) have their own limit, even for one combined GLSL sampler.
        if (block.op === 25 && block.args[5] === 1)
        {
            ++textures;
        }
        if (block.op === 26)
        {
            ++samplers;
        }
        if (block.op === 30 && (group === 3 || group > 0 && slot === 0 || group === 0 && slot === 30))
        {
            binding.uniform = types.get(pointer).args[0] === 2 && Object.hasOwn(decorations.get(type) ?? {}, 2);
            const array = types.get(block.args[0]);
            if (array.op === 29)
            {
                binding.stride = decorations.get(block.args[0])[6];
                type = array.args[0];
            }
            if (fields.has(type) && (binding.uniform || group === 3))
            {
                binding.fields = fields.get(type).map((field, i) => {
                    const value = types.get(types.get(type).args[i]);
                    const scalar = value.op === 23 ? types.get(value.args[0]) : value;
                    return { ...field, integer: scalar.op === 21, width: value.op === 23 ? value.args[1] : 1 };
                });
            }
        }
        bindings.push(binding);
    }
    return { words: words.subarray(0, end), bindings, textures, samplers };
}

function compile(glslc, naga, source, stage, layout, limits, coverage = false) {
    const { slots } = layout;
    const preprocessed = glsl(glslc, source, stage, ["-E"]).toString();
    const lowered = lowerMath(lowerBindings(flattenInterfaces(preprocessed, stage, coverage), slots));
    const translate = optimization => {
        const { words, ...reflection } = reflect(glsl(glslc, lowered, stage, ["-g", optimization]), stage, layout);
        return { wgsl: naga.translate({ from: "spirv", to: "wgsl", source: words }), ...reflection };
    };
    let result;
    try
    {
        result = translate("-O");
    }
    catch (error)
    {
        // The SPIR-V optimizer can introduce function-local pointers to
        // runtime-sized arrays in compute kernels, which WGSL forbids.
        if (stage !== "comp" || error.kind !== "validation")
        {
            throw error;
        }
        result = translate("-O0");
    }
    // The material index is constant for a whole WebGPU draw. WGSL cannot
    // infer this from a flat varying when a texture is sampled conditionally.
    const diagnostic = stage === "frag" && slots.size ? "diagnostic(off, derivative_uniformity);\n" : "";
    // Safari 26 parses long integer parts before the f suffix. Use exponents
    // for large decimals and an exact hexadecimal literal for FLT_MAX.
    const code = diagnostic + result.wgsl.replace(/(?<![\w.])(\d{19,})f\b/g, (_, digits) =>
        digits === "340282350000000000000000000000000000000" ? "0x1.fffffep+127f" : Number(digits).toExponential() + "f");
    const module = naga.parseWgsl(code);
    try
    {
        naga.validate(module).free();
    }
    finally
    {
        module.free();
    }
    limits.maxSampledTexturesPerShaderStage = Math.max(limits.maxSampledTexturesPerShaderStage, result.textures);
    limits.maxSamplersPerShaderStage = Math.max(limits.maxSamplersPerShaderStage, result.samplers);
    return { code, bindings: result.bindings };
}

export async function compileShaders(tools, jobs, report = console.log) {
    const glslc = join(tools, "shaderc", process.platform === "win32" ? "glslc.exe" : "glslc");
    const naga = await import(pathToFileURL(join(tools, "naga-wasm", "dist", "node.js")));
    const programs = {};
    const requiredLimits = { maxSampledTexturesPerShaderStage: 0, maxSamplersPerShaderStage: 0 };
    for (const [id, job] of Object.entries(jobs))
    {
        const layout = { name: job.name, slots: new Map(), varyings: new Map() };
        const program = { name: job.name };
        for (const stage of ["vert", "frag", "comp"])
        {
            const source = job.stages[stage];
            if (!source)
            {
                continue;
            }
            try
            {
                program[stage] = compile(glslc, naga, source, stage, layout, requiredLimits);
                if (stage === "frag" && job.depth)
                {
                    program.depth = compile(glslc, naga, source, stage, layout, requiredLimits, true);
                }
            }
            catch (error)
            {
                throw new Error(job.name + " (" + stage + ") failed to compile for WebGPU.\n" +
                    (error.stderr?.toString().trim() || error.formatted || error.message));
            }
        }
        programs[id] = program;
        report("WGSL " + job.name + "  " + Object.keys(job.stages).join(" + "));
    }
    return { programs, requiredLimits };
}
