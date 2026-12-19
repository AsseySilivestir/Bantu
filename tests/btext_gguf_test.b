// ════════════════════════════════════════════════════════════════════════
//  btext_gguf_test.b — GGUF loading, int8/int4 weights, quantized matmul.
//  BANTU-LLM / SPEC / 001, WP1.1 (GGUF) and WP1.5 (CPU).
//
//  Fixtures: tools/gen_btext_gguf_fixtures.py writes GGUF files with the
//  reference `gguf` package and computes the expected values with ITS
//  dequantizer, so the decoders are checked against code Bantu did not write.
//
//  Run:  bantu run tests/btext_gguf_test.b
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btorch/nn.b" as nn;
include "../btorch/optim.b" as optim;
include "../btext/llm.b" as llm;
include "../btext/gguf.b" as gg;
include "../btext/quant.b" as quant;
include "../btext/lora.b" as lora;
include "../btext/sft.b" as sft;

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
    $threw = false;
    $msg = "";
    try { $f(); } catch ($e) { $threw = true; $msg = str($e); }
    ok($threw, $name);
    return $msg;
}

$FX = "tests/fixtures/btext/";
bt.set_default_dtype("f32");

print("");
print("  btext: GGUF and quantized weights");
print("  ════════════════════════════════════════");

// ── 1. block decoders against the reference dequantizer ─────────────────
print("");
print("-- block decoders against gguf.quants.dequantize --");
$kq = gg.gguf_open($FX + "kq.gguf");
$want = json.parse(readfile($FX + "kq.expected.json"));
$d4 = gg.gguf_tensor($kq, "kq4");
$d6 = gg.gguf_tensor($kq, "kq6");
ok(str(nd_shape($d4)) == "[6, 512]", "a Q4_K tensor comes back as [rows, cols]");
ok(maxdiff($d4, nd($want["kq4"], "f64")) < 0.00001, "Q4_K: random blocks (every scale/min bit pattern) decode like the reference, max |diff| = " + str(maxdiff($d4, nd($want["kq4"], "f64"))));
ok(maxdiff($d6, nd($want["kq6"], "f64")) < 0.00001, "Q6_K: random blocks decode like the reference, max |diff| = " + str(maxdiff($d6, nd($want["kq6"], "f64"))));

// ── 2. whole models: dequantize at load ─────────────────────────────────
print("");
print("-- GGUF models (dequantized to f32) against the NumPy reference --");
$types = ["f32", "f16", "q8_0", "q4_0"];
$i = 0;
while ($i < len($types)) {
    $r = gg.load_gguf($FX + "gq." + $types[$i] + ".gguf", "dequant");
    $ex = json.parse(readfile($FX + "gq." + $types[$i] + ".expected.json"));
    $lg = $r["model"].forward($ex["ids"], null, 0, false)["logits"].data;
    $d = maxdiff($lg, nd($ex["logits"], "f64"));
    ok($d < 0.0001, $types[$i] + ": logits match the reference run on the reference-dequantized weights, max |diff| = " + str($d));
    $i = $i + 1;
}
$g = gg.gguf_open($FX + "gq.q8_0.gguf");
$c = gg.gguf_config($g);
ok($c["n_layers"] == 2 && $c["n_kv_heads"] == 2 && $c["d_ff"] == 96 && $c["tie_embeddings"], "config is read from the qwen2.* metadata (and a missing output.weight means a tied head)");
$tk = gg.gguf_tokenizer($g);
ok($tk.vocab_size() >= 64, "the tokenizer tables are read from the file");

