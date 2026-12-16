// ════════════════════════════════════════════════════════════════════════
//  btext_lora_test.b — LoRA, SFT, generation, sampling.
//  BANTU-LLM / SPEC / 001, work packages 1.6, 2.3, 2.5 (CPU parts).
//
//  Run:  bantu run tests/btext_lora_test.b
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btorch/nn.b" as nn;
include "../btext/llm.b" as llm;
include "../btext/tokenizer.b" as tk;
include "../btext/lora.b" as lora;
include "../btext/sft.b" as sft;
include "../btext/generate.b" as gen;

$R = {"pass": 0, "fail": 0};
def ok($cond, $name) {
    if ($cond) { $R.pass = $R.pass + 1; print("  ok    " + $name); }
    else { $R.fail = $R.fail + 1; print("  FAIL  " + $name); }
}
def sc($x) { return nd_get(nd_reshape($x, [1]), [0]); }
def maxdiff($a, $b) { return sc(nd_max(nd_abs(nd_subtract($a, $b, null), null), null, null)); }

$FX = "tests/fixtures/btext/";
$data = json.parse(readfile($FX + "tok.cases.json"));
$tok = tk.load_tokenizer($FX + "tok.vocab.json", $FX + "tok.merges.txt", $data["special"]);
$IDS = [3, 17, 5, 42, 8];

def freshModel() {
    bt.manual_seed(11);
    nd_seed(11);
    return llm.QwenLM(llm.qwen_config(560, 16, 1, 4, 2, 24));
}

print("");
print("  btext: LoRA, SFT, generation");
print("  ════════════════════════════════════════");

print("");
print("-- LoRALinear --");
$m = freshModel();
$base = $m.forward($IDS, null, 0, false)["logits"].data;
lora.lora_wrap($m, 0, 8.0, false);
ok(maxdiff($m.forward($IDS, null, 0, false)["logits"].data, $base) == 0, "rank 0 is numerically identical to the base model");
$m = freshModel();
lora.lora_wrap($m, 4, 8.0, false);
ok(maxdiff($m.forward($IDS, null, 0, false)["logits"].data, $base) == 0, "rank 4 starts exactly at the base model (B = 0)");

$lp = lora.lora_parameters($m);
$want = 4 * (16 * 4 + 4 * 16) / 1;   // q: 16->16, o: 16->16 ; k,v: 16->8
$want = (16 * 4 + 4 * 16) + (16 * 4 + 4 * 8) + (16 * 4 + 4 * 8) + (16 * 4 + 4 * 16);
$have = 0;
$i = 0;
while ($i < len($lp)) { $have = $have + $lp[$i].size(); $i = $i + 1; }
ok($have == $want, "only the A and B matrices are LoRA parameters (" + str($have) + " elements = " + str($want) + " expected)");
$trainable = 0;
$all = $m.parameters();
$i = 0;
while ($i < len($all)) { if ($all[$i].requires_grad) { $trainable = $trainable + 1; } $i = $i + 1; }
ok($trainable == len($lp), "and nothing else requires a gradient");

// B is zero at init, so give it values for the remaining checks
$q = $m.get("layers.0").get("attn").get("q_proj");
$q.param("lora_B").data = nd_random_normal([4, 16], 0.0, 0.3);
$k = $m.get("layers.0").get("attn").get("k_proj");
$k.param("lora_B").data = nd_random_normal([4, 8], 0.0, 0.3);
$unmerged = $m.forward($IDS, null, 0, false)["logits"].data;
ok(maxdiff($unmerged, $base) > 0.001, "a non-zero adapter changes the output");

$A = $q.param("lora_A");
$f = def($ins) { return $m.forward($IDS, null, 0, false)["logits"].sum(null, null); };
$gc = bt.gradcheck($f, [$q.param("lora_B")], null, 0.000001);
ok($gc.ok, "d(logits)/dB matches central differences, worst = " + str($gc.worst));
$gc2 = bt.gradcheck($f, [$A], null, 0.000001);
ok($gc2.ok, "d(logits)/dA matches central differences, worst = " + str($gc2.worst));

lora.lora_merge($m);
$merged = $m.forward($IDS, null, 0, false)["logits"].data;
ok(maxdiff($merged, $unmerged) < 0.000000000001, "merging folds the adapter into the base weight without changing the output");
ok(len(lora.lora_parameters($m)) == 0, "and leaves plain Linears (no LoRA parameters remain)");

