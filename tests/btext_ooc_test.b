// ════════════════════════════════════════════════════════════════════════
//  btext_ooc_test.b — out-of-core streaming and speculative decoding.
//
//  Run:  bantu run tests/btext_ooc_test.b
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btext/llm.b" as llm;
include "../btext/gguf.b" as gg;
include "../btext/ooc.b" as ooc;
include "../btext/speculative.b" as spec;
include "../btext/generate.b" as gen;

$R = {"pass": 0, "fail": 0};
def ok($cond, $name) {
    if ($cond) { $R.pass = $R.pass + 1; print("  ok    " + $name); }
    else { $R.fail = $R.fail + 1; print("  FAIL  " + $name); }
}
def sc($x) { return nd_get(nd_reshape($x, [1]), [0]); }
def maxdiff($a, $b) { return sc(nd_max(nd_abs(nd_subtract(nd_astype($a, "f64"), nd_astype($b, "f64"), null), null), null, null)); }
def raises($f, $name) {
    $threw = false; $msg = "";
    try { $f(); } catch ($e) { $threw = true; $msg = str($e); }
    ok($threw, $name);
    return $msg;
}

$FX = "tests/fixtures/btext/";
bt.set_default_dtype("f32");

print("");
print("  btext: out-of-core streaming, speculative decoding");
print("  ════════════════════════════════════════");

// ── 1. the kernel ───────────────────────────────────────────────────────
print("");
print("-- qt_stream_matmul --");
nd_seed(8);
$P = $FX + "gq.q8_0.gguf";
$g = gg.gguf_open($P);
$t = $g["tensors"]["blk.0.ffn_gate.weight"];
$K = $t["dims"][0]; $N = $t["dims"][1];
$off = $g["data_offset"] + $t["offset"];
$x = nd_random_normal([5, $K], 0.0, 1.0);
$resident = qt_matmul($x, qt_from_blocks(qt_read_range($P, $off, $N * ($K / 32) * 34), "q8_0", $K, $N));
$sizes = [4194304, 700, 1];
$all = true;
$i = 0;
while ($i < 3) {
    if (maxdiff(qt_stream_matmul($x, $P, $off, 8, $K, $N, $sizes[$i], false), $resident) != 0) { $all = false; }
    $i = $i + 1;
}
ok($all, "Q8_0: streamed result is BIT-IDENTICAL to the resident kernel at 4 MiB, 700-byte and 1-byte blocks (down to one row per block)");
$d = qt_stream_matmul($x, $P, $off, 8, $K, $N, 4194304, true);
print("        direct I/O requested; actually used: " + qt_stream_mode());
ok(maxdiff($d, $resident) == 0, "O_DIRECT (or its buffered fallback) gives the same bits, at an unaligned tensor offset (" + str($off % 4096) + " mod 4096)");

$P4 = $FX + "gq.q4_0.gguf";
$g4 = gg.gguf_open($P4);
$t4 = $g4["tensors"]["blk.1.ffn_down.weight"];
$o4 = $g4["data_offset"] + $t4["offset"];
$x4 = nd_random_normal([3, $t4["dims"][0]], 0.0, 1.0);
$r4 = qt_matmul($x4, qt_from_blocks(qt_read_range($P4, $o4, $t4["dims"][1] * ($t4["dims"][0] / 32) * 18), "q4_0", $t4["dims"][0], $t4["dims"][1]));
ok(maxdiff(qt_stream_matmul($x4, $P4, $o4, 2, $t4["dims"][0], $t4["dims"][1], 500, false), $r4) == 0, "Q4_0: streamed is bit-identical too");

