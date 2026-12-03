"""Download pinned development dependencies; runtime DLLs are used unchanged."""
from pathlib import Path
import hashlib
import json
import os
import shutil
import urllib.parse
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / 'build'


def download(url, path, digest=None):
    path = Path(path)
    if path.is_file() and (not digest or hashlib.sha256(path.read_bytes()).hexdigest() == digest):
        return path
    path.parent.mkdir(parents=True, exist_ok=True)
    headers = {'User-Agent': 'hongguo-player-plugin'}
    if urllib.parse.urlparse(url).hostname == 'api.github.com' and os.getenv('GITHUB_TOKEN'):
        headers['Authorization'] = 'Bearer ' + os.environ['GITHUB_TOKEN']
    with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=300) as response, path.with_suffix('.part').open('wb') as out:
        shutil.copyfileobj(response, out)
    temporary = path.with_suffix('.part')
    if digest and hashlib.sha256(temporary.read_bytes()).hexdigest() != digest:
        temporary.unlink()
        raise ValueError('Dependency checksum mismatch: ' + path.name)
    temporary.replace(path)
    return path


def extract(archive, output):
    output = Path(output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(archive) as z:
        for name in z.namelist():
            if not (output / name).resolve().is_relative_to(output):
                raise ValueError('Unsafe archive member')
        z.extractall(output)


def prepare():
    lock = json.loads((ROOT / 'dependencies.json').read_text(encoding='utf-8'))
    runtime_archive = download(lock['url'], BUILD/'downloads/runtimes-v1.zip', lock['sha256'])
    runtime = BUILD/'runtimes'
    if not (runtime/'runtime-manifest.json').is_file():
        extract(runtime_archive, runtime)
    for name, spec in lock['runtime_dlls'].items():
        if hashlib.sha256((runtime/name).read_bytes()).hexdigest() != spec['sha256']:
            raise ValueError('Runtime DLL mismatch: ' + name)
    ngx = BUILD/'deps/ngx'
    base = 'https://raw.githubusercontent.com/NVIDIA/DLSS/' + lock['ngx_ref'] + '/'
    for name in ('nvsdk_ngx.h', 'nvsdk_ngx_defs.h', 'nvsdk_ngx_params.h', 'nvsdk_ngx_helpers.h'):
        download(base+'include/'+name, ngx/name)
    download(base+'lib/Windows_x86_64/x86_64/nvsdk_ngx_s.lib', ngx/'nvsdk_ngx_s.lib')
    cuda_zip = download(lock['cuda_wheel_url'], BUILD/'downloads/cuda.whl', lock['cuda_wheel_sha256'])
    cuda = BUILD/'deps/cuda'
    if not (cuda/'nvidia/cuda_runtime/include/cuda.h').is_file():
        extract(cuda_zip, cuda)
    webview = BUILD/'deps/webview2'
    webview_zip = download('https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/' + lock['webview2_version'] +
        '/microsoft.web.webview2.' + lock['webview2_version'] + '.nupkg', BUILD/'downloads/webview2.zip')
    if not (webview/'build/native/include/WebView2.h').is_file():
        extract(webview_zip, webview)
    return {'runtime': str(runtime.resolve()), 'ngx': str(ngx.resolve()),
        'cuda': str((cuda/'nvidia/cuda_runtime/include').resolve()),
        'ffmpeg': str((runtime/'sdk/ffmpeg/include').resolve()),
        'webview': str((webview/'build/native/include').resolve())}


if __name__ == '__main__':
    print(json.dumps(prepare(), indent=2))
