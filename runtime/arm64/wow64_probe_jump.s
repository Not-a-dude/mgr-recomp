// ARM64 Windows ABI-only continuation buffer. No C++ frames or nested FEX run.
// The buffer belongs to this thread's active native VEH invocation.
.text
.p2align 2
.globl probe_setjmp
probe_setjmp:
 stp x19, x20, [x0, #0]
 stp x21, x22, [x0, #16]
 stp x23, x24, [x0, #32]
 stp x25, x26, [x0, #48]
 stp x27, x28, [x0, #64]
 stp x29, x30, [x0, #80]
 mov x1, sp
 stp x1, x18, [x0, #96]
 stp d8, d9, [x0, #112]
 stp d10, d11, [x0, #128]
 stp d12, d13, [x0, #144]
 stp d14, d15, [x0, #160]
 mov w0, #0
 ret

.p2align 2
.globl probe_longjmp
probe_longjmp:
 ldp x19, x20, [x0, #0]
 ldp x21, x22, [x0, #16]
 ldp x23, x24, [x0, #32]
 ldp x25, x26, [x0, #48]
 ldp x27, x28, [x0, #64]
 ldp x29, x30, [x0, #80]
 ldp x2, x18, [x0, #96]
 ldp d8, d9, [x0, #112]
 ldp d10, d11, [x0, #128]
 ldp d12, d13, [x0, #144]
 ldp d14, d15, [x0, #160]
 mov sp, x2
 cmp w1, #0
 csinc w0, w1, wzr, ne
 ret
