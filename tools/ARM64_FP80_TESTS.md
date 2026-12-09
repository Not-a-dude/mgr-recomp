# Extended80 verification

Run from the project root. These checks use Berkeley SoftFloat source, not game
files. Obtain the source with the pinned download option below, or replace
`--download` with `--softfloat-source /path/to/SoftFloat-3e`. The builder records
the upstream URL, archive checksum and license beside each output archive.
Run commands sequentially to keep one compiler process active at a time.

```sh
taskset -c 0,1 nice -n 15 ionice -c 3 python tools/arm64_fp80_build.py --download --target native --output-dir analysis/fp80-native
taskset -c 0,1 nice -n 15 ionice -c 3 python tools/arm64_fp80_build.py --download --target aarch64-linux-gnu --output-dir analysis/fp80-aarch64
taskset -c 0,1 nice -n 15 ionice -c 3 clang++ -std=c++17 -O1 tools/arm64_fp80_smoke.cpp analysis/fp80-native/libmgr-softfloat80.a -lquadmath -lm -o analysis/fp80-native/smoke
taskset -c 0,1 nice -n 15 ionice -c 3 analysis/fp80-native/smoke
taskset -c 0,1 nice -n 15 ionice -c 3 clang++ --target=aarch64-linux-gnu --sysroot=/usr/aarch64-linux-gnu -fuse-ld=lld -static -std=c++17 -O1 tools/arm64_fp80_smoke.cpp analysis/fp80-aarch64/libmgr-softfloat80.a -lm -o analysis/fp80-aarch64/smoke
taskset -c 0,1 nice -n 15 ionice -c 3 qemu-aarch64-static analysis/fp80-aarch64/smoke
taskset -c 0,1 nice -n 15 ionice -c 3 clang++ -std=c++17 -O1 tools/arm64_fp80_math_smoke.cpp analysis/fp80-native/libmgr-softfloat80.a -lquadmath -lm -o analysis/fp80-native/math-smoke
taskset -c 0,1 nice -n 15 ionice -c 3 analysis/fp80-native/math-smoke
taskset -c 0,1 nice -n 15 ionice -c 3 clang++ --target=aarch64-linux-gnu --sysroot=/usr/aarch64-linux-gnu -fuse-ld=lld -static -std=c++17 -O1 tools/arm64_fp80_math_smoke.cpp analysis/fp80-aarch64/libmgr-softfloat80.a -lm -o analysis/fp80-aarch64/math-smoke
taskset -c 0,1 nice -n 15 ionice -c 3 qemu-aarch64-static analysis/fp80-aarch64/math-smoke
```

The arithmetic smoke compares 540 cases against native x87 on x86-64, covering
24/53/64-bit precision and all rounding modes. Its portable hash must match the
AArch64 run (`15883db2899e5db4`). The math smoke checks extended-range inputs,
atan within four extended80 ulps, NaNs and guest exception flags. Transcendental
results use binary128 libm and are not guaranteed bit-identical to x87.

LLVM IR legalization is a separate step:

```sh
taskset -c 0,1 nice -n 15 ionice -c 3 analysis/fp80-aarch64/arm64-fp80-legalize input.bc output.bc
```