// ── 3. quantized mode ───────────────────────────────────────────────────
print("");
print("-- weights kept packed (int8 / int4) --");
$ex = json.parse(readfile($FX + "gq.q8_0.expected.json"));
$deq = gg.load_gguf($FX + "gq.q8_0.gguf", "dequant");
$base = $deq["model"].forward($ex["ids"], null, 0, false)["logits"].data;
$q8 = gg.load_gguf($FX + "gq.q8_0.gguf", "quantized");
$l8 = $q8["model"].forward($ex["ids"], null, 0, false)["logits"].data;
$e8 = relerr($l8, $base);
ok($e8 < 0.05, "Q8_0 kept packed: logits within " + str($e8 * 100) + "% (relative L2) of the dequantized model");
$ex4 = json.parse(readfile($FX + "gq.q4_0.expected.json"));
$deq4 = gg.load_gguf($FX + "gq.q4_0.gguf", "dequant");
$base4 = $deq4["model"].forward($ex4["ids"], null, 0, false)["logits"].data;
$q4 = gg.load_gguf($FX + "gq.q4_0.gguf", "quantized");
$l4 = $q4["model"].forward($ex4["ids"], null, 0, false)["logits"].data;
$e4 = relerr($l4, $base4);
ok($e4 < 0.08, "Q4_0 kept packed: logits within " + str($e4 * 100) + "% (relative L2) of the dequantized model");
ok(str(nd_argmax($l8, 1)) == str(nd_argmax($base, 1)), "and Q8_0 predicts the same next token at every position");

// the packed model is generation-capable: the cache path works on packed weights
$cache = $q8["model"].new_cache();
$a = $q8["model"].forward([$ex["ids"][0], $ex["ids"][1], $ex["ids"][2]], $cache, 0, false);
$b = $q8["model"].forward([$ex["ids"][3]], $a["cache"], 3, false);
$full = $q8["model"].forward([$ex["ids"][0], $ex["ids"][1], $ex["ids"][2], $ex["ids"][3]], null, 0, false)["logits"].data;
ok(maxdiff($b["logits"].data, nd_slice($full, [[3, 4, 1]])) < 0.001, "KV-cached decode works on packed weights");

// ── 4. the kernels ──────────────────────────────────────────────────────
print("");
print("-- qt_matmul --");
nd_seed(21);
$W = nd_random_normal([128, 40], 0.0, 1.0);
$X = nd_random_normal([6, 128], 0.0, 1.0);
$ref = nd_matmul($X, $W, null);
$p8 = qt_pack($W, 8, false);
$p4 = qt_pack($W, 4, false);
$re8 = relerr(qt_matmul($X, $p8), $ref);
$re4 = relerr(qt_matmul($X, $p4), $ref);
ok($re8 < 0.015, "int8 matmul vs f64: relative L2 error " + str($re8));
ok($re4 < 0.15, "int4 matmul vs f64: relative L2 error " + str($re4) + " (4 bits per weight; this is the cost)");
ok(qt_nbytes($p8) < 128 * 40 * 8 / 6 && qt_nbytes($p4) < qt_nbytes($p8) * 0.6, "int8 is under 1/6 the bytes of f64 and int4 about half of int8 (" + str(qt_nbytes($p8)) + ", " + str(qt_nbytes($p4)) + ")");
ok(maxdiff(qt_dequant($p8, false), $W) < 0.02, "dequantizing int8 returns the weights to within the rounding step");

// the int32 accumulator cannot wrap: worst case is every weight and activation at full scale
$Wm = nd_full([256, 8], 3.0, null);
$Xm = nd_full([2, 256], 5.0, null);
$ym = qt_matmul($Xm, qt_pack($Wm, 8, false));
ok(maxdiff($ym, nd_full([2, 8], 3840.0, null)) < 0.01, "adversarial full-scale inputs give the exact answer (256 x 3 x 5 = 3840): no overflow");
$z = qt_matmul(nd_full([1, 64], 0.0, null), qt_pack(nd_random_normal([64, 4], 0.0, 1.0), 8, false));
ok(maxdiff($z, nd_full([1, 4], 0.0, null)) == 0, "an all-zero activation gives exactly zero (no NaN from a zero scale)");

// determinism across thread counts
$t0 = nd_get_threads();
nd_set_threads(1);
$y1 = qt_matmul($X, $p4);
nd_set_threads(4);
$y4 = qt_matmul($X, $p4);
nd_set_threads($t0);
ok(maxdiff($y1, $y4) == 0, "the result is bit-identical at 1 and 4 threads");

// the gradient rule
$gm = nd_random_normal([6, 40], 0.0, 1.0);
$bwd = qt_matmul_t($gm, $p8);
$wd = qt_dequant($p8, true);                         // [N, K]
ok(maxdiff($bwd, nd_matmul($gm, $wd, null)) < 0.0001, "qt_matmul_t is g @ W with W dequantized (the gradient w.r.t. x)");
ok(maxdiff(qt_rows($p8, nd([3, 0, 39], "i64")), nd_take(qt_dequant($p8, true), nd([3, 0, 39], "i64"), 0)) < 0.000001, "qt_rows returns dequantized rows (embedding lookup)");

