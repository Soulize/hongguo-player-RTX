"""Build the official FidelityFX Optical Flow backend used by the video bridge."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess

from prepare_framegen_deps import DEPS, FFX, XESS, fetch, prepare


def build_optical_flow(env: dict[str, str], compiler: Path) -> Path:
    prepare()
    work = DEPS / "fidelityfx-opticalflow-build"
    work.mkdir(parents=True, exist_ok=True)
    library = work / "hongguo-amdof.lib"
    generator = work / "Generate-FidelityFXOpticalFlowShaders.ps1"
    if not generator.is_file():
        shutil.copy2(Path(__file__).with_name("Generate-FidelityFXOpticalFlowShaders.ps1"), generator)
    dxc = shutil.which("dxc.exe", path=env.get("PATH", env.get("Path")))
    if not dxc:
        candidates = sorted(Path(r"C:\Program Files (x86)\Windows Kits\10\bin").glob("*/x64/dxc.exe"))
        if not candidates:
            raise RuntimeError("Windows SDK DXC is required for FidelityFX Optical Flow")
        dxc = str(candidates[-1])
    root = FFX / "Kits/FidelityFX"
    # The standalone optical-flow API uses the legacy DX12 interface, not the
    # optional SDK loader/provider registry.
    sources = [root / "api/internal" / name for name in ("ffx_assert.cpp", "ffx_message.cpp", "ffx_object_management.cpp")]
    sources += [root / "backend/dx12" / name for name in ("ffx_dx12.cpp", "ffx_backends_dx12.cpp")]
    sources += [root / "framegeneration/fsr3/internal" / name for name in
                ("ffx_opticalflow.cpp", "ffx_opticalflow_shaderblobs.cpp")]
    inputs = sources + list(root.rglob("*.h")) + list(root.rglob("*.hlsl")) + [Path(__file__), generator]
    if library.is_file() and library.stat().st_mtime_ns >= max(p.stat().st_mtime_ns for p in inputs):
        return library
    # Disable the SDK's optional PIX/AGS tracing in a private build copy.
    # Optical-flow kernels and their search/filter parameters stay untouched.
    private = work / "source"
    shutil.copytree(FFX, private, dirs_exist_ok=True)
    backend = private / "Kits/FidelityFX/backend/dx12/ffx_dx12.cpp"
    backend.write_text(backend.read_text(encoding="utf-8").replace(
        "#define ENABLE_PIX_CAPTURES 1", "// Optional PIX tracing disabled.").replace(
        "#define ENABLE_AGS 1", "// Optional AGS tracing disabled."), encoding="utf-8")
    sources = [private / p.relative_to(FFX) for p in sources]
    root = private / "Kits/FidelityFX"
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(generator),
                    "-SdkDirectory", str(FFX), "-OutputDirectory", str(work / "shaders"),
                    "-DxcPath", dxc], env=env, check=True, cwd=work)
    includes = [work / "shaders", root / "api/include", root / "api/internal",
                root / "backend/dx12", root / "framegeneration/fsr3/include"]
    command = [str(compiler), "/nologo", "/c", "/std:c++20", "/O2", "/MT", "/EHsc", "/utf-8",
               "/DNDEBUG", "/DWIN32_LEAN_AND_MEAN", "/DNOMINMAX",
               "/FI" + str(root / "api/internal/ffx_util.h"),
               "/Fo" + str(work) + "\\"]
    subprocess.run(command + ["/I" + str(p) for p in includes] + [str(p) for p in sources],
                   cwd=work, env=env, check=True)
    librarian = compiler.with_name("lib.exe")
    subprocess.run([str(librarian), "/nologo", "/OUT:" + str(library)] +
                   [str(work / (p.stem + ".obj")) for p in sources], env=env, check=True, cwd=work)
    return library


def include_paths() -> list[Path]:
    root = FFX / "Kits/FidelityFX"
    return [XESS / "inc", root / "api/include", root / "api/internal", root / "backend/dx12",
            root / "framegeneration/fsr3/include"]


if __name__ == "__main__":
    from build_native import compiler_tools
    from build_env import msvc_environment
    environment = msvc_environment()
    print(build_optical_flow(environment, compiler_tools(environment)[0]))
