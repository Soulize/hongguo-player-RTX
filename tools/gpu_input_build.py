"""Pinned FFmpeg 8.1 LGPL shared ABI used only by the optional GPU input."""
import os
from pathlib import Path
import shutil

ROOT = Path(__file__).resolve().parent.parent
GPU_DECODER = ROOT / 'build/deps/ffmpeg-d3d11va'
GPU_DECODER_DLLS = ('avutil-60.dll', 'swresample-6.dll', 'avcodec-62.dll', 'avformat-62.dll')


def gpu_decoder_include() -> Path:
    path = Path(os.environ.get('HG_FFMPEG_INCLUDE', GPU_DECODER / 'include'))
    if not (path / 'libavcodec/avcodec.h').is_file():
        raise FileNotFoundError('FFmpeg 8.1 shared headers are required at ' + str(path))
    return path


def stage_gpu_decoder(output: Path, packaged_runtime: Path | None = None) -> list[str]:
    if packaged_runtime:
        names = (*GPU_DECODER_DLLS, 'FFmpeg-LGPL-3.0.txt', 'FFmpeg-GPU-input-NOTICE.txt', 'FFmpeg-GPL-3.0.txt')
        for name in names:
            if not (packaged_runtime / name).is_file():
                raise FileNotFoundError(packaged_runtime / name)
        destination = output / 'gpu_decode'
        destination.mkdir(parents=True, exist_ok=True)
        for name in (*names, 'provenance.json'):
            if (packaged_runtime / name).is_file():
                shutil.copy2(packaged_runtime / name, destination / name)
        return ['gpu_decode/' + name for name in GPU_DECODER_DLLS]
    destination = output / 'gpu_decode'
    destination.mkdir(parents=True, exist_ok=True)
    for name in GPU_DECODER_DLLS:
        shutil.copy2(GPU_DECODER / 'bin' / name, destination / name)
    shutil.copy2(GPU_DECODER / 'LICENSE.txt', destination / 'FFmpeg-LGPL-3.0.txt')
    notice = ROOT / 'third_party/FFmpeg-GPU-input-NOTICE.txt'
    shutil.copy2(notice, destination / notice.name)
    source_license = ROOT / 'third_party/Community-video-GPL-3.0.txt'
    shutil.copy2(source_license, destination / 'FFmpeg-GPL-3.0.txt')
    provenance = GPU_DECODER / 'provenance.json'
    if provenance.is_file():
        shutil.copy2(provenance, destination / provenance.name)
    return ['gpu_decode/' + name for name in GPU_DECODER_DLLS]
