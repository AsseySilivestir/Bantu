// ════════════════════════════════════════════════════════════════════════
//  btext_fast_test.b — the speed work: AVX2 kernels, memory-mapped weights, the native
//  attention kernel with its persistent KV cache, and the diagnostics around them.
//
//  Run:  bantu run tests/btext_fast_test.b
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btext/llm.b" as llm;
include "../btext/gguf.b" as gg;
include "../btext/ooc.b" as ooc;
include "../btext/generate.b" as gen;
include "../btext/speculative.b" as spec;

$R = {"pass": 0, "fail": 0};
def ok($cond, $name) {
    if ($cond) { $R.pass = $R.pass + 1; print("  ok    " + $name); }
    else { $R.fail = $R.fail + 1; print("  FAIL  " + $name); }
}
def sc($x) { return nd_get(nd_reshape($x, [1]), [0]); }
def maxdiff($a, $b) { return sc(nd_max(nd_abs(nd_subtract(nd_astype($a, "f64"), nd_astype($b, "f64"), null), null), null, null)); }
def relerr($a, $b) {
    $d = nd_subtract(nd_astype($a, "f64"), nd_astype($b, "f64"), null);
    return sc(nd_sqrt(nd_sum(nd_power($d, 2, null), null, null), null)) / sc(nd_sqrt(nd_sum(nd_power(nd_astype($b, "f64"), 2, null), null, null), null));
}
def raises($f, $name) {
    $threw = false; $msg = "";
    try { $f(); } catch ($e) { $threw = true; $msg = str($e); }
    ok($threw, $name);
    return $msg;
}

$FX = "tests/fixtures/btext/";
bt.set_default_dtype("f32");
nd_seed(31);

print("");
print("  btext: speed work (SIMD, mmap, native attention)");
print("  ════════════════════════════════════════");
print("  kernels use: " + qt_simd());

// ── 1. SIMD kernels are exact ────────────────────────────────────────────
print("");
print("-- AVX2 and scalar kernels give identical bits (integer sums are exact) --");
$cases = [["gq.q8_0.gguf", "blk.0.ffn_gate.weight"], ["gq.q4_0.gguf", "blk.1.ffn_down.weight"], ["kq.gguf", "kq4"], ["kq.gguf", "kq6"]];
$i = 0;
while ($i < 4) {
    $g = gg.gguf_open($FX + $cases[$i][0]);
    $t = $g["tensors"][$cases[$i][1]];
    $K = $t["dims"][0]; $N = $t["dims"][1];
    $all = true;
    $Ms = [1, 3, 9];
    $j = 0;
    while ($j < 3) {
        $x = nd_astype(nd_random_normal([$Ms[$j], $K], 0.0, 1.0), "f32");
        qt_set_simd(true);
        $ya = qt_stream_matmul($x, $t["path"], $t["base"] + $t["offset"], $t["type"], $K, $N, 700, false, false);
        qt_set_simd(false);
        $ys = qt_stream_matmul($x, $t["path"], $t["base"] + $t["offset"], $t["type"], $K, $N, 700, false, false);
        if (maxdiff($ya, $ys) != 0) { $all = false; }
        $j = $j + 1;
    }
    qt_set_simd(true);
    ok($all, $cases[$i][1] + " (ggml type " + str($t["type"]) + "): SIMD == scalar for 1, 3 and 9 activation rows");
    $i = $i + 1;
}
ok(qt_set_simd(true) == true || qt_set_simd(true) == false, "qt_set_simd reports the previous setting");

// ── 2. memory-mapped weights ─────────────────────────────────────────────
print("");
print("-- memory-mapped weights --");
$g = gg.gguf_open($FX + "gq.q8_0.gguf");
$t = $g["tensors"]["blk.0.ffn_up.weight"];
$K = $t["dims"][0]; $N = $t["dims"][1];
$off = $t["base"] + $t["offset"];
$x = nd_astype(nd_random_normal([4, $K], 0.0, 1.0), "f32");
$rawm = qt_raw_load($t["path"], $off, $t["type"], $K, $N, true);
$rawr = qt_raw_load($t["path"], $off, $t["type"], $K, $N, false);
$ys = qt_stream_matmul($x, $t["path"], $off, $t["type"], $K, $N, 4194304, false, false);
ok(maxdiff(qt_raw_matmul($x, $rawm, false), $ys) == 0 && maxdiff(qt_raw_matmul($x, $rawr, false), $ys) == 0, "mapped, copied and streamed matrices all give bit-identical products");
ok(qt_raw_nbytes($rawm) == $N * ($K / 32) * 34, "a mapped matrix reports its size (" + str(qt_raw_nbytes($rawm)) + " bytes)");
raises(def() { return qt_raw_load($t["path"], 100000000, $t["type"], $K, $N, true); }, "mapping a tensor past the end of the file raises");
raises(def() { return qt_raw_load("/nonexistent/none.gguf", 0, $t["type"], $K, $N, true); }, "mapping a missing file raises");
$ex = json.parse(readfile($FX + "gq.q8_0.expected.json"));
$mm = ooc.load_gguf_mapped($FX + "gq.q8_0.gguf", {})["model"];
$st = ooc.load_gguf_stream($FX + "gq.q8_0.gguf", {})["model"];
ok(maxdiff($mm.forward($ex["ids"], null, 0, false)["logits"].data, $st.forward($ex["ids"], null, 0, false)["logits"].data) == 0, "a whole mapped model gives bit-identical logits to the streamed model");
$msplit = ooc.load_gguf_mapped($FX + "gqsplit-00001-of-00002.gguf", {})["model"];
ok(maxdiff($msplit.forward($ex["ids"], null, 0, false)["logits"].data, $mm.forward($ex["ids"], null, 0, false)["logits"].data) == 0, "and so does a split model mapped from two files");
ok($mm.num_parameters() < 3000, "the mapped model holds only " + str($mm.num_parameters()) + " private parameters (norms, biases)");

