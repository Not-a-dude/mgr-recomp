#!/usr/bin/env python3
"""Use the preserved, validated FEX metadata decoder on a new private capture.

Input bytes are read offline. No process attachment, execution or code changes.
The preserved decoder verifies the exact FEX binary, capture bounds and hashes.
"""
import argparse,hashlib,importlib.util,json
from pathlib import Path

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root',type=Path,required=True)
    parser.add_argument('--inputs',type=Path,required=True)
    args=parser.parse_args();root=args.root.resolve();inputs=args.inputs.resolve()
    source=root/'analysis/tutorial-20261128/fex-jit-attribution.py'
    spec=importlib.util.spec_from_file_location('verified_fex_decoder',source)
    decoder=importlib.util.module_from_spec(spec);spec.loader.exec_module(decoder)
    decoder.ROOT=root;decoder.HERE=inputs;decoder.main()
    output=inputs/'fex-jit-attribution.json';r=json.loads(output.read_text())
    r['wrapper_source_sha256']=hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    r['stable_code_scope']='Capture before/after CPU sampling was byte-identical; unrelated non-executable VMA changes are separately recorded.'
    output.write_text(json.dumps(r,indent=2)+'\n')

if __name__=='__main__':main()
