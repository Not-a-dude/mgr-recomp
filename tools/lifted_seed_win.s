// Preserve the instructions' original register and flag side effects.
.text
.globl _mgr_GetBlockSize
_mgr_GetBlockSize:
  pushfl
  pushl %edx
  pushl 12(%esp)
  calll _lift_GetBlockSize
  leal 4(%esp), %esp
  movl %edx, %ecx
  popl %edx
  popfl
  retl

.macro query name
.globl _mgr_\name
_mgr_\name:
  pushfl
  pushl %ecx
  pushl %edx
  calll _lift_\name
  popl %edx
  popl %ecx
  popfl
  retl
.endm

query GetNumPools
query GetMaxPools
