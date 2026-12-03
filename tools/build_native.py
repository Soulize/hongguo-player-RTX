"""Compile the two plugin DLLs; third-party runtimes are copied, not rebuilt."""
import hashlib,json,os,shutil,subprocess
from pathlib import Path
from framegen_build import build_optical_flow,include_paths
from nvfg_build import cuda_include
from gpu_input_build import gpu_decoder_include
ROOT=Path(__file__).resolve().parent.parent
TARGET="hongguo-player.exe"
SDK_BRIDGE="hongguo-rtx-sdk.dll"

def byte_array(value):
    return "{"+",".join(str(b) for b in value)+"}"

def compiler_tools(env: dict[str, str]) -> tuple[Path, Path]:
    paths = [Path(part) for key, value in env.items() if key.lower() == "path" for part in value.split(os.pathsep)]
    compiler = next(path / "cl.exe" for path in paths if (path / "cl.exe").is_file())
    resource = next(path / "rc.exe" for path in paths if (path / "rc.exe").is_file())
    return compiler, resource


def generate_runtime_recipe(snapshot: Path, work: Path, token: str, port: int) -> None:
    from frontend_vsr import runtime_templates
    boot = (snapshot / 'patches/vsr-boot.js').read_text(encoding='utf-8')
    boot = boot.replace('__HG_VSR_PORT__', str(port)).replace('__HG_VSR_TOKEN__', token)
    values = (boot, *runtime_templates())
    specs, rc = [], []
    for index, (name, value) in enumerate(zip(('boot', 'settings', 'quick', 'defaults'), values), 201):
        path = work / ('runtime-' + name + '.txt')
        path.write_text(value, encoding='utf-8', newline='')
        data = path.read_bytes()
        specs.append('    {' + f'{index},{len(data)},' + byte_array(hashlib.sha256(data).digest()[:16]) + '}')
        rc.append(f'{index} RCDATA "{str(path).replace(chr(92), chr(92) * 2)}"')
    (work / 'rtx_adaptive_config.h').write_text(
        '#pragma once\n#include <array>\n#include <windows.h>\n'
        'struct HgRtxRecipeResource {WORD id; DWORD length; std::array<BYTE,16> hash;};\n'
        'inline constexpr std::array<HgRtxRecipeResource,4> kHgRtxRuntimeResources{{\n' +
        ',\n'.join(specs) + '\n}};\n', encoding='utf-8')
    (work / 'rtx_assets.rc').write_text('\n'.join(rc) + '\n', encoding='utf-8')


def compile_package(snapshot: Path, work: Path, output: Path, env: dict[str, str], webview_include: Path,
                    executable_name: str = TARGET, runtime_adapt: bool = False) -> None:
    compiler, resource_compiler = compiler_tools(env)
    optical_flow_library = build_optical_flow(env, compiler)
    common = [str(compiler), "/nologo", "/std:c++20", "/O2", "/MT", "/EHsc", "/W4", "/utf-8",
              "/DUNICODE", "/D_UNICODE", "/DWIN32_LEAN_AND_MEAN", "/DNOMINMAX", "/guard:cf",
              "/I" + str(snapshot / "native"), "/I" + str(work)]
    if runtime_adapt:
        common += ['/DHG_RTX_ADAPTIVE_HOST']
    host_config = work / 'heif_host_config.h'
    host_config.write_text('#define HG_HEIF_HOST_NAME L' + json.dumps(executable_name) + '\n', encoding='utf8')
    subprocess.run(common + ["/LD", str(snapshot / "native/heif_bootstrap.cpp"),
        "/Fo" + str(work / "heif_bootstrap.obj"), "/Fe" + str(output / "libheif.dll"),
        "/link", "/IMPLIB:" + str(work / "libheif.lib"), "/DYNAMICBASE", "/NXCOMPAT", "/CETCOMPAT", "/guard:cf"],
        cwd=work, env=env, check=True)
    subprocess.run([str(resource_compiler), "/nologo", "/fo", str(work / "rtx_assets.res"),
                    str(work / "rtx_assets.rc")], cwd=work, env=env, check=True)
    # Adapt the legacy module-name guard only in this private build snapshot.
    # The shared launcher, SDK, HDR and frontend sources remain untouched.
    launcher = snapshot / "native/vsr_launcher.cpp"
    text = launcher.read_text(encoding="utf-8")
    anchor = 'constexpr std::wstring_view kHook = L"version.dll";'
    if text.count(anchor) != 1:
        raise ValueError("Review the shared launcher's module guard before building the direct SDK package")
    player_anchor = 'constexpr std::wstring_view kPlayer = L"hongguo-v1.2.32-windows-amd64.exe";'
    if text.count(player_anchor) != 1:
        raise ValueError("Review the shared launcher's player guard before building the direct SDK package")
    text = text.replace(player_anchor, 'constexpr std::wstring_view kPlayer = L' + json.dumps(executable_name) + ';')
    launcher.write_text(text.replace(anchor, f'constexpr std::wstring_view kHook = L"{SDK_BRIDGE}";'), encoding="utf-8")
    sources = ["vsr_launcher.cpp", "ngx_vsr.cpp", "sdk_host.cpp", "webview_attach.cpp", "shared_vsr.cpp",
               "rtx_sdk_bootstrap.cpp", "ngx_dlss.cpp", "nr_performance.cpp", "video_hdr_proxy.cpp",
               "frame_guidance.cpp", "xess_fg.cpp", "nvfg.cpp", "framegen_window.cpp", "gpu_video_source.cpp"]
    sources += ['rtx_adaptive_assets.cpp', 'rtx_frontend.cpp'] if runtime_adapt else ['rtx_assets.cpp']
    # Additional HDR translation units are added only when the current backend
    # actually includes them; no HDR source or parameter is rewritten here.
    sources += [name for name in ("ngx_hdr.cpp", "hdr_display.cpp") if (snapshot / "native" / name).is_file()]
    command = common + ["/DHG_VSR_STATIC_PROXY", "/LD", "/I" + str(Path(os.environ.get("HG_NGX_DIR", ROOT / "build/sdk_headers"))),
        "/I" + str(webview_include), "/I" + str(cuda_include()), "/I" + str(gpu_decoder_include())] + ["/I" + str(p) for p in include_paths()] + [str(snapshot / "native" / name) for name in sources]
    command += [str(work / "rtx_assets.res"), "/Fo" + str(work) + "\\",
        "/Fe" + str(output / SDK_BRIDGE), "/link", "/IMPLIB:" + str(work / "hongguo-rtx-sdk.lib"),
        "/DYNAMICBASE", "/NXCOMPAT", "/CETCOMPAT", "/guard:cf", str(Path(os.environ.get("HG_NGX_DIR", ROOT / "build/sdk_headers")) / "nvsdk_ngx_s.lib"), str(optical_flow_library),
        "d3d11.lib", "d3d12.lib", "d3dcompiler.lib", "dxgi.lib", "dxguid.lib", "ws2_32.lib", "shell32.lib", "user32.lib", "advapi32.lib",
        "ole32.lib", "oleaut32.lib", "uuid.lib", "wintrust.lib", "crypt32.lib", "shlwapi.lib", "version.lib", "gdi32.lib"]
    subprocess.run(command, cwd=work, env=env, check=True)