print("");
print("-- schedule --");
$s = lora.CosineWithWarmup(100, 10, 0.01, 0.0);
ok(maxdiff(nd([$s.lr_at(0)], "f64"), nd([0.001], "f64")) < 1e-12, "warmup starts at peak/warmup");
ok(maxdiff(nd([$s.lr_at(9)], "f64"), nd([0.01], "f64")) < 1e-12, "and reaches the peak at the end of warmup");
ok($s.lr_at(100) < 1e-12, "cosine decays to min_lr at the end");
ok($s.lr_at(55) > 0.004 && $s.lr_at(55) < 0.006, "and is about half the peak at the midpoint");

print("");
print("-- SFT: the model learns an instruction, the base stays frozen --");
$m = freshModel();
lora.lora_wrap($m, 8, 16.0, true);
$w0 = nd_copy($m.get("layers.0").get("attn").get("q_proj").base.param("weight").data);
$e0 = nd_copy($m.get("embed").param("weight").data);
$ex = [
    {"prompt": "paraphrase: the cat sat on the mat", "response": "the cat is sitting on the mat"},
    {"prompt": "paraphrase: it is a fine day", "response": "the weather is nice today"}
];
$enc = sft.sft_encode($tok, $ex, 256);
ok(len($enc) == 2 && $enc[0]["start"] > 5, "examples encode with the prompt masked (loss starts at token " + str($enc[0]["start"]) + ")");
$losses = sft.sft_train($m, $enc, {"epochs": 150, "lr": 0.03, "accum": 2, "warmup": 3, "clip": 1.0});
print("        loss: " + str($losses[0]) + " -> " + str($losses[len($losses) - 1]) + " over " + str(len($losses)) + " steps");
ok($losses[len($losses) - 1] < $losses[0] * 0.1, "the loss falls to under a tenth of its starting value");
ok(maxdiff($m.get("layers.0").get("attn").get("q_proj").base.param("weight").data, $w0) == 0, "the frozen base weight is bit-identical after training");
ok(maxdiff($m.get("embed").param("weight").data, $e0) == 0, "and so is the embedding table");

print("");
print("-- generation --");
$o = {"max_tokens": 30, "temperature": 0.0};
$reply = gen.chat($m, $tok, [{"role": "user", "content": "paraphrase: the cat sat on the mat"}], $o);
print("        reply: " + json.stringify($reply));
ok($reply == "the cat is sitting on the mat", "the fine-tuned model reproduces its training response and stops at <|im_end|>");
$reply2 = gen.chat($m, $tok, [{"role": "user", "content": "paraphrase: the cat sat on the mat"}], $o);
ok($reply2 == $reply, "greedy decoding is deterministic");

$ids = $tok.apply_chat_template([{"role": "user", "content": "paraphrase: it is a fine day"}], true);
$g1 = gen.generate_ids($m, $ids, {"max_tokens": 12, "temperature": 0.9, "seed": 5});
$g2 = gen.generate_ids($m, $ids, {"max_tokens": 12, "temperature": 0.9, "seed": 5});
ok(str($g1["ids"]) == str($g2["ids"]), "a sampling seed reproduces the exact token sequence");
$g3 = gen.generate_ids($m, $ids, {"max_tokens": 12, "temperature": 0.9, "top_k": 1, "seed": 9});
$g4 = gen.generate_ids($m, $ids, {"max_tokens": 12, "temperature": 0.0});
ok(str($g3["ids"]) == str($g4["ids"]), "top_k = 1 is greedy");
$g5 = gen.generate_ids($m, $ids, {"max_tokens": 3, "temperature": 0.0, "stop_ids": []});
ok(len($g5["ids"]) == 3 && $g5["stop"] == "length", "max_tokens bounds the output and reports why it stopped");

print("");
print("-- adapter files --");
$bytes = lora.save_lora($m, "btext_test_tmp_adapter.safetensors");
print("        adapter file: " + str($bytes) + " bytes");
$m2 = freshModel();
lora.lora_wrap($m2, 8, 16.0, true);
lora.load_lora($m2, "btext_test_tmp_adapter.safetensors");
$a = $m.forward($IDS, null, 0, false)["logits"].data;
$b = $m2.forward($IDS, null, 0, false)["logits"].data;
ok(maxdiff($a, $b) < 0.0001, "a saved adapter, loaded into a fresh base model, gives the same logits (to F32 precision)");
$m3 = freshModel();
lora.lora_wrap($m3, 4, 16.0, true);
$threw = false;
try { lora.load_lora($m3, "btext_test_tmp_adapter.safetensors"); } catch ($e) { $threw = true; }
ok($threw, "loading an adapter of the wrong rank raises by name");

print("");
print("========================================");
print("  PASS: " + str($R.pass) + "   FAIL: " + str($R.fail));
print("========================================");
if ($R.fail > 0) { print("  RESULT: FAILURES PRESENT"); }
if ($R.fail == 0) { print("  RESULT: ALL GREEN"); }
