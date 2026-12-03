"""Patch RTX preferences using unique semantic anchors in hgplayer bundles."""

from __future__ import annotations

from dataclasses import dataclass
import json
import re


@dataclass(frozen=True)
class _Bundle:
    defaults: str
    prefs_init: str
    prefs_watch: str
    settings_after: str
    sharpen_setting: str
    sharpen_quick_setting: str
    with_directives: str
    checkbox_directive: str
    prefs: str
    element: str
    enhancer_guard: str


_IDENT = r'[A-Za-z_$][A-Za-z0-9_$]*'


def _one(matches, label: str):
    values = list(matches)
    if len(values) != 1:
        raise ValueError(f"RTX frontend discovery: expected one {label}, found {len(values)}")
    return values[0]


def discover_bundle(source: str) -> _Bundle:
    """Bind stable preference/property semantics to this build's local symbols.

    No asset hash or minified variable name selects a patch. Each required
    relationship is unique and all anchors are checked before any edit.
    """
    defaults = _one(re.finditer(r'const ' + _IDENT + r'=\{prefsVersion:' + _IDENT + r',rate:1,', source),
                    "player preference defaults")
    storage = _one(re.finditer(r'(?P<key>' + _IDENT + r')="hgplayer\.player\.prefs"', source),
                   "player preference storage key")
    watch = _one(re.finditer(
        r'(?P<watch>' + _IDENT + r')\((?P<prefs>' + _IDENT + r'),(?P<arg>' + _IDENT + r')=>'
        + _IDENT + r'\(' + re.escape(storage['key']) + r',JSON\.stringify\((?P=arg)\)\),\{deep:!0\}\);', source),
        "player preference persistence")
    prefs = watch['prefs']
    init = _one(re.finditer(r'const ' + re.escape(prefs) + r'=(?P<reactive>' + _IDENT + r')\('
        + _IDENT + r'\(\)\),' + _IDENT + r'=(?P=reactive)\(', source), "reactive player preferences")
    after = _one(re.finditer(r'\[\[(?P<check>' + _IDENT + r'),(?P<value>' + _IDENT + r')\('
        + re.escape(prefs) + r'\)\.qualityMax\]\]\)\]\),', source), "picture settings boundary")
    label_open = re.compile(_IDENT + r'\(' + _IDENT + r'\)\?\(' + _IDENT + r'\(\),'
                            + _IDENT + r'\("label",' + _IDENT + r',')
    sharpen = label_open.match(source, after.end())
    if not sharpen or f"{after['value']}({prefs}).sharpen" not in source[sharpen.end():sharpen.end() + 2000]:
        raise ValueError("RTX frontend discovery: missing picture sharpen setting")
    quick_candidates = []
    for match in label_open.finditer(source):
        tail = source[match.end():match.end() + 500]
        control = re.match(r'\[(?P<directive>' + _IDENT + r')\((?P<element>' + _IDENT + r')\("input",', tail)
        if control and f"{after['value']}({prefs}).sharpen=" in tail[:240] and \
                f"[[{after['check']},{after['value']}({prefs}).sharpen]]" in tail:
            quick_candidates.append((match, control))
    quick, control = _one(quick_candidates, "player quick sharpen setting")
    guard = _one(re.finditer(_IDENT + r'\(\(\)=>\{(?P<guard>if\(!' + _IDENT + r'\|\|'
        + _IDENT + r'\.soft\.value\)return"off";)', source), "enhancer soft-decode guard")
    return _Bundle(defaults[0], init[0], watch[0], after[0], sharpen[0], quick[0],
        control['directive'], after['check'], prefs, control['element'], guard['guard'])


def _bind_row_symbols(code: str, bundle: _Bundle) -> str:
    # Generated templates use reserved placeholders. Rename identifiers,
    # not strings or user-visible labels, to the discovered module bindings.
    tokens = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|' + _IDENT)
    names = {'__HG_PREFS__': bundle.prefs, '__HG_ELEMENT__': bundle.element}
    return tokens.sub(lambda match: names.get(match[0], match[0]), code)
_VSR_HINT = (
    "由 nvngx_vsr.dll 直接处理，不依赖 NVIDIA App 的视频超分开关。"
    "启用时暂时停用锐化和动漫增强。软解画布不支持。"
)


