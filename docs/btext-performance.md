# btext performance: audit, changes and measurements

Target set for this round: Qwen2.5-7B-Instruct Q4_K_M at ≥ 7 tokens/s on an i5-7200U (2 cores / 4 threads,
AVX2, 8 GB RAM, Windows 10). **That target is not reachable on that hardware, and nothing in this
repository claims it is.** Section 6 shows why and what was actually measured.

## 1. Audit: what was slow, and what was not a bug

"The engine reads the whole 4.4 GB for every word" is **inherent to a dense transformer**: every token
multiplies by every weight. It is not a bug and no software can avoid it. What matters is *where those bytes
come from* (disk, OS cache, RAM) and *how fast they are consumed*. Profiling found these real problems:

| # | Finding | Evidence |
|---|---|---|
| 1 | `stream` mode copied every 4 MiB block out of the OS page cache with `read()` and spawned a thread per block | 28-layer extrapolation 8.4 s/word at 4 threads on the CI runner; no thread scaling |
| 2 | K-quant (Q4_K/Q6_K) math was scalar: dequantize a row to f32, then a float dot | 1.5B file: 1.7 s/word single thread |
| 3 | **dtype bug**: `tensor_f32 + 0.000001` wraps the number as f64, so after the first RMSNorm every activation was f64 for the rest of the model, doubling traffic and blocking any f32 fast path | found by tracing dtypes layer by layer (`tests/btext_fast_test.b` now asserts f32 stays f32) |
| 4 | per-head RoPE/attention ran as hundreds of interpreter operations per layer, KV cache rebuilt with concatenations | ≈16 of ≈19.5 ms per layer was interpreter overhead, only ≈3 ms was matmul (measured) |
| 5 | numba is single-threaded until `nd_set_threads` is called; the app never called it | `nd_get_threads()` returned 1 |
| 6 | prompt processing costs the same per token as generation; the default chat template is ≈20–40 tokens before the user's words | the reported 140 s first reply is dominated by this, then 2–3 generated tokens |

Split GGUF files, the tensor index and range reads were audited and are correct: tensors are located once
(`gguf_open` builds a name→{file, offset} table) and are never searched for again.

## 2. What changed

| File | Change |
|---|---|
| `bantu-src/compiler/src/quant_native.hpp` | Q4_K/Q6_K integer dot kernels (llama.cpp-style int8 activations, 256-blocks); **AVX2** kernels for Q4_K, Q6_K, Q4_0, Q8_0 with run-time CPU detection (`qt_simd()`, scalar fallback, `qt_set_simd(false)` to force it); `MappedFile` (mmap / `MapViewOfFile`); `qt_raw_load(..., mapped)`; **`qt_attention`** (RoPE + KV append + causal GQA attention in one native call) with a preallocated, in-place-growing **`KVCache`**; `qt_sysinfo` (free RAM/cores); `qt_stream_stats` (disk wait vs compute); shared `matmulRows` for stream and mapped paths |
| `btext/llm.b` | native attention fast path (inference, f32); `_like()` fixes the f64-promotion bug; `cache_truncate` for native caches; `rhead` (mapped tied head) |
| `btext/ooc.b` | `load_gguf_mapped` (new), `_MappedLinear/_MappedEmbedding`; stream and mapped share one loader |
| `btext/app.b` | picks `mapped` / `stream` from **free RAM**, uses all cores, prints prompt tokens, time to first word, words/s and (streaming) disk-wait vs compute after every reply; `BTEXT_SYSTEM` for a shorter system prompt |
| `tests/btext_fast_test.b` | 24 checks: SIMD ≡ scalar bit-for-bit, mapped ≡ streamed ≡ copied, native attention vs the Bantu implementation (rel. error 3e-7), KV cache growth/truncate/contiguity, f32 stays f32, diagnostics |
| `tools/bench_7b_shape.b`, `tools/gen_7b_shape_gguf.py`, `.github/workflows/btext-bench.yml` | reproducible benchmark with real Qwen2.5-7B layer shapes |

## 3. New weight-access architecture

`mapped` mode: the GGUF file (all shards) is memory-mapped; each matrix is a pointer into the mapping
(`qt_raw_load(..., true)`). There is **no copy and no private weight memory**: the weights are the OS file cache,
read in on first touch, kept while they fit, evicted by the OS under pressure. The app only selects it when the
file fits in ≈85 % of free RAM (otherwise `stream`, because a mapping larger than RAM thrashes).
Measured private memory for a 1.2 GB 7B-shaped file: **26 MB anonymous RAM**, 939 MB file-backed.
`stream` mode (weights read block-by-block, optional `O_DIRECT` on Linux) remains for models bigger than RAM.