print("");
print("-- errors are typed and name the problem --");
$m1 = raises(def() { return qt_pack(nd_random_normal([30, 4], 0.0, 1.0), 8, false); }, "K that is not a multiple of 32 raises");
ok(contains($m1, "multiple of 32"), "  ...and says why");
raises(def() { return qt_matmul(nd_random_normal([2, 64], 0.0, 1.0), $p8); }, "an input width that does not match the weight raises");
raises(def() { return qt_pack($W, 3, false); }, "an unsupported bit width raises");
$m2 = raises(def() { return qt_dequant_gguf("abcd", 99, 4); }, "an unsupported ggml type raises");
ok(contains($m2, "not supported"), "  ...by name");
raises(def() { return qt_dequant_gguf("abc", 0, 1); }, "a byte count that does not match the element count raises");
raises(def() { return gg.gguf_open($FX + "tiny.config.json"); }, "a file that is not GGUF raises");
$raw = readfile($FX + "gq.q8_0.gguf", "rb");
writefile("btext_test_tmp_trunc.gguf", substr($raw, 0, 700), "wb");
$m3 = raises(def() { return gg.gguf_open("btext_test_tmp_trunc.gguf"); }, "a truncated GGUF raises");
ok(contains($m3, "truncated"), "  ...and says so");
raises(def() { return qt_read_range($FX + "gq.q8_0.gguf", 10, 100000000); }, "reading past the end of a file raises");

// ── 5. QLoRA: a LoRA adapter trained on top of packed weights ───────────
print("");
print("-- training an adapter over a quantized base --");
bt.set_default_dtype("f64");
bt.manual_seed(2);
nd_seed(2);
$qm = gg.load_gguf($FX + "gq.q8_0.gguf", "quantized")["model"];
lora.lora_wrap($qm, 4, 8.0, true);
$ids = [3, 17, 5, 42, 8, 1, 29, 12];
$before = nn.cross_entropy(bt.index_select($qm.forward([3, 17, 5, 42, 8, 1, 29], null, 0, false)["logits"], 0, [3, 4, 5, 6]), [42, 8, 1, 29], "mean").item();
$lp = lora.lora_parameters($qm);
$opt = optim.AdamW($lp, 0.02, 0.0, null, null);
$k = 0;
while ($k < 60) {
    $opt.zero_grad();
    $loss = nn.cross_entropy(bt.index_select($qm.forward([3, 17, 5, 42, 8, 1, 29], null, 0, false)["logits"], 0, [3, 4, 5, 6]), [42, 8, 1, 29], "mean");
    $loss.backward(null);
    $opt.step();
    $k = $k + 1;
}
$after = nn.cross_entropy(bt.index_select($qm.forward([3, 17, 5, 42, 8, 1, 29], null, 0, false)["logits"], 0, [3, 4, 5, 6]), [42, 8, 1, 29], "mean").item();
print("        loss " + str($before) + " -> " + str($after));
ok($after < $before * 0.5, "the adapter learns through int8 weights: loss falls by more than half");
$mm = raises(def() { return lora.lora_merge($qm); }, "merging an adapter into a quantized base raises (it cannot be absorbed)");
ok(contains($mm, "quantized"), "  ...and says why");