def _parameter_row(label: str, hint: str, preference: str, parameter: str,
                   default: int | float, maximum: str, step: str, marker: str,
                   *, setter: str = "setParameters", minimum: str = "0") -> str:
    change = (
        'event=>{window.__hgVsr?.' + setter + '?.({' + parameter + ':event.target.value});'
        'event.target.value=__HG_PREFS__.' + preference + '??' + str(default) + '}'
    )
    return (
        '__HG_ELEMENT__("label",{class:"card row","data-kw":' + json.dumps(label) + '},'
        '[__HG_ELEMENT__("div",{class:"col"},[__HG_ELEMENT__("div",{class:"bold"},' + json.dumps(label) + '),'
        '__HG_ELEMENT__("div",{class:"muted-2 small"},' + json.dumps(hint) + ')]),'
        '__HG_ELEMENT__("div",{class:"spacer"}),__HG_ELEMENT__("input",{type:"number",min:' + json.dumps(minimum) + ',max:' + json.dumps(maximum) +
        ',step:' + json.dumps(step) + ',style:{width:"8em"},"aria-label":' + json.dumps(label) +
        ',"' + marker + '":"",value:__HG_PREFS__.' + preference + '??' + str(default) +
        ',onChange:' + change + '},null,40,["value"])])' + ','
    )


def _vsr_rows(bundle: _Bundle) -> tuple[str, str]:
    label = json.dumps("RTX VSR SDK")
    tooltip = json.dumps(_VSR_HINT)
    status = '__HG_ELEMENT__("small",{"data-hg-vsr-status":""},' + json.dumps("等待原生连接") + ')'
    checkbox = (
        f'{bundle.with_directives}(__HG_ELEMENT__("input",{{"onUpdate:modelValue":value=>__HG_PREFS__.rtxVsr=value,'
        f'type:"checkbox"}},null,512),[[{bundle.checkbox_directive},__HG_PREFS__.rtxVsr]])'
    )
    settings = (
        '__HG_ELEMENT__("label",{class:"card row check","data-kw":' + label + '},'
        '[__HG_ELEMENT__("div",{class:"col"},[__HG_ELEMENT__("div",{class:"bold"},' + label + '),'
        '__HG_ELEMENT__("div",{class:"muted-2 small"},' + tooltip + '),' + status + ']),'
        '__HG_ELEMENT__("div",{class:"spacer"}),' + checkbox + ']),'
    )
    settings += _parameter_row(
        "RTX VSR QualityLevel", "无符号整数，默认 19。修改后自动保存并应用到后续帧。",
        "rtxVsrQualityLevel", "qualityLevel", 19, "4294967295", "1", "data-hg-vsr-quality-level")
    settings += _parameter_row(
        "RTX VSR ModelStrength", "浮点强度，范围 0–1，默认 1.0。修改后自动保存并应用到后续帧。",
        "rtxVsrModelStrength", "modelStrength", 1, "1", "any", "data-hg-vsr-model-strength")
    player = (
        '__HG_ELEMENT__("label",{class:"row dm-check small",title:' + tooltip + '},'
        '[' + checkbox + ',__HG_ELEMENT__("span",null,' + label + '),' + status + ']),'
    )
    return settings, player


