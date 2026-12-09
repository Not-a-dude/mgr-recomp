#!/usr/bin/env python3
"""Phone-only private Debian ARM64 shader tools; never installs packages."""
import argparse,hashlib,json,lzma,os
from pathlib import Path
import shutil,subprocess,urllib.request

def main():
    assert os.uname().machine=='aarch64'
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--packages',type=Path,help='Pre-fetched packages and native-tool-packages.json')
    args=parser.parse_args()
    os.sched_setaffinity(0,{0,1});os.nice(15)
    root=Path.home()/'mgr-aot/tools/native-shader-tools'
    root.mkdir(exist_ok=True)
    assert shutil.disk_usage(root).free>3*1024**3
    wanted={'glslang-tools','spirv-tools'};found=[]
    url='https://deb.debian.org/debian/dists/trixie/main/binary-arm64/Packages.xz'
    if args.packages:
        metadata=json.loads((args.packages/'native-tool-packages.json').read_text())
        assert metadata['metadata_url']==url
        found=metadata['packages'];wanted-={r['Package']for r in found}
    else:
        with urllib.request.urlopen(url,timeout=30) as response,lzma.LZMAFile(response) as stream:
            fields={}
            for raw in stream:
                line=raw.decode()
                if not line.strip():
                    if fields.get('Package') in wanted:
                        found.append(fields);wanted.remove(fields['Package'])
                        if not wanted:break
                    fields={}
                elif line[0].isspace():continue
                elif ': 'in line:
                    k,v=line.split(': ',1);fields[k]=v.rstrip()
    assert not wanted,wanted
    receipts=[]
    for fields in found:
        if args.packages:
            package=args.packages/(fields['Package']+'_arm64.deb')
        else:
            package=root/Path(fields['Filename']).name
            with urllib.request.urlopen('https://deb.debian.org/debian/'+fields['Filename'],timeout=30) as response,package.open('wb') as output:
                shutil.copyfileobj(response,output)
        with package.open('rb') as f:actual=hashlib.file_digest(f,'sha256').hexdigest()
        assert actual==fields['SHA256']
        # Read the ordinary Unix ar container; extract only its data archive.
        with package.open('rb') as f:
            assert f.read(8)==b'!<arch>\n'
            while header:=f.read(60):
                assert len(header)==60 and header[58:]==b'`\n'
                name=header[:16].decode().strip().rstrip('/');length=int(header[48:58])
                data=f.read(length)
                if length%2:f.read(1)
                if name.startswith('data.tar.'):
                    compression={'xz':'--xz','gz':'--gzip','zst':'--zstd'}[name.rsplit('.',1)[1]]
                    subprocess.run(['tar',compression,'--no-same-owner','-xf','-','-C',str(root)],input=data,check=True)
                    break
            else:raise RuntimeError('No package data archive')
        receipts.append(dict(package=fields['Package'],version=fields['Version'],filename=fields['Filename'],sha256=actual))
    (root/'provenance.json').write_text(json.dumps(dict(metadata_url=url,packages=receipts,private_root=str(root)),indent=2)+'\n')
    for name in ['glslangValidator','spirv-val','spirv-dis','spirv-as','spirv-opt']:
        p=root/'usr/bin'/name;assert p.exists()
        version=subprocess.check_output([str(p),'--version'],text=True,stderr=subprocess.STDOUT)
        print(version.splitlines()[0],flush=True)
    print('Private shader tools ready',root)

if __name__=='__main__':main()
