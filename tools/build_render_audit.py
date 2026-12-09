#!/usr/bin/env python3
"""Bounded, offline renderer ledger from native profiles and existing metadata.

No GPU use, compilation, game launch, original payload extraction or guessed
per-shader timing. One archive metadata JSON is loaded at a time. Output is
metadata and explanatory Markdown; proprietary shader bodies are not copied.
"""
import argparse,collections,gc,hashlib,json,os,re,resource,statistics,time
from pathlib import Path
from private_outputs import require_private_output

FORMATS={9:'R8_UNORM',16:'R8G8_UNORM',37:'RGBA8_UNORM',43:'RGBA8_SRGB',44:'BGRA8_UNORM',50:'BGRA8_SRGB',76:'R16_SFLOAT',97:'RGBA16_SFLOAT',100:'R32_SFLOAT',124:'D16_UNORM',126:'D32_SFLOAT',129:'D24_UNORM_S8_UINT',130:'D32_SFLOAT_S8_UINT',131:'BC1_RGB',132:'BC1_RGB_SRGB',133:'BC1_RGBA',134:'BC1_RGBA_SRGB',135:'BC2',136:'BC2_SRGB',137:'BC3',138:'BC3_SRGB',139:'BC4',141:'BC5'}
LOAD={0:'LOAD',1:'CLEAR',2:'DONT_CARE',1000400000:'NONE'}
STORE={0:'STORE',1:'DONT_CARE',1000301000:'NONE'}
OPS={0:'NOP',1:'MOV',2:'ADD',3:'SUB',4:'MAD',5:'MUL',6:'RCP',7:'RSQ',8:'DP3',9:'DP4',10:'MIN',11:'MAX',12:'SLT',13:'SGE',14:'EXP',15:'LOG',18:'LRP',19:'FRC',20:'M4X4',21:'M4X3',22:'M3X4',23:'M3X3',24:'M3X2',25:'CALL',26:'CALLNZ',27:'LOOP',28:'RET',29:'ENDLOOP',30:'LABEL',31:'DCL',32:'POW',33:'CRS',34:'SGN',35:'ABS',36:'NRM',37:'SINCOS',38:'REP',39:'ENDREP',40:'IF',41:'IFC',42:'ELSE',43:'ENDIF',44:'BREAK',45:'BREAKC',46:'MOVA',47:'DEFB',48:'DEFI',65:'TEXKILL',66:'TEXLD',81:'DEF',88:'CMP',90:'DP2ADD',91:'DSX',92:'DSY',93:'TEXLDD',95:'TEXLDL',96:'BREAKP'}
NAMES={0:'Уменьшение цвета до 8×8 / последующее CPU readback',1:'Вспомогательная отрисовка эффектов 256×256',2:'Главная линейная глубина + точная видимость',3:'Первая генерация карты теней',4:'Первый полноэкранный приёмник теней',5:'Вторая генерация той же карты теней',6:'Второй полноэкранный приёмник теней',7:'Основные материалы + сохранение непрозрачного цвета',8:'Вода, частицы и поздние материалы',9:'Первое уменьшение/фильтр bloom + снимок',10:'filter02: вес/цвет',11:'filter01: цветовая ветвь glare',12:'filter05: пространственный фильтр',13:'filter02: вес/цвет',14:'filter01: цветовая ветвь glare',15:'filter05: две отрисовки',16:'filter02: вес/цвет',17:'filter01: цветовая ветвь glare',18:'filter08: объединение трёх ветвей',19:'Финальная композиция, шум, HUD, шрифт'}

def fields(line):return dict(re.findall(r'(\w+)=([^ ]+)',line))
def digest(path):
    with path.open('rb')as f:return hashlib.file_digest(f,'sha256').hexdigest()
def fmt(n):return FORMATS.get(int(n),'VkFormat('+str(n)+')')
def short(label):return label.rsplit(':',2)[-2]if ':'in label else label
def key(label):return label.rsplit(':',1)[-1]
def med(values):return statistics.median(values)if values else None
def esc(x):return str(x).replace('|','/').replace('\n',' ')
def json_array(path):
    """Stream array members, keeping at most one shader record plus 64 KiB."""
    decoder=json.JSONDecoder();buffer='';started=False
    with path.open()as stream:
        while True:
            buffer=buffer.lstrip()
            if not started:
                if not buffer:
                    buffer=stream.read(65536)
                    if not buffer:raise ValueError('Empty metadata array')
                    continue
                assert buffer[0]=='[';buffer=buffer[1:];started=True;continue
            buffer=buffer.lstrip(', \r\n\t')
            if buffer.startswith(']'):return
            try:
                item,end=decoder.raw_decode(buffer)
            except json.JSONDecodeError:
                chunk=stream.read(65536)
                if not chunk:raise ValueError('Truncated metadata array')
                buffer+=chunk
                if len(buffer)>2*1024**2:raise ValueError('Oversized metadata record')
                continue
            buffer=buffer[end:];yield item