def _hdr_rows(bundle: _Bundle) -> tuple[str, str]:
    label = json.dumps("RTX HDR SDK")
    hint = json.dumps("通过 nvngx_truehdr.dll 将 SDR 视频转换为 HDR。需在 Windows 中开启 HDR，可与 RTX VSR 分别开关。")
    status = '__HG_ELEMENT__("small",{"data-hg-hdr-status":""},' + json.dumps("RTX HDR SDK 已关闭") + ')'
    checkbox = (
        f'{bundle.with_directives}(__HG_ELEMENT__("input",{{"onUpdate:modelValue":value=>__HG_PREFS__.rtxHdr=value,'
        f'type:"checkbox"}},null,512),[[{bundle.checkbox_directive},__HG_PREFS__.rtxHdr]])'
    )
    settings = (
        '__HG_ELEMENT__("label",{class:"card row check","data-kw":' + label + '},'
        '[__HG_ELEMENT__("div",{class:"col"},[__HG_ELEMENT__("div",{class:"bold"},' + label + '),'
        '__HG_ELEMENT__("div",{class:"muted-2 small"},' + hint + '),' + status + ']),'
        '__HG_ELEMENT__("div",{class:"spacer"}),' + checkbox + ']),'
    )
    for title, preference, parameter, default, minimum, maximum, marker in (
        ("RTX HDR 对比度", "rtxHdrContrast", "contrast", 125, "0", "200", "contrast"),
        ("RTX HDR 饱和度", "rtxHdrSaturation", "saturation", 75, "0", "200", "saturation"),
        ("RTX HDR 中灰亮度（nit）", "rtxHdrMiddleGray", "middleGray", 44, "10", "100", "middle-gray"),
        ("RTX HDR 峰值亮度（nit）", "rtxHdrPeakNits", "peakNits", 1000, "400", "2000", "peak-nits"),
    ):
        settings += _parameter_row(title, "修改后自动保存并应用到后续 HDR 视频帧。", preference,
            parameter, default, maximum, "1", "data-hg-hdr-" + marker,
            setter="setHdrParameters", minimum=minimum)
    player = (
        '__HG_ELEMENT__("label",{class:"row dm-check small",title:' + hint + '},'
        '[' + checkbox + ',__HG_ELEMENT__("span",null,' + label + '),' + status + ']),'
    )
    return settings, player


# Preserve wire IDs 3 and 1 while exposing only the two supported orders.
_PIPELINE_ORDERS = (
    (3, "VSR → DLSSNR → HDR"), (1, "DLSSNR → VSR → HDR"),
)


def _select(label: str, preference: str, default: int, choices: tuple[str, ...], marker: str,
            change: str, values: tuple[int, ...] | None = None) -> str:
    options = ','.join(f'__HG_ELEMENT__("option",{{value:{i}}},{json.dumps(text)})'
        for i, text in zip(values if values is not None else range(len(choices)), choices))
    return ('__HG_ELEMENT__("select",{' + json.dumps(marker) + ':"","aria-label":' + json.dumps(label) +
        ',value:__HG_PREFS__.' + preference + '??' + str(default) + ',onChange:event=>' + change +
        '},[' + options + '],40,["value"])')


def _choice_row(label: str, hint: str, control: str) -> str:
    return ('__HG_ELEMENT__("label",{class:"card row","data-kw":' + json.dumps(label) + '},'
        '[__HG_ELEMENT__("div",{class:"col"},[__HG_ELEMENT__("div",{class:"bold"},' + json.dumps(label) + '),'
        '__HG_ELEMENT__("div",{class:"muted-2 small"},' + json.dumps(hint) + ')]),'
        '__HG_ELEMENT__("div",{class:"spacer"}),' + control + ']),')


def _dlss_toggle(label: str, preference: str, key: str, hint: str) -> str:
    control = ('__HG_ELEMENT__("input",{type:"checkbox","data-hg-dlss-' + key + '":"",checked:!!__HG_PREFS__.' + preference +
        ',onChange:event=>window.__hgVsr?.setDlssParameters?.({' + key + ':event.target.checked?1:0})},null,40,["checked"])')
    return _choice_row(label, hint, control)


