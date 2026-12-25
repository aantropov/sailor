"""Install the pinned LunarG toolchain into an isolated GitHub Actions runner."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys

VERSION = "1.4.370.0"
# LunarG sdk/files.json, SDK installers (not the smaller runtime packages).
PACKAGES = {
    "win32": ("windows", f"vulkansdk-windows-X64-{VERSION}.exe",
              "05b984f7279c82b5e4cee9db326ade1f759230fa07a37f5f1f486f158f3a4102"),
    "darwin": ("mac", f"vulkansdk-macos-{VERSION}.zip",
               "9129b49478ec1712354b67b48bc862875cde6616eb8477a994c41b3d8aac8348"),
    "linux": ("linux", f"vulkansdk-linux-x86_64-{VERSION}.tar.xz",
              "bb620dd5874ca198e07aebaff9a5824af6dc15074927dc93c43dc525bf42fdc4"),
}


def main():
    platform, filename, expected = PACKAGES[sys.platform]
    temp = Path(os.environ["RUNNER_TEMP"])
    archive = temp / filename
    url = f"https://sdk.lunarg.com/sdk/download/{VERSION}/{platform}/{filename}?Human=true"
    print(f"Installing Vulkan SDK {VERSION} from {url}", flush=True)
    subprocess.run(["curl", "-fsSL", "--retry", "3", "-o", archive, url], check=True)
    digest = hashlib.sha256()
    with archive.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    if digest.hexdigest() != expected:
        raise SystemExit(f"SHA256 mismatch for {filename}: {digest.hexdigest()}")

    root = temp / "VulkanSDK"
    if platform == "linux":
        subprocess.run(["tar", "-xf", archive, "-C", temp], check=True)
        sdk = temp / VERSION / "x86_64"
    else:
        installer = archive
        components = []
        sdk = root
        if platform == "mac":
            subprocess.run(["unzip", "-q", archive, "-d", temp], check=True)
            name = f"vulkansdk-macOS-{VERSION}"
            installer = temp / f"{name}.app/Contents/MacOS" / name
            components = ["com.lunarg.vulkan.core", "com.lunarg.vulkan.moltenvk"]
            sdk = root / "macOS"
        subprocess.run([installer, "--root", root, "--accept-licenses", "--default-answer",
                        "--confirm-command", "install", *components], check=True)
    tools = sdk / ("Bin" if platform == "windows" else "bin")
    for tool in ("glslc", "glslangValidator", "spirv-val"):
        subprocess.run([tools / tool, "--version"], check=True)
    revision = subprocess.check_output(["git", "-C", "External/vcpkg", "rev-parse", "HEAD"], text=True).strip()
    for key, value in (("GITHUB_ENV", f"VULKAN_SDK={sdk}"), ("GITHUB_PATH", tools),
                       ("GITHUB_OUTPUT", f"vcpkg={revision}")):
        with open(os.environ[key], "a", encoding="utf-8") as output:
            print(value, file=output)


if __name__ == "__main__":
    main()
