"""Build a complete DLL-only distribution, without the original player EXE."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import secrets
import shutil
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', default='dev')
    parser.add_argument('--port', type=int, default=31350)
    args = parser.parse_args()
    if not 1024 <= args.port <= 65535:
        raise ValueError('Invalid bridge port')
    from prepare_deps import prepare
    paths = prepare()
    os.environ.update(HG_NGX_DIR=paths['ngx'], HG_CUDA_INCLUDE=paths['cuda'], HG_FFMPEG_INCLUDE=paths['ffmpeg'])
    from build_native import compile_package, generate_runtime_recipe
    from build_env import msvc_environment
    out = ROOT/'build/package'
    if out.exists():
        # Explicit generated directory, never the original workspace or inputs.
        if out.resolve() != (ROOT/'build/package').resolve():
            raise ValueError('Unexpected output path')
        shutil.rmtree(out)
    out.mkdir(parents=True)
    work = Path(tempfile.mkdtemp(prefix='compile-', dir=ROOT/'build'))
    snapshot = work/'source'
    for folder in ('native', 'tools', 'patches', 'third_party'):
        shutil.copytree(ROOT/folder, snapshot/folder, ignore=shutil.ignore_patterns('__pycache__'))
    token = secrets.token_hex(32)
    (work/'vsr_config.h').write_text(f'#pragma once\n#define HG_VSR_PORT {args.port}\n#define HG_VSR_TOKEN "{token}"\n', encoding='ascii')
    generate_runtime_recipe(snapshot, work, token, args.port)
    compile_package(snapshot, work, out, msvc_environment(), Path(paths['webview']), runtime_adapt=True)
    runtime = Path(paths['runtime'])
    for name in json.loads((ROOT/'dependencies.json').read_text())['runtime_dlls']:
        target = out/name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(runtime/name, target)
    licenses = out/'licenses'
    shutil.copytree(runtime/'licenses', licenses, dirs_exist_ok=True)
    for p in runtime.rglob('*'):
        if p.is_file() and p.suffix.lower() in ('.txt','.md','.pdf') and 'sdk' not in p.relative_to(runtime).parts and 'licenses' not in p.relative_to(runtime).parts:
            target = licenses/p.relative_to(runtime)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p,target)
    for p in (ROOT/'third_party').glob('*.txt'):
        shutil.copy2(p,licenses/p.name)
    shutil.copy2(ROOT/'LICENSE',licenses/'plugin-GPL-3.0.txt')
    shutil.copy2(ROOT/'README.md',out/'README.md')
    files = {p.relative_to(out).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in out.rglob('*.dll')}
    if len(files) != 16:
        raise ValueError(f'Expected two plugin + fourteen runtime DLLs, got {len(files)}')
    manifest = {'version':args.version,'runtimeAdaptation':True,'compiledDlls':['libheif.dll','hongguo-rtx-sdk.dll'],
        'dlls':files,'playerExecutableIncluded':False,'source':'https://github.com/Soulize/hongguo-player-plugin'}
    (out/'manifest.json').write_text(json.dumps(manifest,indent=2),encoding='utf-8')
    dist=ROOT/'dist';dist.mkdir(exist_ok=True)
    archive=dist/f'hongguo-player-plugin-{args.version}-windows-x64.zip'
    with zipfile.ZipFile(archive,'w',zipfile.ZIP_DEFLATED,compresslevel=6) as z:
        for p in sorted(out.rglob('*')):
            if p.is_file():z.write(p,p.relative_to(out).as_posix())
    (dist/(archive.name+'.sha256')).write_text(hashlib.sha256(archive.read_bytes()).hexdigest()+'  '+archive.name+'\n',encoding='ascii')
    print('Release archive:',archive)


if __name__ == '__main__':
    main()