def _pipeline_rows(bundle: _Bundle) -> tuple[str, str]:
    label = json.dumps("DLSS 5 神经渲染")
    hint = json.dumps("由 nvngx_dlssnr.dll 的 Feature 18 直接处理视频帧，可使用 Magpie 的兼容运行时。")
    status = '__HG_ELEMENT__("small",{"data-hg-dlss-status":""},' + json.dumps("等待 NGX 初始化 DLSS 5") + ')'
    checkbox = (
        f'{bundle.with_directives}(__HG_ELEMENT__("input",{{"onUpdate:modelValue":value=>__HG_PREFS__.rtxDlss=value,'
        f'type:"checkbox"}},null,512),[[{bundle.checkbox_directive},__HG_PREFS__.rtxDlss]])'
    )
    settings = (
        '__HG_ELEMENT__("label",{class:"card row check","data-kw":' + label + '},'
        '[__HG_ELEMENT__("div",{class:"col"},[__HG_ELEMENT__("div",{class:"bold"},' + label + '),'
        '__HG_ELEMENT__("div",{class:"muted-2 small"},' + hint + '),' + status + ']),'
        '__HG_ELEMENT__("div",{class:"spacer"}),' + checkbox + ']),'
    )
    for title, preference, key, default, minimum, maximum, step in (
        ("DLSS 5 强度", "rtxDlssIntensity", "intensity", 1, "0", "2", "0.1"),
        ("DLSS 5 风格", "rtxDlssStyle", "style", 1, "0", "2", "1"),
        ("DLSSNR 局部色调强度", "rtxDlssLocalToneStrength", "localToneStrength", 1, "0", "2", "0.1"),
        ("DLSSNR 局部结构强度", "rtxDlssLocalStructureStrength", "localStructureStrength", 1, "0", "2", "0.1"),
        ("DLSSNR 皮肤结构强度", "rtxDlssSkinStructureStrength", "skinStructureStrength", .3, "0", "2", "0.1"),
    ):
        settings += _parameter_row(title, "修改后自动保存并应用到后续帧。", preference,
            key, default, maximum, step, "data-hg-dlss-" + key, setter="setDlssParameters", minimum=minimum)
    preset = _select("DLSSNR 模型预设", "rtxDlssPreset", 1, ("自动（DLL 默认）", "HT", "CC Small FP8"),
        "data-hg-dlss-preset", "window.__hgVsr?.setDlssParameters?.({preset:event.target.value})")
    settings += _choice_row("DLSSNR 模型预设", "与 Magpie 对应：0 自动、1 HT、2 CC Small FP8。", preset)
    settings += _dlss_toggle("DLSSNR 自动遮罩", "rtxDlssUseAutoMask", "useAutoMask", "对应 Magpie Auto mask / SDK UseAutoMask。")
    settings += _dlss_toggle("DLSSNR 界面修正", "rtxDlssUiCorrection", "uiCorrection", "对应 Magpie UI fix / SDK UICorrection。")
    settings += _dlss_toggle("DLSSNR 运动引导", "rtxDlssUseMotion", "useMotion", "默认开启，使用下面选择的矢量来源。")
    nr_height = _select("DLSSNR 推理分辨率", "rtxNrMaxHeight", 1080, ("全分辨率（当前节点输入）", "最高 1080p（均衡）", "最高 720p（速度）"),
        "data-hg-nr-height", "window.__hgVsr?.setNrPerformanceParameters?.({maxHeight:event.target.value})", (0,1080,720))
    nr_reuse = _select("DLSSNR 推理复用", "rtxNrReuse", 0, ("关闭（每帧推理）", "每 4 帧复用 1 帧", "每 3 帧复用 1 帧", "每 2 帧复用 1 帧"),
        "data-hg-nr-reuse", "window.__hgVsr?.setNrPerformanceParameters?.({reuseLevel:event.target.value})")
    nr_settings = _choice_row("DLSSNR 推理分辨率", "全分辨率直接读取当前节点输入：VSR 在前时读取超分后画面。1080p/720p 仅限制推理尺寸；光流仍按所选处理顺序计算。", nr_height)
    nr_settings += _choice_row("DLSSNR 推理复用", "使用所选光流迁移上一推理帧的修正量；复用后下一帧重新推理。默认关闭。", nr_reuse)
    settings += nr_settings
    order_label = json.dumps("视频处理顺序")
    option_rows = ','.join(
        f'__HG_ELEMENT__("option",{{value:{i}}},{json.dumps(name)})' for i, name in _PIPELINE_ORDERS
    )
    order = ('__HG_ELEMENT__("select",{"data-hg-pipeline-order":"","aria-label":' + order_label +
        ',value:__HG_PREFS__.rtxPipelineOrder??3,onChange:event=>window.__hgVsr?.setPipelineOrder?.(event.target.value)},'
        '[' + option_rows + '],40,["value"])')
    settings += (
        '__HG_ELEMENT__("label",{class:"card row","data-kw":' + order_label + '},'
        '[__HG_ELEMENT__("div",{class:"col"},[__HG_ELEMENT__("div",{class:"bold"},' + order_label + '),'
        '__HG_ELEMENT__("div",{class:"muted-2 small"},' + json.dumps("仅保留这两种顺序，HDR 固定最后；所选插帧后端在 HDR 后呈现。") + ')]),'
        '__HG_ELEMENT__("div",{class:"spacer"}),' + order + ']),'
    )
    player = (
        '__HG_ELEMENT__("label",{class:"row dm-check small",title:' + hint + '},'
        '[' + checkbox + ',__HG_ELEMENT__("span",null,' + label + '),' + status + ']),'
        '__HG_ELEMENT__("label",{class:"row small"},[__HG_ELEMENT__("span",null,' + order_label + '),' + order + ']),' + nr_settings
    )
    return settings, player


