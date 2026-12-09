#!/usr/bin/env python3
"""Compile the bridge's actual trap hash and stress stable indices/collisions."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
os.sched_setaffinity(0, sorted(os.sched_getaffinity(0))[:2])
source = (ROOT / 'runtime/arm64/wine_game_bridge.c').read_text()
begin = source.index('typedef struct { uint32_t pc; uint8_t original,active; } Trap;')
end = source.index('static uintptr_t lock;', begin)
algorithm = source[begin:end]
tests = r'''
int main(void) {
 /* Adversarial same-bucket keys exercise probing, including wraparound. */
 unsigned inserted=0;
 for(uint32_t pc=1; inserted<12; ++pc) {
  if(trap_hash_slot(pc)!=TRAP_HASH_CAPACITY-2) continue;
  unsigned slot=trap_hash_slot(pc);
  traps[trap_count]=(Trap){pc,0x90,1};trap_hash[slot]=++trap_count;
  ++inserted;
  /* Clear just for bucket discovery, then rebuild collision cluster. */
  memset(trap_hash,0,sizeof(trap_hash));
 }
 for(unsigned i=0;i<trap_count;++i) {
  unsigned slot=trap_hash_slot(traps[i].pc);trap_hash[slot]=i+1;
 }
 assert(trap_hash[0]); /* collision cluster wrapped around */
 while(trap_count<65536) {
  uint32_t pc=0x400000u+trap_count*16u;
  unsigned slot=trap_hash_slot(pc);
  if(trap_hash[slot]) pc^=0x80000000u;
  slot=trap_hash_slot(pc);assert(!trap_hash[slot]);
  traps[trap_count]=(Trap){pc,0x90,1};trap_hash[slot]=++trap_count;
 }
 for(unsigned i=0;i<trap_count;++i) {
  unsigned slot=trap_hash_slot(traps[i].pc);assert(trap_hash[slot]==i+1);
  traps[i].active=0;
  assert(trap_hash_slot(traps[i].pc)==slot);
  assert(!traps[trap_hash[slot]-1].active);
 }
 /* Full hash is unreachable at 50% load, but a corrupt/full map must terminate. */
 for(unsigned i=0;i<TRAP_HASH_CAPACITY;++i) trap_hash[i]=1;
 assert(trap_hash_slot(traps[0].pc)==(TRAP_HASH_CAPACITY-2));
 assert(trap_hash_slot(0xdeadbeefu)==TRAP_HASH_CAPACITY);
 puts("trap hash: collisions, wraparound, 65536 stable inactive indices and full-table termination passed");
}
'''
with tempfile.TemporaryDirectory(dir=ROOT / 'analysis/arm64', prefix='trap-hash-') as temp:
    work = Path(temp)
    cfile = work / 'test.c'
    cfile.write_text('#include <stdint.h>\n#include <assert.h>\n#include <string.h>\n#include <stdio.h>\n'
                     + algorithm + tests)
    binary = work / 'test'
    subprocess.run(['clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(cfile), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