// K-quants against the reference-dequantized weights: the exact float path tightly, the default
// int8-activation path (what llama.cpp does) to the ~1% its activation rounding costs
$kq = gg.gguf_open($FX + "kq.gguf");
$want = json.parse(readfile($FX + "kq.expected.json"));
$names = ["kq4", "kq6"];
$tys = [12, 14];
$i = 0;
$kok = true;
$kfast = true;
while ($i < 2) {
    $tt = $kq["tensors"][$names[$i]];
    $xk = nd_random_normal([2, 512], 0.0, 1.0);
    $ref = nd_matmul(nd_astype($xk, "f64"), nd_transpose(nd($want[$names[$i]], "f64"), null), null);
    $yx = qt_stream_matmul($xk, $FX + "kq.gguf", $kq["data_offset"] + $tt["offset"], $tys[$i], 512, 6, 300, false, true);
    $yf = qt_stream_matmul($xk, $FX + "kq.gguf", $kq["data_offset"] + $tt["offset"], $tys[$i], 512, 6, 300, false, false);
    if (maxdiff($yx, $ref) > 0.01) { $kok = false; }
    $rel = sc(nd_sqrt(nd_sum(nd_power(nd_subtract(nd_astype($yf, "f64"), $ref, null), 2, null), null, null), null)) / sc(nd_sqrt(nd_sum(nd_power($ref, 2, null), null, null), null));
    if ($rel > 0.03) { $kfast = false; }
    $i = $i + 1;
}
ok($kok, "Q4_K and Q6_K, exact float path: streamed product matches the reference-dequantized weights");
ok($kfast, "Q4_K and Q6_K, default int8-activation path: within 3% (relative L2) of the reference");

print("");
print("-- errors --");
raises(def() { return qt_stream_matmul($x, $P, $off, 99, $K, $N, null, false); }, "an unsupported ggml type raises");
raises(def() { return qt_stream_matmul($x, $P, 100000000, 8, $K, $N, null, false); }, "a tensor past the end of the file raises");
raises(def() { return qt_stream_matmul($x, "/nonexistent.gguf", 0, 8, $K, $N, null, false); }, "a missing file raises");
raises(def() { return qt_stream_matmul(nd_random_normal([2, 7], 0.0, 1.0), $P, $off, 8, $K, $N, null, false); }, "an activation of the wrong width raises");

// ── 2. whole model streamed ─────────────────────────────────────────────
print("");
print("-- a streamed model --");
$ex = json.parse(readfile($FX + "gq.q8_0.expected.json"));
$res = gg.load_gguf($FX + "gq.q8_0.gguf", "quantized")["model"];
$stm = ooc.load_gguf_stream($FX + "gq.q8_0.gguf", {"block_bytes": 2000, "direct": false})["model"];
$a = $res.forward($ex["ids"], null, 0, false)["logits"].data;
$b = $stm.forward($ex["ids"], null, 0, false)["logits"].data;
ok(maxdiff($a, $b) == 0, "a model whose weights never enter memory gives bit-identical logits to the packed-resident model (2 KB blocks)");
ok($stm.num_parameters() < 3000, "and it holds only " + str($stm.num_parameters()) + " parameters (norms and biases), not the weight matrices");
$ref = json.parse(readfile($FX + "gq.q8_0.expected.json"));
$deq = gg.load_gguf($FX + "gq.q8_0.gguf", "dequant")["model"].forward($ref["ids"], null, 0, false)["logits"].data;
ok(str(nd_argmax($b, 1)) == str(nd_argmax($deq, 1)), "its predictions agree with the dequantized f32 model at every position");
$s5 = ooc.load_gguf_stream($FX + "gq.f16.gguf", {})["model"];
$f5 = gg.load_gguf($FX + "gq.f16.gguf", "dequant")["model"];
ok(maxdiff($s5.forward($ex["ids"], null, 0, false)["logits"].data, $f5.forward($ex["ids"], null, 0, false)["logits"].data) < 0.0001, "an F16 file streams through the float path and matches the resident model");


// a split model streams too: each tensor is read from the shard that holds it
$sp1 = ooc.load_gguf_stream($FX + "gqsplit-00001-of-00002.gguf", {"block_bytes": 2500})["model"];
$whole1 = ooc.load_gguf_stream($FX + "gq.q8_0.gguf", {"block_bytes": 2500})["model"];
ok(maxdiff($sp1.forward($ex["ids"], null, 0, false)["logits"].data, $whole1.forward($ex["ids"], null, 0, false)["logits"].data) == 0, "a SPLIT model streams from both of its files and is bit-identical to the unsplit streamed model");