def table(headers,rows):
    return '| '+' | '.join(headers)+' |\n| '+' | '.join('---'for _ in headers)+' |\n'+''.join('| '+' | '.join(esc(x)for x in row)+' |\n'for row in rows)+'\n'

def parse_profile(text):
    result=dict(ops={},passes={},snapshots=[],query={},atomic={},cpu=[],source_frame=None)
    for line in text.splitlines():
        d=fields(line)
        if '[MGR Vulkan PROFILE OP MAP]'in line:
            result['ops'][int(d['op'])]=dict(d,textures=[])
        elif '[MGR Vulkan PROFILE TEX]'in line:
            if int(d['op'])in result['ops']:result['ops'][int(d['op'])]['textures'].append(d)
        elif '[MGR Vulkan PROFILE PASS] begin='in line:
            result['passes'][int(d['begin'])]=dict(d,attachments=[],lrz=[],timing={})
        elif '[MGR Vulkan PROFILE PASS] pass='in line:
            p=result['passes'].get(int(d['pass']))
            if p is None:continue
            if 'attachment'in d:p['attachments'].append(d)
            elif 'LRZ_eligible'in d:p['lrz'].append(line.split('reason=',1)[-1])
        elif '[MGR Vulkan PROFILE PASS TIME]'in line:
            result['passes'][int(d['pass'])]['timing']=d;result['source_frame']=int(d['frame'])
        elif '[MGR Vulkan PROFILE SNAPSHOT]'in line:result['snapshots'].append(d)
        elif '[MGR Vulkan PROFILE QUERY]'in line:result['query']=d
        elif '[MGR Vulkan PROFILE QUERY COUNTER]'in line or '[MGR Vulkan shader query counts]'in line:result['atomic']=d
        elif ' CPU]'in line:result['cpu'].append(line)
    for number,p in result['passes'].items():
        t=p['timing'];assert t,('missing timing',number)
        p['ops']=[d for i,d in sorted(result['ops'].items())if int(t['first_op'])<=i<=int(t['last_op'])]
    return result

def semantic(meta,glsl):
    constants=meta.get('constants',[]);names=' '.join(x['name'].lower()for x in constants)
    samplers=[x for x in constants if x['register_set']==3];notes=[]
    if 'g_worldarray'in names:notes.append('Скиннинг/палитра мировых матриц объявлена в CTAB; индексирование следует проверять по register/relative usage.')
    if 'g_worldview'in names or 'g_worldviewproj'in names:notes.append('Преобразования геометрии World/View/Projection; расчёты положения остаются FP32.')
    if 'normalmap'in names or 'normal_'in names:notes.append('Есть normal-map sampler; его влияние на UV/reflection защищает upstream-арифметику от FP16.')
    if 'a_occ'in names:notes.append('Отдельная текстура ambient occlusion по CTAB; это не доказательство отдельного SSAO-прохода.')
    if 'shadow_tex'in names:notes.append('Чтение заранее рассчитанной экранной маски теней, а не повторный PCF в этом материале.')
    if 'refractmap'in names:notes.append('Screen-space refraction из непрозрачного снимка; отдельного отражённого рендера сцены в данном кадре нет.')
    if 'cubemap'in names:notes.append('Cubemap lookup; направление и все влияющие на него нормали/матрицы остаются FP32.')
    if 'g_z_sampler'in names:notes.append('Чтение экранной глубины: soft-particle/водная граница; сокращать его как обычный RGB-fetch нельзя.')
    if 'fog'in names:notes.append('Есть параметры fog; точная формула установлена в исходном GLSL, имя CTAB само по себе не доказывает тип тумана.')
    if 'g_worldarray'in names and 'g_viewprojection'in names:notes.append('Палитра и view-projection используют разные регистры; нельзя независимо менять position-path только у material или depth.')
    if not notes:notes.append('Назначение устанавливается по входам/выходам и месту в кадре ниже; имя программы не является самостоятельным доказательством.')
    probes={slot:len(re.findall(r'(?:texture|textureLod|textureGrad|textureProj)\(s'+str(slot)+r',',glsl))for slot in range(16)}
    return notes,{str(k):v for k,v in probes.items()if v}

