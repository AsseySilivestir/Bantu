// ════════════════════════════════════════════════════════════════════════
//  btext_llm_test.b — the Qwen2-style decoder, the safetensors reader, and
//  the KV cache.  BANTU-LLM / SPEC / 001, work packages 1.1, 1.3, 1.4.
//
//  The differential tier: tests/fixtures/btext/*.safetensors are real
//  safetensors files (F32, BF16, F16) written by tools/gen_btext_fixtures.py,
//  and *.expected.json holds the logits an independent NumPy implementation of
//  the Qwen2 forward pass produced from the SAME stored values. NumPy, not
//  transformers: this checks against a second implementation, not against
//  Hugging Face itself.
//
//  Run:  bantu run tests/btext_llm_test.b
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btorch/nn.b" as nn;
include "../btext/llm.b" as llm;
include "../btext/safetensors.b" as st;

$R = {"pass": 0, "fail": 0};
def ok($cond, $name) {
    if ($cond) { $R.pass = $R.pass + 1; print("  ok    " + $name); }
    else { $R.fail = $R.fail + 1; print("  FAIL  " + $name); }
}
def sc($x) { return nd_get(nd_reshape($x, [1]), [0]); }
def maxdiff($a, $b) {
    return sc(nd_max(nd_abs(nd_subtract($a, $b, null), null), null, null));
}
def raises($f, $name) {
    $threw = false;
    try { $f(); } catch ($e) { $threw = true; }
    ok($threw, $name);
}

$FX = "tests/fixtures/btext/";
def loadModel($name, $dt) {
    $cfg = llm.config_from_hf(readfile($FX + $name + ".config.json"));
    $m = llm.QwenLM($cfg);
    $m.load_hf(st.load_safetensors($FX + $name + "." + $dt + ".safetensors", "f64"));
    return $m;
}
def expected($name, $dt) { return json.parse(readfile($FX + $name + "." + $dt + ".expected.json")); }

print("");
print("  btext: Qwen2-style decoder");
print("  ════════════════════════════════════════");

// ── 1. safetensors ──────────────────────────────────────────────────────
print("");
print("-- safetensors --");
$info = st.safetensors_info($FX + "tiny.bf16.safetensors");
ok($info["model.embed_tokens.weight"]["dtype"] == "BF16", "the header reports BF16");
ok(str($info["model.embed_tokens.weight"]["shape"]) == "[50, 16]", "and the shape");
$t = st.load_safetensors($FX + "tiny.bf16.safetensors", "f32");
ok(nd_dtype($t["model.norm.weight"]) == "f32", "a BF16 file decodes into the requested f32");
ok(len(keys($t)) == 26, "every tensor is present (2 + 12 per layer x 2 layers = 26)");
raises(def() { return st.load_safetensors($FX + "tiny.config.json", "f32"); }, "a file that is not safetensors raises");

// round trip through the writer
$w = {"a": nd([[1.5, -2.0], [0.25, 8.0]], "f64"), "b": nd([3.0], "f64")};
st.save_safetensors("btext_test_tmp_rt.safetensors", $w, null);
$back = st.load_safetensors("btext_test_tmp_rt.safetensors", "f64");
ok(maxdiff($back["a"], $w["a"]) == 0 && maxdiff($back["b"], $w["b"]) == 0, "save then load round-trips exactly (values exact in f32)");

// ── 2. RMSNorm, RoPE ────────────────────────────────────────────────────
print("");
print("-- RMSNorm and RoPE --");
$x = bt.tensor(nd([[3.0, 4.0, 0.0, 0.0]], "f64"), false);
$n = llm.RMSNorm(4, 0.0);
$y = $n.forward($x);
// rms = sqrt((9+16)/4) = 2.5  ->  [1.2, 1.6, 0, 0]
ok(maxdiff($y.data, nd([[1.2, 1.6, 0.0, 0.0]], "f64")) < 0.000000000001, "RMSNorm: x / rms(x), no mean subtraction");

$tab = llm.rope_tables(5, 3, 8, 10000.0, "f64");
$z = bt.tensor(nd_random_normal([3, 8], 0.0, 1.0), false);
$zr = llm.rope($z, $tab["cos"], $tab["sin"]);
$n0 = nd_sum(nd_multiply($z.data, $z.data, null), 1, null);
$n1 = nd_sum(nd_multiply($zr.data, $zr.data, null), 1, null);
ok(maxdiff($n0, $n1) < 0.000000000001, "RoPE preserves the L2 norm of every row");
$tab0 = llm.rope_tables(0, 1, 8, 10000.0, "f64");
$id = llm.rope($z, llm.rope_tables(0, 3, 8, 10000.0, "f64")["cos"], llm.rope_tables(0, 3, 8, 10000.0, "f64")["sin"]);
ok(maxdiff(nd_slice($id.data, [[0, 1, 1]]), nd_slice($z.data, [[0, 1, 1]])) < 0.000000000001, "RoPE at position 0 is the identity");

