# Vyb CUDA / NVPTX Device Backend

**Status:** Implemented (issue #198) — device lowering + device intrinsics ship behind the
`--kernel` CLI flag. Host-side launch runs through the CUDA driver API via the `freedom`
FFI. Follow-ons: issue #199 (launch argument packing), issue #203 (fp16/bf16 + GGUF q4_0
dequant on device).

**Not authoritative:** this is a design/reference note. The authoritative user-facing
reference is the Programmer's Guide and generated pages under `docs/refman/`. Cross-check
behaviour against `build/vyb`, not this doc.

---

## Overview

Vyb can compile a module as **pure NVPTX device code** and lower it to a PTX artifact that
runs on an NVIDIA GPU. The support is two halves:

1. **Device half (compiler):** `--kernel` lowers a Vyb module to LLVM IR with the
   `nvptx64-nvidia-cuda` target and emits PTX via the in-process NVPTX backend. Device
   code is value/data-parallel only — it has **no host runtime**: no strings, no heap, no
   call-stack, no channel machinery, no ledger/crypto runtime.
2. **Host half (Vyb source):** a hand-written Vyb program uses the CUDA **driver API**
   (not the runtime API) through `freedom` `extern "C"` blocks to load the `.ptx`, launch a
   kernel, and copy results back. No C host is generated; the host is ordinary Vyb source.

```
  fixtures/kernel/*.vyb                      fixtures/cuda/*.ptx   (emitted artifacts)
        |  vyb --kernel ... --ptx out.ptx          |
        v                                          v
   NVPTX IR -> PTX  ----------------------->  cuModuleLoadData / cuLaunchKernel
                                                 (from a Vyb main via freedom FFI)
```

## Build & usage (device half)

```
vyb --kernel axpy.vyb                    # lower as NVPTX, writes axpy.ptx
vyb --kernel axpy_buf.vyb --ptx out.ptx  # explicit output path
vyb --kernel k.vyb --gpu sm_90           # arch override (flag, or $VYB_KERNEL_GPU env)
```

- `--kernel` sets `g_kernel_mode` (main.cpp), which is what makes codegen choose the
  NVPTX triple and suppress the host-runtime `__vyb_*` intrinsic externs.
- GPU arch resolution: `--gpu sm_90` (CLI flag, overrides env), else `$VYB_KERNEL_GPU`, else
  `sm_86` (the P0 feasibility-probe target, RTX-3090 class). Used for both NVPTX lowering and
  the `ptxas` assembly check.