def dependency_slice(glsl):
    """Conservative register-level roots for straight-line emitted FP32 GLSL.

    Every component read from a register contributes all current components;
    this intentionally over-approximates. No claimed numerical equivalence or
    precision proof is based on this report. Structured control flow is refused.
    """
    if 'void main() {'not in glsl:return dict(available=False,reason='No cached original GLSL')
    body=glsl.split('void main() {',1)[1]
    # The original cache contains generated zero-initialization loops, not
    # game control flow. Only these exact known initializers are skipped.
    initializers={
        'for(int k=0;k<32;++k) r[k]=vec4(0.0);',
        'for(int k=0;k<16;++k) { v[k]=vec4(0.0); o[k]=vec4(0.0); }',
        'for(int k=0;k<4;++k) oc[k]=vec4(0.0); a[0]=vec4(0.0); od=vec4(0.0);'}
    body='\n'.join(line for line in body.splitlines()if line.strip()not in initializers)
    body=re.sub(r'\b(r|v|o|oc|a)\[(\d+)\]',lambda m:m[1]+m[2],body)
    if re.search(r'\b(for|while|switch)\s*\(|\bif\s*\([^\n]*\)\s*\{',body):
        return dict(available=False,reason='Structured control flow: requires IR CFG, not guessed')
    registers={};lookups=[];kills=[]
    def roots(expr):
        result=set('c'+x for x in re.findall(r'get_c\((\d+)\)',expr))
        if expr.count('get_c(')>len(re.findall(r'get_c\(\d+\)',expr)):result.add('c[dynamic]')
        result.update('s'+x for x in re.findall(r'(?:texture|textureLod|textureGrad|textureProj)\(s(\d+),',expr))
        for reg in set(re.findall(r'\b(?:r\d+|v\d+|oc\d+|o\d+|link\d+)\b',expr)):
            if reg.startswith('link'):result.add(reg)
            else:
                for lane in registers.get(reg,[set()for _ in range(4)]):result.update(lane)
        return result
    for line in body.splitlines():
        for slot in re.findall(r'(?:texture|textureLod|textureGrad|textureProj)\(s(\d+),',line):
            coordinate=line.split(',',1)[-1]
            lookups.append(dict(sampler='s'+slot,coordinate_roots=sorted(roots(coordinate))))
        if 'discard;'in line:kills.append(sorted(roots(line)))
        match=re.match(r'(r\d+|v\d+|oc\d+|o\d+)(?:\.([xyzw]+))?\s*=\s*(.+);$',line)
        if not match:continue
        reg,mask,expr=match.groups();values=roots(expr);lanes=registers.setdefault(reg,[set()for _ in range(4)])
        for lane in mask or 'xyzw':lanes['xyzw'.index(lane)]=set(values)
    return dict(available=True,method='conservative register/component over-approximation; not a precision proof',texture_sites=lookups,discard_roots=kills,
        outputs={reg:{lane:sorted(roots)for lane,roots in zip('xyzw',lanes)}for reg,lanes in registers.items()if reg.startswith(('oc','o'))})