// ── 6. looking at a model before loading it ─────────────────────────────
print("");
print("-- model summary and compatibility check --");
$sg = gg.gguf_open($FX + "gq.q8_0.gguf");
$sm = gg.gguf_summary($sg);
ok($sm["arch"] == "qwen2" && $sm["layers"] == 2, "the summary reports architecture and layer count");
ok(contains($sm["types"], "Q8_0 x") && contains($sm["types"], "F32 x"), "and the mix of weight types (" + $sm["types"] + ")");
ok($sm["params"] == 66112 && $sm["file_bytes"] < $sm["params"] * 2, "parameters are counted and the file size is about a byte per weight");
$sd = gg.gguf_summary(gg.gguf_open($FX + "gq.f16.gguf"));
ok($sd["resident_bytes"] > $sd["file_bytes"], "an F16 file needs more memory resident (expanded to f32) than it takes on disk");
ok($sm["resident_bytes"] <= $sm["file_bytes"] + 4096, "while Q8_0 stays packed (resident ~ file size)");
ok(gg.gguf_check($sg) == null, "a good Qwen2 file passes the check");
$mm = gg.gguf_check(gg.gguf_open($FX + "llama.gguf"));
ok($mm != null && contains($mm, "'llama'") && contains($mm, "not implemented"), "a Llama file is refused with a plain explanation naming its architecture");
$mq = gg.gguf_check(gg.gguf_open($FX + "q2k.gguf"));
ok($mq != null && contains($mq, "not supported"), "a file with an unsupported quantization type is refused and says which formats work");
$mk = gg.gguf_check(gg.gguf_open($FX + "kq.gguf"));
ok($mk != null, "a file missing the metadata a Qwen2 model needs is refused (" + substr($mk, 0, 48) + "...)");
ok(gg.clean_path("  \"C:\\Models\\a b.gguf\"  ") == "C:\\Models\\a b.gguf", "a path dragged into the console (quoted, with spaces) is cleaned");
ok(gg.clean_path("'/home/me/m.gguf'") == "/home/me/m.gguf" && gg.clean_path("plain.gguf") == "plain.gguf", "single quotes are stripped and plain paths are left alone");
ok(gg.fmt_bytes(1610612736) == "1.5 GB" && gg.fmt_bytes(5242880) == "5 MB", "sizes are shown in friendly units");

// ── 7. split models ─────────────────────────────────────────────────────
print("");
print("-- a model split across several files --");
$s1 = $FX + "gqsplit-00001-of-00002.gguf";
$s2 = $FX + "gqsplit-00002-of-00002.gguf";
$gs = gg.gguf_open($s1);
ok($gs["shards"] == 2 && len(keys($gs["tensors"])) == len(keys(gg.gguf_open($FX + "gq.q8_0.gguf")["tensors"])), "opening shard 1 finds both files and merges their tensor tables");
ok(str(gg.gguf_summary($gs)["params"]) == str(gg.gguf_summary(gg.gguf_open($FX + "gq.q8_0.gguf"))["params"]), "and the parameter count equals the unsplit model's");
ok(gg.gguf_check($gs) == null, "the merged model passes the compatibility check");
ok(gg.gguf_open($s2)["shards"] == 2 && gg.gguf_open($s2)["kv"]["general.architecture"] == "qwen2", "opening shard 2 works too and still reads the metadata from shard 1");
bt.set_default_dtype("f32");
$exs = json.parse(readfile($FX + "gq.q8_0.expected.json"));
$whole = gg.load_gguf($FX + "gq.q8_0.gguf", "dequant")["model"].forward($exs["ids"], null, 0, false)["logits"].data;
$split = gg.load_gguf($s1, "dequant")["model"].forward($exs["ids"], null, 0, false)["logits"].data;
ok(maxdiff($split, $whole) == 0, "logits from the split model are bit-identical to the unsplit model's");
$splitq = gg.load_gguf($s2, "quantized")["model"].forward($exs["ids"], null, 0, false)["logits"].data;
$wholeq = gg.load_gguf($FX + "gq.q8_0.gguf", "quantized")["model"].forward($exs["ids"], null, 0, false)["logits"].data;
ok(maxdiff($splitq, $wholeq) == 0, "and so are the packed int8 logits, loaded from shard 2's path");
writefile("btext_test_tmp_alone-00001-of-00002.gguf", readfile($s1, "rb"), "wb");
$ms = raises(def() { return gg.gguf_open("btext_test_tmp_alone-00001-of-00002.gguf"); }, "a split model with a missing part raises");
ok(contains($ms, "split into 2 files") && contains($ms, "00002"), "  ...naming the file that is missing");

print("");
print("========================================");
print("  PASS: " + str($R.pass) + "   FAIL: " + str($R.fail));
print("========================================");
if ($R.fail > 0) { print("  RESULT: FAILURES PRESENT"); }
if ($R.fail == 0) { print("  RESULT: ALL GREEN"); }