// ── 3. differential: logits against the NumPy reference ─────────────────
print("");
print("-- logits against the independent reference --");
$cases = [["tiny", "f32"], ["tiny", "bf16"], ["tiny", "f16"], ["untied", "f32"], ["untied", "bf16"]];
$ci = 0;
while ($ci < len($cases)) {
    $nm = $cases[$ci][0];
    $dt = $cases[$ci][1];
    $m = loadModel($nm, $dt);
    $ex = expected($nm, $dt);
    $r = $m.forward($ex["ids"], null, 0, false);
    $d = maxdiff($r["logits"].data, nd($ex["logits"], "f64"));
    ok($d < 0.000000001, $nm + " (" + $dt + " file): full-sequence logits match the reference, max |diff| = " + str($d));
    $ci = $ci + 1;
}

// ── 4. the KV cache ─────────────────────────────────────────────────────
print("");
print("-- KV cache --");
$m = loadModel("tiny", "f32");
$ex = expected("tiny", "f32");
$ids = $ex["ids"];
$full = $m.forward($ids, null, 0, false)["logits"].data;

// prefill a prefix, then decode the rest one token at a time
$cache = $m.new_cache();
$pre = $m.forward([$ids[0], $ids[1], $ids[2]], $cache, 0, false);
$cache = $pre["cache"];
$rows = [$pre["logits"].data];
$p = 3;
while ($p < len($ids)) {
    $o = $m.forward([$ids[$p]], $cache, $p, false);
    $cache = $o["cache"];
    push($rows, $o["logits"].data);
    $p = $p + 1;
}
$cached = nd_concat($rows, 0);
$cd = maxdiff($cached, $full);
ok($cd < 0.000000000001, "prefill + token-by-token decode equals full recompute, max |diff| = " + str($cd));
if ($cd == 0) { print("        (bit-identical)"); }
else { print("        (NOT bit-identical: softmax rows differ in length, so the sums associate differently)"); }
ok($cache[0]["len"] == len($ids), "the cache length tracks the tokens seen");

// memory is linear: the cached keys hold exactly S rows
ok(nd_shape($cache[0]["k"][0])[0] == len($ids), "cache holds S rows of keys, not S^2");

raises(def() { return $m.forward([1], $m.new_cache(), 4, false); }, "a position that does not match the cache length raises");

// ── 5. causality ────────────────────────────────────────────────────────
print("");
print("-- causal masking --");
$a = $m.forward([3, 17, 5, 42], null, 0, false)["logits"].data;
$b = $m.forward([3, 17, 5, 11], null, 0, false)["logits"].data;
$first3a = nd_slice($a, [[0, 3, 1]]);
$first3b = nd_slice($b, [[0, 3, 1]]);
ok(maxdiff($first3a, $first3b) == 0, "changing the LAST token leaves every earlier row's logits bit-identical");
ok(maxdiff(nd_slice($a, [[3, 4, 1]]), nd_slice($b, [[3, 4, 1]])) > 0.0001, "and does change the last row");

// last_only returns just the final row, equal to the full sequence's last row
$lo = $m.forward($ids, null, 0, true)["logits"].data;
ok(nd_shape($lo)[0] == 1, "last_only returns one row");
ok(maxdiff($lo, nd_slice($full, [[len($ids) - 1, len($ids), 1]])) < 0.000000000001, "and it is the full sequence's last row");

// ── 6. gradients through the block ──────────────────────────────────────
print("");
print("-- gradcheck through a decoder block (GQA + RoPE + mask) --");
bt.manual_seed(7);
$cfg = llm.qwen_config(20, 8, 1, 4, 2, 12);
$blk = llm.QwenDecoderBlock($cfg);
$xin = bt.tensor(nd_random_normal([3, 8], 0.0, 0.5), true);
$f = def($ins) {
    return $blk.forward($ins[0], null, 0)["out"].sum(null, null);
};
$gc = bt.gradcheck($f, [$xin], null, 0.000001);
ok($gc.ok, "d(block)/d(input) matches central differences, worst relative error = " + str($gc.worst));

$wq = $blk.get("attn").get("q_proj").param("weight");
$f2 = def($ins) {
    return $blk.forward($xin, null, 0)["out"].sum(null, null);
};
$gc2 = bt.gradcheck($f2, [$wq], null, 0.000001);
ok($gc2.ok, "d(block)/d(W_q) matches central differences, worst relative error = " + str($gc2.worst));

print("");
print("========================================");
print("  PASS: " + str($R.pass) + "   FAIL: " + str($R.fail));
print("========================================");
if ($R.fail > 0) { print("  RESULT: FAILURES PRESENT"); }
if ($R.fail == 0) { print("  RESULT: ALL GREEN"); }