def _framegen_rows(bundle: _Bundle) -> tuple[str, str]:
    label = json.dumps("视频插帧（XeSS FG / NVIDIA NVFG）")
    hint = json.dumps("所选后端在图像处理链末端插帧，控制栏与弹幕保持独立 HTML 绘制。XeSS FG 使用所选矢量；Maxine NVFG 使用内部光流。")
    status = '__HG_ELEMENT__("small",{"data-hg-xess-fg-status":""},' + json.dumps("等待插帧后端初始化") + ')'
    checkbox = (f'{bundle.with_directives}(__HG_ELEMENT__("input",{{"onUpdate:modelValue":value=>__HG_PREFS__.xessFg=value,'
        f'type:"checkbox"}},null,512),[[{bundle.checkbox_directive},__HG_PREFS__.xessFg]])')
    settings = ('__HG_ELEMENT__("label",{class:"card row check","data-kw":' + label + '},'
        '[__HG_ELEMENT__("div",{class:"col"},[__HG_ELEMENT__("div",{class:"bold"},' + label + '),'
        '__HG_ELEMENT__("div",{class:"muted-2 small"},' + hint + '),' + status + ']),'
        '__HG_ELEMENT__("div",{class:"spacer"}),' + checkbox + ']),')
    backend = _select("插帧后端", "rtxFgBackend", 0, ("XeSS FG（2–6×）", "NVIDIA Maxine NVFG"),
        "data-hg-fg-backend", "window.__hgVsr?.setFrameGenerationParameters?.({backend:event.target.value})")
    settings += _choice_row("插帧后端", "XeSS FG 与 Maxine NVFG 二选一，修改立即生效。", backend)
    xess_settings = _parameter_row("XeSS FG 多帧生成倍率", "2–6 倍；采用社区已知版本兼容路径，实际生效倍率显示在插帧状态中。仅用于 XeSS FG。",
        "rtxXessFgMultiplier", "xessMultiplier", 2, "6", "1", "data-hg-xess-multiplier", setter="setFrameGenerationParameters", minimum="2")
    settings += xess_settings
    nv_settings = _parameter_row("NVFG 多帧生成倍率", "2–8 倍；例如 30 fps 配 4×输出目标为 120 fps。仅用于 NVFG。",
        "rtxNvFgMultiplier", "multiplier", 2, "8", "1", "data-hg-nvfg-multiplier", setter="setFrameGenerationParameters", minimum="2")
    quality = _select("NVFG 模型质量", "rtxNvFgQuality", 0, ("Low（速度）", "Medium（均衡）", "High（质量）"),
        "data-hg-nvfg-quality", "window.__hgVsr?.setFrameGenerationParameters?.({quality:event.target.value})")
    nv_settings += _choice_row("NVFG 模型质量", "模型越高、倍率越大，计算与显存开销越高。", quality)
    scene = ('__HG_ELEMENT__("input",{type:"checkbox","data-hg-nvfg-scene":"",checked:!!__HG_PREFS__.rtxNvFgSceneDetection,'
        'onChange:event=>window.__hgVsr?.setFrameGenerationParameters?.({sceneDetection:event.target.checked?1:0})},null,40,["checked"])')
    nv_settings += _choice_row("NVFG 切镜保护", "GPU 检测画面对切，切镜时显示原帧，避免跨镜头插值。", scene)
    settings += nv_settings
    motion_label = "运动矢量来源"
    motion = _select(motion_label, "rtxMotionSource", 1, ("快速估算", "AMDOF（质量）"),
        "data-hg-motion-source", "window.__hgVsr?.setMotionSource?.(event.target.value)")
    settings += _choice_row(motion_label, "DLSSNR 与 XeSS FG 共用光流：VSR 在前时使用 VSR 后画面，DLSSNR 在前时使用原始解码帧；NR 按推理尺寸转换矢量。NVFG 保持内部光流。", motion)
    player = ('__HG_ELEMENT__("label",{class:"row dm-check small",title:' + hint + '},'
        '[' + checkbox + ',__HG_ELEMENT__("span",null,' + label + '),' + status + ']),'
        '__HG_ELEMENT__("label",{class:"row small"},[__HG_ELEMENT__("span",null,"插帧后端"),' + backend + ']),' + xess_settings + nv_settings +
        '__HG_ELEMENT__("label",{class:"row small"},[__HG_ELEMENT__("span",null,' + json.dumps(motion_label) + '),' + motion + ']),')
    return settings, player


