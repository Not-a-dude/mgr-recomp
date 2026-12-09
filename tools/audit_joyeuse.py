import hashlib,json,pathlib,re,os
home=pathlib.Path.home();steam=home/'.local/share/Steam';root=home/'mgr-aot';name='METAL GEAR RISING REVENGEANCE.exe'
result={'files':{},'game_processes':[],'steam_options':[]}
for label,path in [('installed_exe',steam/'steamapps/common/METAL GEAR RISING REVENGEANCE'/name),('private_exe',root/'game'/name),('cpu_wrapper',root/'bin/mgr_wow64_game_aot.dll'),('cpu_library',root/'lib/wine/aarch64-unix/mgr_wine_game.so')]:
 if path.is_file():
  h=hashlib.sha256()
  with path.open('rb') as f:
   while chunk:=f.read(4*1024*1024):h.update(chunk)
  result['files'][label]={'path':str(path),'size':path.stat().st_size,'sha256':h.hexdigest(),'symlink':path.is_symlink()}
for item in pathlib.Path('/proc').iterdir():
 if not item.name.isdigit():continue
 try: comm=(item/'comm').read_text().strip()
 except OSError:continue
 if 'metal gear' in comm.lower():result['game_processes'].append({'pid':int(item.name),'comm':comm})
def vdf(text):
 tokens=re.findall(r'"((?:\\.|[^"\\])*)"|([{}])',text); stack=[{}];key=None
 for string,brace in tokens:
  if brace=='{':
   node={};stack[-1][key]=node;stack.append(node);key=None
  elif brace=='}':stack.pop();key=None
  elif key is None:key=string
  else:stack[-1][key]=string;key=None
 return stack[0]
def apps(tree,path=()):
 if not isinstance(tree,dict):return
 for key,val in tree.items():
  if key=='235460' and isinstance(val,dict):result['steam_options'].append({'tree':'/'.join(path+(key,)),'LaunchOptions':val.get('LaunchOptions'), 'LastPlayed':val.get('LastPlayed')})
  elif isinstance(val,dict):apps(val,path+(key,))
for p in (steam/'userdata').glob('*/config/localconfig.vdf'):
 try:apps(vdf(p.read_text()))
 except Exception as exc:result.setdefault('parse_errors',[]).append(type(exc).__name__)
p=steam/'steamapps/appmanifest_235460.acf'
if p.exists():
 a=vdf(p.read_text()).get('AppState',{});result['appmanifest']={k:a.get(k) for k in ['appid','StateFlags','buildid','LastUpdated','UpdateResult','BytesToDownload','BytesDownloaded']}
for label,p in [('private',root/'compatdata/pfx/system.reg'),('installed',steam/'steamapps/compatdata/235460/pfx/system.reg')]:
 if p.exists():
  t=p.read_text();m=re.search(r'\[Software\\\\Microsoft\\\\Wow64\\\\x86\][^\n]*\n(.*?)(?=\n\[|\Z)',t,re.S)
  if m:
   d=re.search(r'^@="([^"]*)"',m[1],re.M);result[label+'_cpu_backend']=d[1] if d else None
print(json.dumps(result,indent=2))
