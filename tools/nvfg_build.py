"""Locate external CUDA headers and stage the Maxine VFX 1.3 runtime."""
import os
from pathlib import Path
import shutil

ROOT = Path(__file__).resolve().parent.parent
NVFG = ROOT / 'build/runtimes/nvfg'
NVFG_DLLS = ('cudart64_12.dll', 'NVCVImage.dll', 'nvngxruntime.dll',
             'NVVideoEffects.dll', 'nvVFXVideoFrameGeneration.dll')

def cuda_include() -> Path:
    candidates = []
    if os.environ.get('HG_CUDA_INCLUDE'):
        candidates.append(Path(os.environ['HG_CUDA_INCLUDE']))
    if os.environ.get('CUDA_PATH'):
        candidates.append(Path(os.environ['CUDA_PATH']) / 'include')
    candidates += sorted(Path(r'C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA').glob('*/include'), reverse=True)

    for path in candidates:
        if (path / 'cuda.h').is_file():
            return path
    raise RuntimeError('CUDA driver headers required: set HG_CUDA_INCLUDE to their include directory')

def stage_runtime(source: Path, destination: Path) -> None:
    for name in NVFG_DLLS:
        if not (source / name).is_file():
            raise FileNotFoundError(source / name)
    target = destination / 'nvfg'
    target.mkdir(exist_ok=True)
    for name in NVFG_DLLS:
        shutil.copy2(source / name, target / name)
    if (source / 'licenses').is_dir():
        shutil.copytree(source / 'licenses', destination / 'licenses/nvidia-maxine-vfg', dirs_exist_ok=True)