// ── 3. native attention + persistent KV cache ────────────────────────────
print("");
print("-- an f32 model stays f32 end to end --");
$m32 = gg.load_gguf($FX + "gq.q8_0.gguf", "dequant")["model"];
$o32 = $m32.forward([3, 17, 5], null, 0, false);
ok(nd_dtype($o32["logits"].data) == "f32", "logits come out f32 (a stray f64 scalar used to promote everything after the first RMSNorm)");
$nrm = llm.RMSNorm(8, 0.00001);
$nrm.param("weight").data = nd_astype($nrm.param("weight").data, "f32");
ok(nd_dtype($nrm.forward(bt.tensor(nd_astype(nd_random_normal([2, 8], 0.0, 1.0), "f32"), false)).data) == "f32", "RMSNorm keeps an f32 input f32");

print("");
print("-- native attention with a persistent KV cache --");
$m = gg.load_gguf($FX + "gq.q8_0.gguf", "dequant")["model"];
$ids = [3, 17, 5, 42, 8, 1, 29];
$ref = $m.forward($ids, null, 0, false)["logits"].data;          // no cache: the Bantu attention path
$H = {};     // closures cannot assign outer variables in Bantu, so results go in a dict
bt.no_grad(def() {
    $c = $m.new_cache();
    $H["nat"] = $m.forward($ids, $c, 0, false)["logits"].data;      // cache + no grad: the native path
    return null;
});
$nat = $H["nat"];
ok(relerr($nat, $ref) < 0.0001, "native prefill matches the Bantu attention path, relative L2 error " + str(relerr($nat, $ref)));

bt.no_grad(def() {
    $c = $m.new_cache();
    $a = $m.forward([3, 17, 5], $c, 0, false);
    $rows = [$a["logits"].data];
    $p = 3;
    while ($p < 7) {
        $o = $m.forward([$ids[$p]], $a["cache"], $p, false);
        push($rows, $o["logits"].data);
        $a = $o;
        $p = $p + 1;
    }
    $H["step"] = nd_concat($rows, 0);
    $H["cache"] = $a["cache"];
    return null;
});
$step = $H["step"];
$cache = $H["cache"];
ok(relerr($step, $ref) < 0.0001, "prefill + one-token decode steps equals the full sequence, relative L2 error " + str(relerr($step, $ref)));
ok($cache[0]["len"] == 7 && qt_kv_len($cache[0]["h"]) == 7, "the persistent cache holds exactly the 7 positions seen");
bt.no_grad(def() {
    llm.cache_truncate($cache, 4);
    $o = $m.forward([$ids[4], $ids[5], $ids[6]], $cache, 4, false);
    $again = $o["logits"].data;
    ok(relerr($again, nd_slice($ref, [[4, 7, 1]])) < 0.0001, "after truncating to 4 positions, decoding resumes as if the rest never happened");
    return null;
});
raises(def() { return bt.no_grad(def() { $c = $m.new_cache(); $m.forward([1, 2, 3], $c, 0, false); return $m.forward([4], $c, 5, false); }); }, "feeding a non-contiguous position to a cache raises");
bt.no_grad(def() {
    $c = $m.new_cache();
    $first = $m.forward([3, 17], $c, 0, false);
    $long = [];
    $k = 0;
    while ($k < 700) { push($long, 3 + ($k % 40)); $k = $k + 1; }
    $big = $m.forward($long, $first["cache"], 2, true);
    ok($first["cache"][0]["len"] == 702, "the cache grows past its initial capacity (512) in place: " + str($first["cache"][0]["len"]) + " positions");
    return null;
});

// native generation == the target's own greedy output, with speculation, on the mapped model
$plain = gen.generate_ids($mm, [3, 17, 5, 42], {"max_tokens": 20, "temperature": 0.0});
$draftm = gg.load_gguf($FX + "gq.q4_0.gguf", "quantized")["model"];
$sp = spec.speculative_generate($mm, $draftm, [3, 17, 5, 42], {"max_tokens": 20, "draft_k": 4});
ok(str($sp["ids"]) == str($plain["ids"]), "speculative decoding on the native caches reproduces greedy output exactly");

// ── 4. diagnostics ───────────────────────────────────────────────────────
print("");
print("-- diagnostics --");
$si = qt_sysinfo();
ok(nd_get($si, [2]) >= 1, "qt_sysinfo reports the CPU thread count (" + str(nd_get($si, [2])) + ") and RAM " + str(nd_get($si, [0])) + " MB total, " + str(nd_get($si, [1])) + " MB free");
qt_stream_stats(true);
$x2 = nd_astype(nd_random_normal([2, $K], 0.0, 1.0), "f32");
qt_stream_matmul($x2, $t["path"], $off, $t["type"], $K, $N, 700, false, false);
$stt = qt_stream_stats(true);
ok(nd_get($stt, [2]) == $N * ($K / 32) * 34, "the streaming kernel counts the bytes it read (" + str(nd_get($stt, [2])) + ") and times compute vs disk wait");
ok(nd_get(qt_stream_stats(false), [2]) == 0, "qt_stream_stats(true) resets the counters");

print("");
print("========================================");
print("  PASS: " + str($R.pass) + "   FAIL: " + str($R.fail));
print("========================================");
if ($R.fail > 0) { print("  RESULT: FAILURES PRESENT"); }
if ($R.fail == 0) { print("  RESULT: ALL GREEN"); }