// ── 3. cache truncation ─────────────────────────────────────────────────
print("");
print("-- cache truncation --");
$m = gg.load_gguf($FX + "gq.q8_0.gguf", "dequant")["model"];
$c = $m.new_cache();
$o = $m.forward([3, 17, 5, 42, 8], $c, 0, false);
llm.cache_truncate($o["cache"], 3);
ok($o["cache"][0]["len"] == 3 && nd_shape($o["cache"][0]["k"][0])[0] == 3, "truncating a cache keeps exactly the first n positions");
$cont = $m.forward([42, 8], $o["cache"], 3, false)["logits"].data;
$full = $m.forward([3, 17, 5, 42, 8], null, 0, false)["logits"].data;
ok(maxdiff($cont, nd_slice($full, [[3, 5, 1]])) < 0.0001, "and decoding can resume from the truncated cache as if the dropped tokens never happened");

// ── 4. speculative decoding is exact ────────────────────────────────────
print("");
print("-- speculative decoding == the target's own greedy output --");
$target = gg.load_gguf($FX + "gq.q8_0.gguf", "dequant")["model"];
$prompt = [3, 17, 5, 42];
$plain = gen.generate_ids($target, $prompt, {"max_tokens": 24, "temperature": 0.0});
$cases = [["gq.q4_0.gguf", "a different, coarser model as the draft"], ["gq.q8_0.gguf", "the target itself as the draft (every guess right)"], ["gq.f16.gguf", "a near-identical model"]];
$i = 0;
while ($i < 3) {
    $draft = gg.load_gguf($FX + $cases[$i][0], "dequant")["model"];
    $ks = [1, 3, 5];
    $same = true;
    $j = 0;
    while ($j < 3) {
        $sp = spec.speculative_generate($target, $draft, $prompt, {"max_tokens": 24, "draft_k": $ks[$j]});
        if (str($sp["ids"]) != str($plain["ids"])) { $same = false; print("        mismatch k=" + str($ks[$j]) + " got " + str($sp["ids"]) + " want " + str($plain["ids"])); }
        $j = $j + 1;
    }
    ok($same, "draft = " + $cases[$i][1] + ": identical 24-token output for k = 1, 3, 5");
    $i = $i + 1;
}
$self = spec.speculative_generate($target, $target, $prompt, {"max_tokens": 24, "draft_k": 4});
print("        self-draft: " + str($self["accepted"]) + "/" + str($self["drafted"]) + " drafted tokens accepted, " + str($self["target_passes"]) + " target passes for " + str(len($self["ids"])) + " tokens");
ok($self["accepted"] == $self["drafted"] && $self["target_passes"] < 24, "a perfect draft is fully accepted, and the target reads its weights " + str($self["target_passes"]) + " times for 24 tokens instead of 24");
$stopid = $plain["ids"][5];
$ps = gen.generate_ids($target, $prompt, {"max_tokens": 24, "temperature": 0.0, "stop_ids": [$stopid]});
$ss = spec.speculative_generate($target, $target, $prompt, {"max_tokens": 24, "draft_k": 4, "stop_ids": [$stopid]});
ok(str($ps["ids"]) == str($ss["ids"]) && $ss["stop"] == "stop", "stop tokens end speculative output at the same place as plain decoding");

// the streamed target works with speculation too
$starget = ooc.load_gguf_stream($FX + "gq.q8_0.gguf", {"block_bytes": 3000})["model"];
$ssp = spec.speculative_generate($starget, $target, $prompt, {"max_tokens": 16, "draft_k": 4});
$splain = gen.generate_ids($starget, $prompt, {"max_tokens": 16, "temperature": 0.0});
ok(str($ssp["ids"]) == str($splain["ids"]), "a STREAMED target verified by a resident draft produces the streamed target's greedy output");

print("");
print("========================================");
print("  PASS: " + str($R.pass) + "   FAIL: " + str($R.fail));
print("========================================");
if ($R.fail > 0) { print("  RESULT: FAILURES PRESENT"); }
if ($R.fail == 0) { print("  RESULT: ALL GREEN"); }