RTX_DEFAULTS = (
    "rtxVsr:!0,rtxVsrQualityLevel:19,rtxVsrModelStrength:1,"
    "rtxHdr:!1,rtxHdrContrast:125,rtxHdrSaturation:75,rtxHdrMiddleGray:44,rtxHdrPeakNits:1000,"
    "rtxDlss:!0,rtxDlssIntensity:1,rtxDlssPreset:1,rtxDlssStyle:1,"
    "rtxDlssLocalToneStrength:1,rtxDlssLocalStructureStrength:1,rtxDlssSkinStructureStrength:0.3,"
    "rtxDlssUseAutoMask:1,rtxDlssUiCorrection:0,rtxDlssUseMotion:1,"
    "xessFg:!0,rtxFgBackend:0,rtxNvFgMultiplier:2,rtxNvFgQuality:0,rtxNvFgSceneDetection:1,rtxXessFgMultiplier:2,"
    "rtxNrMaxHeight:1080,rtxNrReuse:0,rtxMotionSource:1,rtxPipelineOrder:3,"
)


def control_templates(bundle: _Bundle) -> tuple[str, str]:
    settings, player = _vsr_rows(bundle)
    hdr_settings, hdr_player = _hdr_rows(bundle)
    settings += hdr_settings
    player += hdr_player
    pipeline_settings, pipeline_player = _pipeline_rows(bundle)
    settings += pipeline_settings
    player += pipeline_player
    fg_settings, fg_player = _framegen_rows(bundle)
    settings += fg_settings
    player += fg_player
    return _bind_row_symbols(settings, bundle), _bind_row_symbols(player, bundle)


def runtime_templates() -> tuple[str, str, str]:
    """Unbound templates for the DLL's native semantic patcher, not a player build."""
    bundle = _Bundle('', '', '', '', '', '', '__HG_DIRECTIVES__', '__HG_CHECKBOX__',
                     '__HG_PREFS__', '__HG_ELEMENT__', '')
    return (*control_templates(bundle), RTX_DEFAULTS)


def patch_frontend(source: str, *, entry: str | None = None) -> str:
    """Apply verified semantic edits; leave quality and decoder fallback unchanged."""
    bundle = discover_bundle(source)
    settings, player = control_templates(bundle)

    reactive, fallback = bundle.prefs_init.split(",", 1)
    watch_open, callback = bundle.prefs_watch.split("=>", 1)
    persist, watch_options = callback.split(",{deep:", 1)
    guard = bundle.enhancer_guard
    prefs = bundle.prefs
    settings_anchor = bundle.settings_after + bundle.sharpen_setting
    edits = (
        ("player preference defaults", bundle.defaults,
         bundle.defaults.replace("rate:1,", RTX_DEFAULTS + "rate:1,")),
        ("reactive player preferences", bundle.prefs_init,
         reactive + ";window.__hgVsr?.bindPrefs?.(" + prefs + ");const " + fallback),
        ("player preference persistence", bundle.prefs_watch,
         watch_open + "=>{" + persist + ";window.__hgVsr?.prefsChanged?.()},{deep:" + watch_options),
        ("enhancer mode selector", guard, guard.replace('.soft.value)',
            '.soft.value||' + prefs + '.rtxVsr||' + prefs + '.rtxHdr||(' + prefs +
            '.rtxDlss&&window.__hgVsr?.hasDlssRuntime?.())||(' + prefs +
            '.xessFg&&window.__hgVsr?.hasXessFgRuntime?.()))')),
        ("picture settings", settings_anchor, bundle.settings_after + settings + bundle.sharpen_setting),
        ("player quick settings", bundle.sharpen_quick_setting, player + bundle.sharpen_quick_setting),
    )
    for label, anchor, _ in edits:
        count = source.count(anchor)
        if count != 1:
            raise ValueError(f"RTX frontend patch ({entry}): expected one {label} anchor, found {count}")
    for _, anchor, replacement in edits:
        source = source.replace(anchor, replacement, 1)
    return source
