"""Compare the DLL's native transformer with the established Python patcher."""
from pathlib import Path
import json
import re
import subprocess

from frontend_vsr import discover_bundle, patch_frontend, runtime_templates
from hgp_assets import PE
from build_env import msvc_environment
from build_native import compiler_tools

ROOT = Path(__file__).resolve().parent.parent
out = ROOT / 'build/adaptive-dll-tests'
out.mkdir(parents=True, exist_ok=True)
env = msvc_environment()
compiler, _ = compiler_tools(env)
subprocess.run([str(compiler), '/nologo', '/std:c++20', '/O2', '/MT', '/EHsc', '/W4', '/utf-8',
    '/I'+str(ROOT/'native'), str(ROOT/'tools/native_frontend_probe.cpp'), str(ROOT/'native/rtx_frontend.cpp'),
    '/Fo'+str(out)+'\\', '/Fe'+str(out/'frontend-probe.exe')], cwd=out, env=env, check=True)
for name, value in zip(('settings', 'quick', 'defaults'), runtime_templates()):
    (out/(name+'.txt')).write_text(value, encoding='utf-8')
reports = []
import argparse
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--player', type=Path, action='append', default=[])
args = parser.parse_args()
inputs = args.player


def check(name, source, html, accepted=True):
    source_path=out/(name+'.js')
    html_path=out/(name+'.html')
    output_path=out/(name+'.patched.mjs')
    source_path.write_text(source,encoding='utf-8')
    html_path.write_text(html,encoding='utf-8')
    result=subprocess.run([str(out/'frontend-probe.exe'),str(out),str(source_path),str(output_path),str(html_path)],
        capture_output=True,text=True,timeout=20)
    print(name+': '+result.stdout.strip())
    if accepted:
        assert result.returncode==0, result.stdout+result.stderr
        assert output_path.read_text(encoding='utf-8')==patch_frontend(source), name+' differs from Python patcher'
        subprocess.run(['node','--check',str(output_path)],capture_output=True,check=True)
    else:
        assert result.returncode==2, result.stdout+result.stderr
    reports.append({'name':name,'passed':True,'result':result.stdout.strip()})


# Handwritten grammar fixture: no upstream application bundle is stored in Git.
source = ('const version=2;const defaults={prefsVersion:version,rate:1,qualityMax:true,sharpen:false};'
 'const key="hgplayer.player.prefs";const prefs=reactive(load()),fallback=reactive({});'
 'watch(prefs,arg=>persist(key,JSON.stringify(arg)),{deep:!0});'
 'const settings=[h("label",cfg,[directives(h("input",{}),[[check,value(prefs).qualityMax]])]),'
 'value(platform)?(open(),h("label",cfg,[h("input",{checked:value(prefs).sharpen})])):noop()];'
 'const quick=[value(platform)?(open(),h("label",other,[directives(h("input",'
 '{"onUpdate:modelValue":arg=>value(prefs).sharpen=arg}),[[check,value(prefs).sharpen]])])):noop()];'
 'const guard=computed(()=>{if(!env||video.soft.value)return"off";return"on"});')
entry='assets/index.fixture.js'
html='<html><script type="module" src="/'+entry+'"></script></html>'
check('synthetic-contract',source,html)
for index,path in enumerate(inputs):
    pe=PE(str(path)); records={r['name']:r for r in pe.find_embed_table()}
    html=pe.read_resource(records['frontend/dist/index.html']).decode('utf-8')
    entry,=re.findall(r'<script\s+type="module"[^>]*src="/([^"]+)"',html)
    source=pe.read_resource(records['frontend/dist/'+entry]).decode('utf-8')
    check('player-'+str(index),source,html)
bundle=discover_bundle(source)
names={bundle.prefs:'futurePrefs',bundle.element:'futureVNode',bundle.with_directives:'futureDirective',
       bundle.checkbox_directive:'futureCheckbox'}
renamed=re.sub(r'"(?:\\.|[^"\\])*"|[A-Za-z_$][A-Za-z0-9_$]*',lambda m:names.get(m[0],m[0]),source)
check('future-symbols-and-entry',renamed,html.replace(entry,'assets/index.future-hash.js'))
check('missing-storage',source.replace('hgplayer.player.prefs','unsupported.storage'),html,False)
check('duplicate-settings',source+bundle.settings_after,html,False)
check('changed-enhancer',source.replace('.soft.value)return"off";','.soft.value)return"changed";'),html,False)
check('already-patched',patch_frontend(source),html,False)
check('ambiguous-html-entry',source,html+f'<script type="module" src="/{entry}"></script>',False)
check('escaping-module-path',source,html.replace(entry,'assets/../outside.js'),False)
(out/'frontend-checks.json').write_text(json.dumps({'passed':True,'cases':reports},indent=2),encoding='utf-8')