## 4. SIMD and quantization

Q4_K: weight rows are unpacked once to int8, then `maddubs`/`madd` against int8 activations with per-sub-block
scales and mins applied in integers; one float multiply per 256-block. Q6_K likewise (bias +32 removed with the
activation block sums). All integer sums are exact and the float steps keep the scalar order, so **AVX2 and
scalar results are bit-identical** (tested). Accuracy vs the exact float path: 0.78 % relative L2 (the same
activation rounding llama.cpp accepts). Reference decoders match `gguf.quants.dequantize` exactly (diff 0).

## 5. KV cache

One preallocated `[capacity, n_kv_heads·head_dim]` f32 buffer per layer for keys (stored *after* RoPE) and for
values, doubling when full, appended in place, truncated in O(1) (`qt_kv_truncate`, used by speculative
decoding). Positions must be contiguous (checked). Not implemented: reusing the cache across chat turns (each turn
re-processes the history), the Johnson–Lindenstrauss compressed cache.

## 6. Measurements

Hardware for these numbers (not the target i5): GitHub Windows runner, AMD EPYC 7763, 4 logical cores, 16 GB;
and a 1-core Linux VM. Model files are **random-weight files with Qwen2.5-7B's exact layer shapes** (3584 wide,
FFN 18944, 28 heads / 4 KV heads, vocab 152,064), 2 and 4 layers, per-layer cost taken from the slope and
extrapolated to 28 layers. Speed does not depend on weight values; quality is not measured by these files.
Each figure is the mean of 3 decode steps after a warm-up run, on shared cloud hardware, so treat ±20 %.

| 7B Q4_K_M-style, 28 layers (extrapolated) | before | after |
|---|---|---|
| stream, 4 threads, CI runner | 8.4 s/word | 3.2 s/word |
| **mapped**, 1 thread | – | 1.52 s/word |
| **mapped**, 2 threads | – | 0.83 s/word |
| **mapped**, 4 threads | – | **0.77 s/word (1.3 words/s)** |
| 24-token prompt, mapped, 4 threads | ≈ 30–50 s (est.) | ≈ 6.3 s (3.8 prompt tokens/s) |
| Q4_0 7B, mapped, 4 threads | – | 0.43 s/word (2.3 words/s) |
| 1-core Linux VM, Q4_K | ≈ 4.0 s/word | ≈ 0.95 s/word |

Real weights: Qwen2.5-0.5B-Instruct Q4_0 on the 4-core runner: **10.5 words/s** after the prompt (36-token
prompt, first word after 1.8 s). Qwen2.5-1.5B-Instruct Q4_K_M (real K-quant file): 41-token prompt, first word
after 3.1 s, whole answer in 5 s. Disk reads: mapped mode reads each page from disk once, then serves it from the
OS cache; stream mode reads the full model per word (the app prints bytes read and disk-wait vs compute).

**Peak memory:** 26 MB private + OS cache of the touched pages (939 MB of the 1.2 GB test file).

## 7. Why 7 tokens/s is out of reach on an i5-7200U with a 7B Q4_K_M

Per word the CPU must read ≈ 4.4 GB of weights. Dual-channel DDR4-2133 peaks at 34 GB/s, ≈ 20 GB/s sustained,
and many laptops are single-channel (≈ 17 GB/s peak). So the **memory-bandwidth ceiling is ≈ 4.5 words/s
(dual-channel) or ≈ 2 words/s (single-channel) with perfect code**; 7 words/s would need ≥ 31 GB/s sustained.
The 8 GB of RAM also has to hold Windows plus the 4.4 GB file cache, which is marginal. Realistic expectation
for that laptop with this engine: roughly **0.3–1 word/s** for the 7B Q4_K_M. Models that *can* reach 7+/s there:
3B Q4_K_M (1.9 GB, ceiling ≈ 10/s) and 1.5B (1 GB). Nobody has measured the i5 yet: run the app, it prints the
breakdown after every reply.

## 8. Remaining bottlenecks and incomplete work

* ≈ 20 ms per layer is still spent outside the matmul at 4 threads (the matmuls are memory-bound; the rest is
  ~30 interpreter operations per layer: norms, residuals, bias adds, SwiGLU). Fusing the layer into native code
  would remove it.
* The head (152k × 3584 Q6_K) costs 225–500 ms per word at 4 / 1 threads.
* Q4_0/Q8_0 AVX2 helps prompts (3×) but single words only 1.3×.
* Not done: AVX-512/NEON kernels (Android needs NEON), Q5_K/Q3_K/Q2_K, KV reuse across turns, JL-compressed
  cache, tuned prefill batching, measuring the i5-7200U itself.