- **1.0 arch baseline**: officially supported compute capabilities are **sm_80–sm_90**
  (Ampere A100/A30/RTX 3xxx, Ada L4/L40/RTX 4xxx, Hopper H100). The default target is
  `sm_86` (RTX 3090, the repo's primary silicon) and that is the **primary** capability —
  everything is validated against it on silicon; other arches in the range are validated at
  the `ptxas` acceptance-gate level (portability gate, no on-GPU execution per arch). Older
  `sm_75` et al. are out of the 1.0 support range.
- PTX defaults to `<source-base>.ptx` next to the input, or `--ptx <path>`.

## Device intrinsics

Available only under kernel mode. The semantic layer treats them as builtins
(`kernelIntrinsicReturnType`, semantic.cpp) so they need no symbol resolution; codegen
lowers them directly (`emitKernelIntrinsic`, cgen_expr.cpp).

Thread / block / grid / lane reads — lower to `llvm.nvvm.read.ptx.sreg.*` (i32, zext to
`Int`):

```
tid_x tid_y tid_z        # thread index within block
blk_x blk_y blk_z        # block index within grid
dim_x dim_y dim_z        # block dimensions (blockDim)
grid_x grid_y            # grid dimensions (gridDim)
lane_id warp_size        # warp lane / warp size
```

Block barrier:

```
kernel_barrier            # bar.sync 0  -> llvm.nvvm.barrier0
```

Device-global load/store — the address is a Vyb `Int` (i64) buffer address, lowered to a
pointer in **addrspace(1)** (global memory):

```
ld_f64 ld_f32 ld_i64 ld_i32 ld_i16 ld_u16 ld_i8 ld_u8   # -> Int/Float/CInt/Int16/... as typed
st_f64 st_f32 st_i64 st_i32 st_i16 st_u16 st_i8 st_u8
```

Wide-from-narrow float loads (fp16 / bf16) widen halves to `Float` (f64); stores narrow
back:

```
ld_f16  ld_bf16
st_f16  st_bf16
```

GGUF q4_0 dequant — a block at `addr` holds `[f16 d][32 x 4-bit signed]`; value(i) =
(nibble−8)·d. This is the 4-bit weight path that makes a ~2.2 GB packed 4B model runnable
without an fp16 mirror:

```
deq_q4_0(addr<Int>, idx<Int>)<Float>
```

Shared memory — a module-wide addrspace(3) buffer (`__vyb_kernel_shared`, 32 KB = 4096
f64; static shared cap is 48 KB on sm_86). Caller bounds-checks:

```
ld_shared_f64(off<Int>)<Float>
st_shared_f64(off<Int>, v<Float>)
```

Static shared size — `--kernel-shared <bytes>` (or `$VYB_KERNEL_SHARED_BYTES`) resizes the
module-wide `__vyb_kernel_shared` buffer (default 32768, rounded to 16-byte alignment). Use it
when a kernel needs more than 32 KB (up to the 48 KB static cap) or less, to raise occupancy.
VybForge's Ridge kernels use 8192–45056 (see VybForge `native/tools/build_ridge_kernels.sh`).

Native-width, bit-level, warp and tensor-core intrinsics (cgen_expr_kernel.cpp; return types
from `kernelIntrinsicReturnType`). Each family has a GPU test under `test/kernel/` checked
against a CUDA C reference:

```
# f32 / packed loads and stores (global, shared; vector forms are single v2/v4 instructions)
ld_f32n st_f32n ld_u32 st_u32 ld_v2_u32 ld_v4_u32 ld_v4_f32
ld_stream_u32                              # evict-first global load for aligned streaming data
ld_shared_f32 st_shared_f32 ld_shared_u32 st_shared_u32 ld_shared_u16 st_shared_u16
ld_shared_v2_u32 ld_shared_v4_u32 st_shared_v4_u32
ldg_u32 ldg_v2_u32 ldg_v4_u32 ldg_v4_f32     # guaranteed single ld.global.nc(.v2/.v4)
# bit casts and half packing
f32_bits f32_from_bits f64_bits f64_from_bits # register bitcasts (no memory round trip)
h2_pack h_bits h_lo h_hi
# f32 / f64 math
fma_f32 fma_f64 ex2_f32 rsqrt_f32 (approx.ftz) sqrt_f32 (rn) max_f32 min_f32
# warp shuffles and reductions
shfl_{xor,down,up,idx}_{f32,f64,u32,i64}  warp_sum_f32 warp_max_f32 warp_sum_i32
# int8 dot products / q8_1 quantisation
dp4a_s32 dp4a_us32 dp4a_sgn_s32 pack_s8x4 sat_s8 rni_f32 bytemask4 vsub4 (emulated)
# tensor cores and async copies (sm_80+)
mma_16816 (f16 -> f32)  mma_16816_s8 mma_16832_s8 (s8 -> s32)
cp_async_16 cp_async_commit cp_async_wait
prefetch_l2
```

A `Void` helper called from device code gets a device-function twin, so a helper that calls
`kernel_barrier()` no longer loops forever.

Global atomics (monotonic) — for KV-cache writes / reductions:

```
atomic_add_f64(addr<Int>, v<Float>)<Float>
atomic_add_i32(addr<Int>, v<CInt>)<CInt>
atomic_add_f32(addr<Int>, v<Float32>)<Float32>
atomic_add_i64(addr<Int>, v<Int>)<Int>       atomic_xor_i64(addr<Int>, v<Int>)<Int>
atomic_or_u32 / atomic_and_u32 / atomic_xor_u32(addr<Int>, v<UInt32>)<UInt32>
atomic_max_i32(addr<Int>, v<CInt>)<CInt>
```

Each returns the old value; an unused result lets ptxas emit the `red.global` form.
Bit counting and warp vote (`test/kernel/test_atomics_bits.vyb`, checked by `check_atomics_bits.py`):

```
popc_u32(x<UInt32>)<Int>    ctz_u32(x<UInt32>)<Int>     # ctz_u32(0) == 32
ballot_u32(pred)<UInt32>    # vote.sync.ballot.b32, full mask: every lane must reach it
```

### No host libm in device code (issue #256)

The device module links no libm, so the host math builtins are **rejected** in
`--kernel` mode instead of being emitted as unresolved `.extern .func` calls:

```
exp, sin, cos, tan, log, log2, log10, sqrt, floor, ceil, round, pow
Float abs   # lowers to a fabs libm call
```

Each use is a location-bearing codegen error and the kernel is not emitted (the
`--kernel` driver refuses to write a PTX whose codegen reported errors). Use
pure-arithmetic device math instead — see VybForge `native/kernels/vmath.vyb`
(`vexp`/`vsin`/`vcos` polynomial/Newton forms) — or supply your own device
function. Integer `abs`, `min`/`max` and the arithmetic operators are unaffected
(they lower to plain arithmetic / `select`).

### Kernel-local arrays (register scratch)

A fixed array declared inside a kernel (`s<[Float32; 16]> = [0.0, ...]`) lives in an `alloca`.
When every index is a constant after unrolling (constant-bound `for (r in 0..15)` loops are
fully unrolled at `-O2`), SROA promotes it to registers and the PTX has no `.local` frame
(`test/kernel/test_local_array.vyb`). An f64 literal bound to a `[Float32; N]` is cast
element-wise. A runtime (non-unrollable) index keeps the array in local memory, so check the
PTX for `.local` when it matters.

Any codegen error in `--kernel` mode is fatal: the driver exits non-zero and writes no PTX
(`test/kernel/kernel_codegen_error_reject.vyb`).

## Kernel vs. helper functions

How a function lowers determines whether it is launchable:

- A **Void-returning top-level function** in kernel mode carries the `nvvm.kernel`
  attribute and the `PTX_Kernel` calling convention (cgen_decl.cpp), so NVPTX emits it as
  a PTX **`.entry`** — that is what makes `cuLaunchKernel` able to run it.
- A **value-returning top-level function** stays a `.visible .func` device helper
  (callable from kernels, not launchable on its own).

**Helper inlining.** Kernel-mode functions do not carry the host's `noinline`
attribute (the host keeps it so stack traces stay complete). The -O2 inliner
therefore inlines small device helpers into the kernels that call them, the same as
for a CUDA C `__device__` function. Before this change, every helper call was a real
PTX `call` with parameter marshalling, so hot kernels had to inline their helpers by
hand. `@inline` forces a helper to be inlined and `@noinline` keeps it as a `.func`
(see the Programmer's Guide, §3.4). After optimization the compiler prints how many
calls to device functions remain:

```
Kernel helper calls: 2 before optimization, 0 after inlining
```

Regression tests: `test/kernel/test_inline_helpers.vyb` (default inlining) and
`test/kernel/test_noinline_helper.vyb` (`@noinline`).

All kernel parameters cross the FFI as 8-byte typed values — `Int` buffer addresses, `Int`
counts, `Float` scalars — so the host packs `kernelParams` purely from 64-bit values with
no device staging buffer.

## NVPTX lowering notes

- **No DWARF debug info.** printf-style debug is unavailable on the GPU, and LLVM's NVPTX
  backend emits debug sections whose `labels1 − labels2` expressions require PTX ISA ≥ 7.5
  while it still tags the module `.version 7.1` — `ptxas` rejects that. Debug hooks are
  null-guarded so skipping debug init is safe.
- **No `__vyb_*` externs.** A kernel is pure device code; any reference left to host
  machinery is a bug that must surface (see gate below) rather than choke NVPTX.

## Acceptance gates (compile-time)

- **Host-runtime-free check:** every `__vyb_*` symbol that is a *declaration* (no body) is
  a forbidden reference to host machinery; the module is rejected with the symbol list.
- **P2.4 — symbol presence:** every emitted device function must survive into the PTX
  text result, and there must be at least one. Catches silently-optimized-away or
  mis-named kernels so a host-side launch can't miss its target.
- **P2.2 — ptxas validation:** if `ptxas` is on PATH, the emitted PTX is assembled with
  `--gpu-name=<arch>`; a ptxas rejection is a hard failure, absence of ptxas is a warning.

## Host launch pattern (freedom FFI)

The reference launcher is `fixtures/cuda/launch_fill.vyb`:

1. `cuInit`, `cuDeviceGetCount`/`cuDeviceGet`, `cuCtxCreate_v2`.
2. Read the `.ptx` file (e.g. `fixtures/cuda/fill_kernel.ptx`).
3. `cuModuleLoadData`, `cuModuleGetFunction` (by kernel name).
4. `cuMemAlloc_v2` for device buffers.
5. `cuLaunchKernel`, `cuCtxSynchronize`.
6. `cuMemcpyDtoH_v2` to read results back, then `cuMemFree_v2`.

### The launch-argument pitfall (issue #199)

`cuLaunchKernel`'s `kernelParams` is a `void*[]` whose element *i* points to the buffer
holding argument *i*'s **value**. It is easy to pack it one level short (passing `&slot`
as the array base); then the driver reads `slot`'s content as a *host* pointer and
dereferences a *device* address, SIGSEGVing inside libcuda. The correct pattern:

```
slot<loc<CVoid>> = from<loc<CVoid>>(dptr)   # buffer holding arg0's VALUE
sel<loc<loc<CVoid>>> = loc(slot)             # &slot
pp<loc<CVoid>> = from<loc<CVoid>>(addr(sel)) # pp holds &slot
cuLaunchKernel(hf, ..., loc(pp), ...)        # *kernelParams == &slot
```

### Kernel arity and the argument buffer (issue #476)

`cuLaunchKernel` takes exactly **one** argument — `kernelParams`, the `void*[]` above —
so a kernel's arity is not part of the launch surface at all. What used to cap it at
four scalars was the *shim*: `cuda_launch4`/`cuda_launch4i` pack a fixed `void* params[4]`,
and the pair exists because the last argument's SysV register class has to match the Vyb
declaration (`double` → XMM0 vs `int64` → RDI). A kernel needing a fifth scalar, or a
pointer to a constant table, had nowhere to put it.

The caller can now build `kernelParams` itself:

* **`addr(x)` names the storage of any lvalue.** For a scalar / array / struct / element /
  field it is the address of the storage; for a `String` it is the byte buffer (the same
  `char*` a `CString` parameter receives), so a whole String moves in *one*
  `cuMemcpyHtoD` instead of one 8-byte copy per element; for a `loc<T>`/pointer binding it
  is the pointer it holds (the historic meaning, e.g. a `CUfunction` handle).
* **`cuda_launch_n(f, gx, gy, gz, bx, by, bz, kernelParams, nargs)`** (compiler-provided,
  like the `cuda_launch4*` pair) passes that array straight through. No arity cap, no
  register-class variants: each 8-byte cell already holds the bits the kernel expects
  (an Int value, or an f64's bit pattern), so the *caller* decides an argument's class by
  what it puts in the cell.

```
outD<Int> = 0 ; cuMemAlloc_v2(loc(outD), 8)
ka<Int> = 10 ; kn<Int> = 2 ; kz<Int> = 3 ; kalpha<Float> = 1.5
params<[Int; 5]> = [addr(outD), addr(ka), addr(kn), addr(kz), addr(kalpha)]
cuda_launch_n(from<loc<CVoid>>(addr(hf)), 1,1,1, 1,1,1, addr(params), 5)
```

`test/ffi/test_cuda_launch_n.vyb` runs exactly this against `fixtures/kernel/launch5.vyb`
(five parameters, four Int cells plus an f64 cell) and verifies the value on silicon;
`test/ffi/test_addr_of_buffer.vyb` covers the `addr()` semantics without a GPU.

### `cuda_launch_args`: the compiler packs kernelParams

The hand-built array above still costs one cell and one `params[i] = addr(...)` line per
argument. **`cuda_launch_args(f, gx, gy, gz, bx, by, bz, a0, ..., an)`** (compiler-provided, in a
`freedom` block) does that packing itself. Each argument is evaluated and stored in its own cell
at its own width, and the cells' addresses go to `cuda_launch_n`. It returns the `CUresult` as
`CInt`.

```
rc<CInt> = cuda_launch_args(hf, 1, 1, 1, 1, 1, 1, outD, ka, ka - 8, kz, kalpha)
```

* `f` is the `loc<CVoid>` from `cuModuleGetFunction`, or its `Int` value.
* The six dimensions must be integers.
* The arguments must be scalars: `Int`/`Float`/`Bool` (8, 8 and 1 bytes), the C and fixed-width
  aliases at their own width (`CInt`, `UInt32` and `Float32` are 4 bytes), or a `loc<T>`. Pass a
  device buffer by its `Int` address. A Vyb kernel's `Int`/`Float` parameters are 8 bytes, so
  widen narrower values with `as Int` first.
* A non-scalar argument such as a `String` is a compile error.
* JIT only, like `cuda_launch_n`.

`test/ffi/test_cuda_launch_args.vyb` launches `launch5` this way. The `_requires_freedom`,
`_rejects_string` and `_arity` tests cover the diagnostics without a GPU.

## Security note

Kernels are pure value/data-parallel compute. Only integer buffer addresses and raw typed
data cross the FFI to the device; the runtime never stages key/seed material on the GPU.
Any crypto/ledger integration stays host-side.

## Fixtures

| File | Role |
|------|------|
| `fixtures/kernel/axpy.vyb` | Pure-device, zero-runtime scalar sample (no `main`) |
| `fixtures/kernel/axpy_buf.vyb` | Launchable Void 1-D axpy over a flattened buffer |
| `fixtures/kernel/matmul.vyb` | Register-tiled 4x4 tile matmul, no shared memory |
| `fixtures/kernel/p203_verify.vyb` | deq_q4_0 + fp16/bf16 loads on device |
| `fixtures/kernel/launch5.vyb` | Five parameters (four `Int` + one f64) — the arity the fixed-arity launchers cannot pack |
| `fixtures/cuda/launch5.ptx` | Emitted PTX for `launch5.vyb`, loaded by `test/ffi/test_cuda_launch_n.vyb` |
| `fixtures/cuda/launch_fill.vyb` | Host driver-API launcher (reads `fill_kernel.ptx`, expects 42) |
| `fixtures/cuda/*.ptx` | Emitted PTX artifacts |
| `fixtures/cuda/*.vyb.ll` | Generated LLVM IR |


`funnel_shr_u32(low, high, shift)` extracts a 32-bit window from
two words held in registers. The low word comes first and the
shift is taken modulo 32. A zero shift returns the low word.
