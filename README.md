# Hongguo Player Plugin

适配 **[yangbin1322/hongguo-player](https://github.com/yangbin1322/hongguo-player)** 的 Windows x64 视频增强插件。
保持原版 EXE 不变，通过同目录 `libheif.dll → hongguo-rtx-sdk.dll` 自动加载。

## 下载与使用

1. 从本仓库 [Releases](https://github.com/Soulize/hongguo-player-plugin/releases) 下载最新 `hongguo-player-plugin-v*-windows-x64.zip`。
2. 完全退出播放器，把压缩包全部解压到原版播放器 EXE 所在目录，保留 `nvfg/` 和 `gpu_decode/` 结构。
3. 直接双击原版 EXE，在播放器设置或快捷设置中启用需要的效果。

压缩包包含全部所需 DLL，不包含原播放器 EXE。运行时无需 Python、Node.js、编译器或启动脚本。
`licenses/` 集中保存第三方版权和许可条款，这些文件不参与 DLL 加载。
移走 `libheif.dll` 即可停用插件。

## 功能

- RTX VSR SDK：调用 `nvngx_vsr.dll`，独立于 NVIDIA 驱动自带的视频超分开关。
- DLSSNR：Feature 18 神经渲染；支持模型、强度、局部参数、运动引导、推理分辨率和推理复用。
- RTX HDR：通过 `nvngx_truehdr.dll` 转换 SDR 视频，支持独立参数设置。
- XeSS FG 2–6× 或 NVIDIA Maxine NVFG 2–8×；后端互斥，可选运动矢量来源及 NVFG 模型质量。
- 处理顺序：`VSR → DLSSNR → HDR` 或 `DLSSNR → VSR → HDR`，插帧在图像链末端。
- 仅处理视频，弹幕和控制栏由原播放器绘制；保留全屏层级处理和固定音频延迟补偿。
- 优先使用 D3D11VA GPU 视频输入，不支持时回退共享缓冲输入。

需要 Windows x64、WebView2 和支持相应效果的 NVIDIA GPU／驱动；HDR 呈现需要 Windows HDR 显示环境。
打包的 DLSSNR 采用 Magpie 社区兼容运行时，来源及版本见 `licenses/` 和运行库清单。

## 更新播放器

兼容性适配在 DLL 内完成。启动时读取当前 EXE 的 Go embed.FS，定位模块入口、首选项及控件语义，
在内存中生成界面补丁。脚本哈希、压缩变量名、资源位置及 EXE 文件名变化均可自动识别。
更新原版 EXE 后保留插件文件即可，无需每个播放器版本重新编译 DLL。

同一份 DLL 已在 1.2.35 和重命名后的 1.2.33 实机验证，1.2.32 通过离线资源映射检查。
规则失配或出现歧义时保持原资源，详情写入 `rtx-adaptation.log`。

## 目录

```text
native/       C++ SDK 桥、视频链和 DLL 内语义适配器
patches/      内嵌播放器启动脚本、视频界面与音频同步
tools/        构建、依赖准备和针对性检查；终端用户无需运行
third_party/  第三方来源、版权及许可条款
.github/      自动构建和发布 workflow
```

Python 保留用于编译时生成内嵌模板、准备依赖和打包；适配本身由 DLL 内 C++ 执行。
Git 只管理源码、构建配置和文档。EXE、DLL、SDK、缓存、运行日志及测试结果只放在本地 `build/`、`dist/` 或 Release 附件。

## 从源码构建

安装 Visual Studio 2022 C++ 工具与 Windows SDK、Python 3.12、Node.js 22：

```powershell
node tools/vsr_parameters_test.mjs
python tools/test_native_frontend.py
python tools/build.py --version v0.1.0
```

构建工具下载固定依赖，**仅编译 `libheif.dll` 和 `hongguo-rtx-sdk.dll`**。
其余十四个通用 DLL 校验后原样打包。FidelityFX 光流编入桥接 DLL，无需单独 AMD DLL。
产物位于 `dist/`，运行目录位于 `build/package/`。

通用运行库固定在 `runtime-deps-v1` Release 附件中，不进入 Git；`dependencies.json` 保存下载地址与哈希。
该依赖缓存不是安装包，普通用户下载 `v*` 正式 Release 的完整 ZIP 即可。

## 自动 Release

推送版本标签（例如 `v0.1.0`）会触发 `.github/workflows/release.yml`：

1. Windows runner 检出源码并执行前端检查。
2. 下载固定开发依赖和通用 DLL，仅编译两个插件 DLL。
3. 生成完整 ZIP、DLL 清单及 SHA-256 校验文件。
4. 发布到对应 GitHub Release；同样保留 Actions 构建附件。

也可在 Actions 中手动运行 workflow，填写已有版本标签。发布使用 `GITHUB_TOKEN` 的 `contents: write` 权限，无需额外发布密钥。

## 来源与许可

插件源码采用 GPL-3.0，详见 `LICENSE`。原播放器及 NVIDIA、Intel、AMD、FFmpeg 等第三方组件分别适用各自条款。
视频处理参考 Veyra-NRVideo、Magpie、OptiScaler 和 NVIDIA SDK 示例；具体来源及改动见 `third_party/community-video-NOTICE.txt`。
