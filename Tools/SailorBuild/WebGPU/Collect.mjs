import { readFileSync, realpathSync, writeFileSync } from "node:fs";
import { posix, isAbsolute, join, relative, resolve, sep } from "node:path";
import { pathToFileURL } from "node:url";

const output = process.argv[2];
const read = name => readFileSync(join(output, name));
const { mounts, worlds, content } = JSON.parse(read("inputs.json"));
const { default: createSailor } = await import(pathToFileURL(join(output, "SailorWeb.mjs")));
const game = await createSailor();
if (!game._SailorCollectAssets)
{
    throw new Error("Rebuild the WebAssembly runtime for asset collection.");
}

const fs = game.FS;
fs.mkdirTree("/Content");
fs.mkdirTree("/Cache");
game.mountPrefab = path => {
    const name = posix.relative("/Content", path);
    if (!Object.hasOwn(mounts, name))
    {
        throw new Error("Unknown prefab " + name);
    }
    fs.mkdirTree(posix.dirname(path));
    fs.writeFile(path, readFileSync(mounts[name]));
};
fs.writeFile("/scene.world", read("scene.world"));
fs.writeFile("/prefabs.yaml", read("prefabs.yaml"));
game.readSource = key => {
    let source = Object.hasOwn(worlds, key) ? worlds[key] : null;
    if (!source)
    {
        source = realpathSync(resolve(content, key));
        const path = relative(content, source);
        if (!path || isAbsolute(path) || path === ".." || path.startsWith(".." + sep))
        {
            throw new Error("Invalid resource path " + key);
        }
    }
    fs.writeFile("/source", readFileSync(source));
};
if (!game._SailorCollectAssets())
{
    throw new Error("The engine could not collect the scene dependencies.");
}
writeFileSync(join(output, "requests.yaml"), fs.readFile("/requests.yaml"));