def main():
    ap=argparse.ArgumentParser(description=__doc__);ap.add_argument('--profile',type=Path,required=True);ap.add_argument('--manifest',type=Path,required=True)
    ap.add_argument('--output',type=Path,required=True);ap.add_argument('--docs',type=Path,required=True);args=ap.parse_args()
    require_private_output(args.output)
    require_private_output(args.docs)
    started=time.monotonic();os.sched_setaffinity(0,{0,1});os.nice(15);resource.setrlimit(resource.RLIMIT_AS,(128*1024**2,128*1024**2))
    root=Path(__file__).resolve().parents[1];args.output.mkdir(parents=True,exist_ok=True);args.docs.mkdir(parents=True,exist_ok=True)
    (args.docs/'passes').mkdir(exist_ok=True);(args.docs/'shaders').mkdir(exist_ok=True)
    campaign=json.loads(args.profile.read_text());frames=[parse_profile(t)for t in campaign['profiles']];reference=frames[-1]
    for frame in frames[:-1]:
        frame['ops'].clear()
        for p in frame['passes'].values():p['ops'].clear()
    manifest=json.loads(args.manifest.read_text());catalog={};aliases=collections.defaultdict(list);entry_count=0
    stats_file=root/'analysis/query-counter-20261129/predicates-expanded/native/predicates-expanded-stats.json'
    native_stats=json.loads(stats_file.read_text())if stats_file.exists()else[]
    for archive in ('shader.dat','shader2.dat','shadereff.dat'):
        for item in json_array(root/'analysis/graphics-assets'/f'{archive}.json'):
            if item.get('sha256')not in manifest:continue
            k=item['sha256'];entry_count+=1;aliases[k].append(archive+':'+item['name'])
            if k not in catalog:catalog[k]={n:item.get(n)for n in ('name','stage','instruction_count','instruction_opcodes','constants')}
        gc.collect()
    shader_uses=collections.defaultdict(list);pass_summary=[];resources=collections.defaultdict(lambda:dict(attachments=[],reads=[]))
    for n,p in sorted(reference['passes'].items()):
        timings=[float(f['passes'][n]['timing']['pipeline_span_ms'])for f in frames if n in f['passes']]
        draws=[o for o in p['ops']if o['kind']=='0'];counts=collections.Counter(short(o['PS'])for o in draws)
        ps_count=collections.Counter(o['PS']for o in draws);vs_count=collections.Counter(o['VS']for o in draws)
        pairs=collections.Counter((o['VS'],o['PS'])for o in draws)
        for o in draws:
            for stage in ('VS','PS'):shader_uses[key(o[stage])].append(dict(pass_id=n,op=int(o['op']),stage=stage,draw=o))
            for tex in o['textures']:resources[tex['resource']]['reads'].append(dict(pass_id=n,**tex))
        for a in p['attachments']:resources[a['resource']]['attachments'].append(dict(pass_id=n,extent=p['extent'],**a))
        entry=dict(id=n,title=NAMES.get(n,'Проход '+str(n)),extent=p['extent'],ms=med(timings),range_ms=[min(timings),max(timings)],draws=len(draws),elements=sum(int(o['elements'])for o in draws),ps_unique=len(ps_count),vs_unique=len(vs_count),attachments=p['attachments'])
        pass_summary.append(entry)
        text=f'# P{n}: {entry["title"]}\n\n'
        text+=f'Измерено **{entry["ms"]:.3f} мс** ({min(timings):.3f}–{max(timings):.3f}), физических профильных кадров: {len(timings)}. Размер {p["extent"]}; {len(draws)} draws; {entry["elements"]} индексных/вершинных элементов. Это время всего физического прохода с attachment/тайлами; не чистое время шейдера.\n\n'
        text+=f'Операции {p["timing"]["first_op"]}–{p["timing"]["last_op"]}. LRZ assessments: '+ '; '.join(p['lrz'])+'.\n\n'
        text+=table(['Attachment','Ресурс','Формат','Samples','Load/store','Stencil load/store'],[(a['attachment'],a['resource'],fmt(a['format']),a['samples'],LOAD.get(int(a['load']),a['load'])+'/'+STORE.get(int(a['store']),a['store']),LOAD.get(int(a['stencil_load']),a['stencil_load'])+'/'+STORE.get(int(a['stencil_store']),a['stencil_store']))for a in p['attachments']])
        text+='## Пары программ\n\n'+table(['VS','PS','Draws','GPU мс'],[(f'[{short(v)}](../shaders/{key(v)[:16]}.md)',f'[{short(q)}](../shaders/{key(q)[:16]}.md)',c,f'{entry["ms"]:.3f} на ВЕСЬ P{n}; отдельно не измерено')for (v,q),c in pairs.items()])
        inputs=collections.Counter((t['stage'],t['slot'],t['resource'],t['extent'],t['vkformat'],t['mag'],t['min'],t['mip'],t['srgb'])for o in draws for t in o['textures'])
        text+='## Реально привязанные текстуры\n\n'+table(['Стадия/slot','Ресурс','Размер','Формат','Mag/min/mip','sRGB','Число привязок'],[(stage+'/'+slot,res,extent,fmt(form),mag+'/'+mi+'/'+mip,srgb,c)for(stage,slot,res,extent,form,mag,mi,mip,srgb),c in inputs.items()])
        text+='Mag/min: D3D 1=point,2=linear,3=anisotropic; mip0=none. Это состояние API, отдельно guard может упрощать anisotropy=1. Количество привязок не означает число texture-instructions или texel accesses.\n\n'
        text+='## Состояния отрисовок\n\n'+table(['Глубина test/write','Stencil','Full-overwrite proof','Draws'],[(a+'/'+b,c,d,count)for(a,b,c,d),count in collections.Counter((o['depth_test'],o['depth_write'],o['stencil'],o['overwrite'])for o in draws).items()])
        text+='Полная blend-функция, cull и точный stencil compare/op в этом native профиле не сериализованы. Их нельзя восстановить из одного stencil=1; для shadow/water есть отдельная RenderDoc-проверка в water-shadow-2026-11-29.md.\n'
        (args.docs/'passes'/f'{n:02}.md').write_text(text)
    by_pass={p['id']:p for p in pass_summary};executed=[]
    for k,uses in sorted(shader_uses.items(),key=lambda x:(x[1][0]['stage'],-len(x[1]),manifest.get(x[0],{}).get('name',''))):
        m=manifest.get(k,{});meta=catalog.get(k,{})
        assert m and meta,('missing shader metadata',k)
        stage='vert'if uses[0]['stage']=='VS'else'frag';path=root/'analysis/graphics-shaders'/f'{k}-f32.{stage}'
        glsl=path.read_text()if path.exists()else'';notes,lookup_counts=semantic(meta,glsl);dependencies=dependency_slice(glsl)
        opcode={OPS.get(int(x,16),x):v for x,v in(meta.get('instruction_opcodes')or{}).items()}
        passes=collections.Counter(u['pass_id']for u in uses);constant_rows=meta.get('constants')or[]
        variant_fields={a:b for a,b in m.items()if any(x in a for x in ('half','predicate','counter','override','shadow'))}
        row=dict(sha256=k,name=m['name'],stage=stage,aliases=aliases[k],draws=len(uses),pass_draws=dict(passes),sm3_instruction_count=meta['instruction_count'],sm3_opcodes=opcode,original_texture_instruction_count=sum(opcode.get(x,0)for x in ('TEXLD','TEXLDL','TEXLDD')),source_texture_calls_by_sampler=lookup_counts,constant_bindings=constant_rows,installed_variants=variant_fields,dependency_slice=dependencies,isolated_shader_ms=None)
        row['cached_glsl_sha256']=digest(path)if path.exists()else None
        executed.append(row)
        text=f'# {m["name"]}\n\nSHA256 исходного SM3: `{k}`. Стадия **{uses[0]["stage"]}**, alias: '+', '.join('`'+x+'`'for x in aliases[k])+'.\n\n'
        text+=f'В опорном кадре {len(uses)} draws. Декодированный исходник: **{meta["instruction_count"]} SM3-инструкций**, {row["original_texture_instruction_count"]} texture-инструкций. DCL/DEF включены в счёт SM3; это не ISA Turnip, не число выполненных инструкций и не миллисекунды.\n\n'
        text+='## Работа и технологии\n\n'+'\n\n'.join(notes)+'\n\n'
        text+=table(['Проход','Draws этого шейдера','GPU мс всего прохода','Мс именно этого шейдера'],[(f'[P{n}](../passes/{n:02}.md)',c,f'{by_pass[n]["ms"]:.3f}','Не измерены; бюджет не делится по draws')for n,c in passes.items()])
        if all(by_pass[n]['draws']==1 for n in passes):text+='Здесь один game draw в проходе: время можно связать с этой парой VS/PS **вместе** с geometry, texels, GMEM load/store, clears и синхронизацией. Отделять PS-ALU от остального по нему нельзя.\n\n'
        text+='## Операции исходного SM3\n\n'+', '.join(f'{op}×{c}'for op,c in opcode.items())+'.\n\n'
        text+='## Константы и samplers из CTAB\n\n'+table(['Имя','Банк/первый регистр','Число регистров','Тип/матрица/массив'],[(c['name'],('s'if c['register_set']==3 else'c'if c['register_set']==2 else'b'if c['register_set']==0 else'i')+str(c['register_index']),c['register_count'],f'type={c["type"]}; {c["rows"]}×{c["columns"]}; elements={c["elements"]}')for c in constant_rows])
        text+='Имена констант дают семантические подсказки; фактические привязки ниже получены из выполненного кадра. Они не означают, что каждый объявленный CTAB sampler читается после компиляции.\n\n'
        tex=collections.Counter((u['pass_id'],t['slot'],t['resource'],t['extent'],t['vkformat'])for u in uses for t in u['draw']['textures']if t['stage']==u['stage'])
        text+=table(['P','Sampler','Ресурс','Размер','Формат','Привязок'],[(n,'s'+slot,res,ext,fmt(form),c)for(n,slot,res,ext,form),c in tex.items()])
        if lookup_counts:text+='Текстурные обращения в исходном FP32 GLSL (статические call sites): '+', '.join('s'+s+'×'+str(c)for s,c in lookup_counts.items())+'. В установленной специализированной программе могут быть удалены, объединены или удвоены на разные specialization paths.\n\n'
        text+='## Зависимости исходной программы\n\n'
        if dependencies['available']:
            text+='Консервативный срез существующего FP32 GLSL: чтение регистра объединяет его компоненты, поэтому возможны лишние зависимости. Это не доказательство безопасности FP16 и не подмена component-aware анализа компилятора. `linkN` — интерполянт, `cN` — константа, `sN` — результат выборки.\n\n'
            text+=table(['Текстурная операция','Корни расчёта координат'],[(x['sampler'],', '.join(x['coordinate_roots'])or'константа')for x in dependencies['texture_sites']])
            text+=table(['Выход/компонента','Корни'],[(reg+'.'+lane,', '.join(v)or'константа/не установлен')for reg,lanes in dependencies['outputs'].items()for lane,v in lanes.items()])
            if dependencies['discard_roots']:text+='Корни условий discard: '+'; '.join(', '.join(x)for x in dependencies['discard_roots'])+'.\n\n'
        else:text+=dependencies['reason']+'.\n\n'
        text+='## Наши установленные изменения\n\n'
        if not variant_fields:text+='Дополнительных metadata-вариантов для этого shader hash нет; общие исправления backend/дескрипторов/позиционных поправок всё равно применяются.\n\n'
        else:text+='```json\n'+json.dumps(variant_fields,ensure_ascii=False,indent=2)+'\n```\n\nНаличие файла в manifest не доказывает выбор ветви: RGB/chain определяются Spec400/401, predicates402, alpha0–2, query — guards и runtime policy. `half_instructions` — счёт FP16 arithmetic, не total IR3 и не миллисекунды. Текущие политики и доказательства выполнения указаны в основном отчёте.\n\n'
        stats=[x for x in native_stats if x['label'].rsplit(':',1)[0]==m['name']and x['ps_spirv_sha256']in {m.get('rgb_half_spirv_sha256'),m.get('chain_half_spirv_sha256')}]
        if stats:
            text+='## Сохранённая native IR3 compile-статистика\n\nСтарая compile-only кампания на Turnip; PS module SHA совпадает с одним из текущих manifest-вариантов. Конкретная VS-пара, specialization и state принадлежат audit-full.json. Это не измерение live occupancy или GPU мс; различие linking/state может изменить codegen.\n\n'
            text+=table(['Вариант','ISA total / nonNOP','Conversions','Full/half GPR','Max waves'],[(x['label'].rsplit(':',1)[-1],str(x['instructions'])+' / '+str(x['non_nops']),x['conversions'],str(x['full_registers'])+'/'+str(x['half_registers']),x['max_waves'])for x in stats])
        text+='## Чего пока не установлено\n\nОтдельные миллисекунды/fragment count/texture cache miss/ALU busy/occupancy данной программы не измерены этим профилем. Количество temp-регистров SM3 не равно GPR IR3. Скиннинг, разновидность BRDF или источник отражения не выводятся из букв имени модели.\n'
        (args.docs/'shaders'/f'{k[:16]}.md').write_text(text)
    with(args.output/'corpus.jsonl').open('w')as out:
        for k,m in manifest.items():
            meta=catalog.get(k,{})
            out.write(json.dumps(dict(sha256=k,name=m['name'],stage=m['stage'],aliases=aliases[k],executed=k in shader_uses,sm3_instruction_count=meta.get('instruction_count'),opcodes=meta.get('instruction_opcodes'),constant_bindings=meta.get('constants'),installed_variant_fields={a:b for a,b in m.items()if any(x in a for x in ('half','predicate','counter','override','shadow'))}),ensure_ascii=False)+'\n')
    (args.output/'executed-shaders.json').write_text(json.dumps(executed,ensure_ascii=False,indent=2)+'\n')
    summary=dict(profile=str(args.profile),profile_sha256=digest(args.profile),manifest_sha256=digest(args.manifest),pid=campaign['pid'],start_ticks=campaign['start_ticks'],run=campaign['run'],fps_median=campaign['fps_median'],p95_ms=campaign['p95_ms_median'],frames=[f['source_frame']for f in frames],query_frames=[dict(query=f['query'],atomic=f['atomic'])for f in frames],operation_counts=dict(collections.Counter(o['kind']for o in reference['ops'].values())),passes=pass_summary,executed_shaders=len(executed),executed_ps=sum(x['stage']=='frag'for x in executed),executed_vs=sum(x['stage']=='vert'for x in executed),corpus_unique=len(manifest),corpus_entries=entry_count,per_shader_ms_available=False)
    summary['catalog_sha256']={name:digest(root/'analysis/graphics-assets'/(name+'.json'))for name in ('shader.dat','shader2.dat','shadereff.dat')}
    (args.output/'frame-summary.json').write_text(json.dumps(summary,ensure_ascii=False,indent=2)+'\n')
    (args.output/'resources.json').write_text(json.dumps(resources,ensure_ascii=False,indent=2)+'\n')
    with(args.output/'operations.jsonl').open('w')as stream:
        for number,op in sorted(reference['ops'].items()):stream.write(json.dumps(dict(index=number,**op),ensure_ascii=False)+'\n')
    index='# Полная карта рендера MGR / Turnip Adreno 618\n\n'
    index+='**Замеры сделаны до обновления девайса 30 ноября. После сообщения «Девайс не трогать» работа только локальная; текущий runtime телефона не проверялся.**\n\n'
    index+=f'Опорная кампания: `{campaign["run"]}`, PID {campaign["pid"]}/start {campaign["start_ticks"]}; clean **{campaign["fps_median"]:.3f} FPS**, p95 {campaign["p95_ms_median"]:.3f} мс. Профильные кадры '+', '.join(str(f['source_frame'])for f in frames)+'. Они исключены из clean FPS. Native Vulkan, 1600×720; CPU остаётся hybrid AOT/FEX.\n\n'
    index+=f'Разобраны **все {len(pass_summary)} физических проходов** опорного кадра, **{summary["executed_ps"]} PS и {summary["executed_vs"]} VS** с отдельными паспортами; весь статический корпус — {len(manifest)} уникальных SM3/{entry_count} архивных записей. За пределами этой сцены покрытие не доказано.\n\n'
    index+='[Технологии и CPU](architecture.md) · [Наши изменения и дельты](changes.md) · [Ресурсы/трафик](resources.md) · [Порядок операций](operations.md) · [Весь корпус](corpus.md).\n\n'
    index+='## Миллисекунды и границы измерения\n\nВ таблице **физический pass span**, включая attachment/tile/синхронизацию. Медианы разных кадров нельзя суммировать в точную разбивку clean frame. GPU batch не включает отдельный WSI-submit. Per-op timestamps в GMEM группируют работу в первый draw: нули у последующих draws не означают бесплатные шейдеры. Мы не присваиваем всему первому материалу время прохода, не делим миллисекунды по числу draws и не выдаём static opcode counts за GPU ISA.\n\n'
    index+=table(['P','Работа','Размер','GPU мс','Диапазон мс','Draws','VS/PS'],[(f'[P{p["id"]}](passes/{p["id"]:02}.md)',p['title'],p['extent'],f'{p["ms"]:.3f}',f'{p["range_ms"][0]:.3f}–{p["range_ms"][1]:.3f}',p['draws'],str(p['vs_unique'])+'/'+str(p['ps_unique']))for p in pass_summary])
    index+='## Каждый выполненный шейдер\n\n'+table(['Стадия','Программа','Draws','Проходы','SM3 / TEX','Индивидуальные мс'],[(r['stage'],f'[{r["name"]}](shaders/{r["sha256"][:16]}.md)',r['draws'],','.join('P'+str(n)for n in r['pass_draws']),str(r['sm3_instruction_count'])+' / '+str(r['original_texture_instruction_count']),'Не измерены; привязка к pass budget в паспорте')for r in executed])
    index+='## Воспроизведение отчёта и контроль RAM\n\nГенератор tools/build_render_audit.py читает metadata по одной программе потоком, ограничен 128 MiB virtual address space, CPU0–1/nice15; не компилирует и не запускает GPU. Отчёт не копирует тела оригинальных/декомпилированных программ. Фактический пик RAM сохранён в generation-receipt.json.\n\n'
    index+=f'Profile SHA256 `{summary["profile_sha256"]}`; manifest SHA256 `{summary["manifest_sha256"]}`.\n'
    (args.docs/'README.md').write_text(index)
    corpus='# Полный статический корпус\n\nДля каждой уникальной программы приведены архивные имена, стадия, SM3 count и факт выполнения в опорном кадре. Неисполненный shader не получает выдуманное время0мс: его время **не измерено**.\n\n'
    corpus+=table(['SHA256 prefix','Программа','Стадия','SM3 count','В кадре','Дополнительные варианты'],[(k[:16],m['name'],m['stage'],catalog.get(k,{}).get('instruction_count','—'),'[паспорт](shaders/'+k[:16]+'.md)'if k in shader_uses else'Нет; ms неизвестны',','.join(a for a in ('rgb_half_file','chain_half_file','query_counter_file','ubo_override_file')if a in m))for k,m in sorted(manifest.items(),key=lambda x:x[1]['name'])])
    (args.docs/'corpus.md').write_text(corpus)
    resource_text='# Ресурсы, форматы и зависимости\n\n'
    resource_text+=f'В опорном кадре наблюдалось {len(resources)} уникальных ResourceId среди attachments и samplers. Это не полный GPU allocation inventory: vertex/index buffers, staging, cached pipelines, невидимые ассеты и WSI здесь не перечислены. ResourceId действителен для этой генерации/процесса. Поле reads в resources.json означает sampler binding: driver DCE/specialization может удалить fetch; это не аппаратный счёт DRAM reads.\n\n'
    resource_text+='## Render attachments\n\n**Render area не равна гарантированному размеру VkImage.** Один DS может привязываться к 256×256 и 1600×720; это не две разные аллокации. Показаны области операций. Transient scratch и сохранённый scene имеют разные ResourceId; байты allocation/UBWC metadata из этих строк неизвестны.\n\n'
    resource_text+=table(['ResourceId','Формат','Render areas','Attachment в P','Sampler в P','Load/store события'],[(rid,','.join(sorted(set(fmt(a['format'])for a in r['attachments']))),','.join(sorted(set(a['extent']for a in r['attachments']))),','.join('P'+str(a['pass_id'])for a in r['attachments']),','.join('P'+str(n)for n in sorted(set(t['pass_id']for t in r['reads'])))or'не наблюдалось',','.join(LOAD.get(int(a['load']),a['load'])+'/'+STORE.get(int(a['store']),a['store'])for a in r['attachments']))for rid,r in resources.items()if r['attachments']])
    resource_text+='## Все привязанные текстуры\n\n'+table(['ResourceId','Размеры','Форматы','Layers/mips','Passes','Привязок'],[(rid,','.join(sorted(set(t['extent']for t in r['reads']))),','.join(sorted(set(fmt(t['vkformat'])for t in r['reads']))),','.join(sorted(set(t['layers']+'/'+t['mips']for t in r['reads']))),','.join('P'+str(n)for n in sorted(set(t['pass_id']for t in r['reads']))),len(r['reads']))for rid,r in resources.items()if r['reads']])
    resource_text+='''## Модель памяти и трафика

1600×720×4 = 4 608 000 байт = 4.395 MiB на один полный BGRA8/R32 surface.
1024×1024×4 = 4 MiB; 320×176×4 = 225 280 байт = 0.215 MiB.
Полные STORE+LOAD 1600×720 номинально дают 9 216 000 байт = 8.789 MiB.
Это **модель несжатых поверхностей**, а не измеренный трафик DRAM. UBWC,
кэши, GMEM tile coverage, выделение backing memory и packed depth/stencil
меняют реальный трафик. STORE_NONE не означает запись нулей; DONT_CARE не
гарантирует отсутствие любой аппаратной операции. Для packed D24S8 нельзя
выдать stencil-only pass за гарантированные1byte/pixel без owning-driver proof.

BC1/BC4:8 байт на4×4блок; BC2/BC3/BC5:16байт на4×4. Полная цепь mipmaps
обычно добавляет около1/3к базовому уровню, но точная сумма зависит от округления
до блоков и числа уровней. Cubemap умножает storage на6faces. ASTC6×6содержит
128бит на36texels против128бит на16texels уBC3; выигрыш требует контроля
качества, цвета/alpha и времени транскодирования, не автоматического объявления
всех оригинальных текстур ASTC. Runtime ASTC-конверсия не реализована.

## Реальные границы копирования

Между большинством коротких bloom-draws в raw profile есть CopyKind/StretchRect.
Совпадение color ResourceId у соседних passes не делает их независимыми:
следующий shader читает сохранённый результат. Точные source/destination rect,
viewport и фильтр этих copies данный OP MAP не печатает. Поэтому утверждать
«все эти passes можно просто объединить» нельзя. Надо дополнить snapshot/capture
этих полей и проверить, нет ли region/pyramid packing; это пока неизвестно.

## Что можно и нельзя менять

Основные attachments здесь BGRA8_UNORM, R32_SFLOAT и D24_UNORM_S8_UINT.
R32карты содержат encoded depth; менять их наR16ради экономии запрещено
защищённой точностью. A6xтаблица Qualcomm настр.46–49показывает UBWC/fast clear
дляR32FP32вoptimal layout, но не доказывает UBWC конкретного Turnip image.
R8имеет иной профиль UBWCвтаблице: маскаR8не обязана ускориться относительно
RGBA8. Кромеblue вreceiver output естьdepth copy иalpha; stencil задаёт каскадный
приоритет. Упаковка требует полного consumer/dataflow proof и изменения blend,
clear,swizzles вместе, а не одной заменыVkFormat.
'''
    (args.docs/'resources.md').write_text(resource_text)
    kind_names={'0':'Draw','1':'Clear','2':'Copy/StretchRect','3':'QueryBegin','4':'QueryEnd','5':'EventEnd','6':'Readback'}
    operations='# Все операции опорного кадра\n\n'
    operations+='Порядок сохранён. Операции между физическими passes (Copy/Readback/barriers) не получили выдуманное время0мс. Отдельного transfer timestamp в этом профиле нет; они могут входить в общий batch span и синхронизационные промежутки. Query markers не являются автоматически отдельными Vulkan renderpasses.\n\n'
    operations+=table(['Тип','Число'],[(kind_names[k],v)for k,v in sorted(summary['operation_counts'].items())])
    operations+='## Точный порядок\n\n'+table(['Op','Тип','RT0','DS','Elements','PS','GPU мс'],[(n,kind_names[o['kind']],o['RT'].split(',')[0],o['DS'],o['elements'],f'[{short(o["PS"])}](shaders/{key(o["PS"])[:16]}.md)'if o['kind']=='0'else'—','см. общий physical pass; отдельно не измерено')for n,o in sorted(reference['ops'].items())])
    operations+='Исходные texture bindings, source frame и идентичности сохранены в analysis/render-audit-20261130/operations.jsonl. Copy source/destination rect, query object identity и полные blend/stencil параметры OP MAP не сериализует; отсутствие поля не заменяется догадкой.\n'
    (args.docs/'operations.md').write_text(operations)
    memory={k:int(v.split()[0])for k,v in(line.split(':',1)for line in Path('/proc/self/status').read_text().splitlines()if line.startswith(('VmHWM:','VmRSS:','VmSize:')))}
    receipt=dict(seconds=time.monotonic()-started,max_rss_kib=memory['VmHWM'],resident_kib=memory['VmRSS'],virtual_kib=memory['VmSize'],inherited_rusage_maxrss_kib=resource.getrusage(resource.RUSAGE_SELF).ru_maxrss,profile_frames=len(frames),executed_shaders=len(executed),corpus_unique=len(manifest),corpus_entries=entry_count,docs_bytes=sum(p.stat().st_size for p in args.docs.rglob('*.md')),generated_shader_bodies=False)
    (args.output/'generation-receipt.json').write_text(json.dumps(receipt,indent=2)+'\n');print(json.dumps(receipt))

if __name__=='__main__':main()
