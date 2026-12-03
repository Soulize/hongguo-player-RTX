"""Windows compiler environment and WebView2 SDK discovery."""
import os
from pathlib import Path
import subprocess

def msvc_environment() -> dict[str, str]:
    installer = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Microsoft Visual Studio/Installer/vswhere.exe"
    if not installer.is_file():
        raise RuntimeError("Visual Studio Installer/vswhere.exe was not found")
    installation = subprocess.check_output([
        str(installer), "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
        "-property", "installationPath"], text=True).strip()
    if not installation:
        raise RuntimeError("The MSVC x64 compiler was not found")
    setup = Path(installation) / "VC/Auxiliary/Build/vcvars64.bat"
    comspec = Path(os.environ.get("COMSPEC", r"C:\Windows\System32\cmd.exe"))
    # cmd.exe parses its own /c tail; list2cmdline escaping is not cmd quoting.
    command = f'"{comspec}" /d /s /c ""{setup}" >nul && set"'
    result = subprocess.run(command, executable=str(comspec), capture_output=True)
    if result.returncode:
        raise RuntimeError("MSVC environment setup failed: " +
                           result.stderr.decode("mbcs", errors="replace").strip())
    values = result.stdout.decode("mbcs", errors="replace").splitlines()
    env = dict(os.environ)
    for line in values:
        if "=" in line and not line.startswith("="):
            name, value = line.split("=", 1)
            for old in tuple(env):
                if old.casefold() == name.casefold():
                    del env[old]
            env[name] = value
    return env


def webview_sdk_include() -> Path:
    override = os.environ.get("HG_VSR_WEBVIEW2_INCLUDE")
    if override:
        include = Path(override)
        if (include / "WebView2.h").is_file():
            return include
        raise FileNotFoundError("HG_VSR_WEBVIEW2_INCLUDE must contain WebView2.h")
    packages = Path.home() / ".nuget/packages/microsoft.web.webview2"
    candidates = [p / "build/native/include" for p in packages.glob("*")
                  if (p / "build/native/include/WebView2.h").is_file()]
    if not candidates:
        raise FileNotFoundError("Install the Microsoft.Web.WebView2 SDK or set HG_VSR_WEBVIEW2_INCLUDE")
    return max(candidates, key=lambda p: tuple(int(x) for x in p.parents[2].name.split(".") if x.isdigit()))
