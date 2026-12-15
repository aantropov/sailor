import { copyFileSync, existsSync, readFileSync, realpathSync } from "node:fs";
import { createHash } from "node:crypto";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

const [build, project, engine, output, settings] = process.argv.slice(2);
const { default: createBuilder } = await import(pathToFileURL(join(build, "SailorAssetBuilder.mjs")));
const builder = await createBuilder();
const fs = builder.FS;
fs.mkdirTree("/Content");
fs.mkdirTree("/Cache");
for (const [path, directory] of [["/Project", project], ["/Engine", engine], ["/Output", output]])
{
    fs.mkdirTree(path);
    if (path !== "/Engine" || realpathSync(engine) !== realpathSync(project))
    {
        fs.mount(builder.NODEFS, { root: realpathSync(directory) }, path);
    }
}
if (existsSync(settings))
{
    fs.writeFile("/settings.yaml", readFileSync(settings));
}
builder.hash = (ptr, length, result) => {
    const bytes = builder.HEAPU8.subarray(ptr, ptr + length);
    const hash = createHash("sha256").update(bytes).digest("hex").slice(0, 32);
    builder.HEAPU8.set(Buffer.from(hash), result);
};
if (!builder._SailorPrepareAssets())
{
    throw new Error("The engine could not prepare the game assets.");
}
if (JSON.parse(readFileSync(join(output, "shader-sources.json"))).sky)
{
    copyFileSync(join(build, "Clouds.bin"), join(output, "Clouds.bin"));
}
