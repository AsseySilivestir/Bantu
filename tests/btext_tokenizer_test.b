// ════════════════════════════════════════════════════════════════════════
//  btext_tokenizer_test.b — byte-level BPE against Hugging Face `tokenizers`.
//
//  tests/fixtures/btext/tok.* were produced by tools/gen_btext_tokenizer_fixtures.py:
//  a BPE trained with the real `tokenizers` library under the Qwen2
//  pre-tokenizer pattern, and the ids it emits for 325 strings (edge cases and
//  a seeded fuzz set). Every one must match EXACTLY.
//
//  Run:  bantu run tests/btext_tokenizer_test.b
// ════════════════════════════════════════════════════════════════════════

include "../btext/tokenizer.b" as tk;

$R = {"pass": 0, "fail": 0};
def ok($cond, $name) {
    if ($cond) { $R.pass = $R.pass + 1; print("  ok    " + $name); }
    else { $R.fail = $R.fail + 1; print("  FAIL  " + $name); }
}

$FX = "tests/fixtures/btext/";
$data = json.parse(readfile($FX + "tok.cases.json"));
$t = tk.load_tokenizer($FX + "tok.vocab.json", $FX + "tok.merges.txt", $data["special"]);

print("");
print("  btext: byte-level BPE tokenizer");
print("  ════════════════════════════════════════");

print("");
print("-- pre-tokenizer --");
def pieces($s) {
    $out = [];
    $ps = tk.pretokenize($s);
    $i = 0;
    while ($i < len($ps)) { push($out, nd_tobytes(nd($ps[$i], "i64"), "u8")); $i = $i + 1; }
    return $out;
}
ok(str(pieces("Hello, world!")) == str(["Hello", ",", " world", "!"]), "words, punctuation, and a leading space stay attached to the word");
ok(str(pieces("it's we'LL")) == str(["it", "'s", " we", "'LL"]), "contractions split, case-insensitively");
ok(str(pieces("x=1234")) == str(["x", "=", "1", "2", "3", "4"]), "digits are split one at a time");
ok(str(pieces("a  b")) == str(["a", " ", " b"]), "a run of spaces keeps its last space for the next word");
ok(str(pieces("a\n\nb")) == str(["a", "\n\n", "b"]), "newlines group together");

print("");
print("-- ids against Hugging Face tokenizers --");
$bad = 0;
$cases = $data["cases"];
$i = 0;
while ($i < len($cases)) {
    $got = $t.encode_ordinary($cases[$i]["text"]);
    if (str($got) != str($cases[$i]["ids"])) {
        $bad = $bad + 1;
        if ($bad <= 3) {
            print("        mismatch on " + json.stringify($cases[$i]["text"]));
            print("          want " + str($cases[$i]["ids"]));
            print("          got  " + str($got));
        }
    }
    $i = $i + 1;
}
ok($bad == 0, str(len($cases)) + " strings (edge cases + 300 fuzzed) all encode to identical ids; mismatches = " + str($bad));

print("");
print("-- special tokens and the chat template --");
$sp = $data["special_text"];
$i = 0;
$sbad = 0;
while ($i < len($sp)) {
    if (str($t.encode($sp[$i]["text"])) != str($sp[$i]["ids"])) { $sbad = $sbad + 1; }
    $i = $i + 1;
}
ok($sbad == 0, "text containing <|im_start|>/<|im_end|>/<|endoftext|> encodes them as single ids");
$ch = $data["chat"];
$i = 0;
$cbad = 0;
$tbad = 0;
while ($i < len($ch)) {
    if ($t.chat_text($ch[$i]["messages"], true) != $ch[$i]["text"]) { $tbad = $tbad + 1; }
    if (str($t.apply_chat_template($ch[$i]["messages"], true)) != str($ch[$i]["ids"])) { $cbad = $cbad + 1; }
    $i = $i + 1;
}
ok($tbad == 0, "the chat template text matches Qwen2.5's (default system prompt, multi-turn, generation prompt)");
ok($cbad == 0, "and the template encodes to the ids Hugging Face gives");

print("");
print("-- round trip: decode(encode(x)) == x, byte for byte --");
$rt = $data["roundtrip"];
$rbad = 0;
$i = 0;
while ($i < len($rt)) {
    if ($t.decode($t.encode($rt[$i])) != $rt[$i]) { $rbad = $rbad + 1; print("        failed: " + json.stringify($rt[$i])); }
    $i = $i + 1;
}
ok($rbad == 0, "emoji, CJK, curly quotes, NBSP, control bytes, all printable ASCII, and a 500-byte run");
$i = 0;
$fbad = 0;
while ($i < len($cases)) {
    if ($t.decode($t.encode_ordinary($cases[$i]["text"])) != $cases[$i]["text"]) { $fbad = $fbad + 1; }
    $i = $i + 1;
}
ok($fbad == 0, "and every one of the 325 differential strings round-trips");
ok($t.decode([]) == "", "decoding nothing gives the empty string");

$threw = false;
try { $t.decode([999999]); } catch ($e) { $threw = true; }
ok($threw, "decoding an unknown id raises by name");

ok($t.decode_lenient([999999]) == "" && $t.decode_lenient([999999] + $t.encode("hi")) == "hi", "decode_lenient skips ids outside the vocabulary instead of raising (a model's output layer can be wider than its tokenizer)");

print("");
print("-- a vocabulary whose tokens are named like dict methods --");
// Qwen's real vocabulary has tokens "items", "keys" and "values". In Bantu a dict key shadows a
// dict method of the same name, which crashed the tokenizer's constructor on the real model.
$bv = {};
$tb = tk._byte_tables();
$bi = 0;
while ($bi < 256) { $bv[$tb["b2u"][$bi]] = $bi; $bi = $bi + 1; }
$bv["items"] = 256;
$bv["keys"] = 257;
$bv["values"] = 258;
$bv["<|im_end|>"] = 259;
$made = null;
$bthrew = false;
try { $made = new _Tokenizer($bv, [], {"<|im_end|>": 259}); } catch ($e) { $bthrew = true; }
ok(!$bthrew, "a tokenizer whose vocabulary contains 'items', 'keys' and 'values' constructs");
ok($made != null && $made.decode($made.encode("items keys values<|im_end|>")) == "items keys values<|im_end|>", "and round-trips text containing them");

print("");
print("-- speed --");
$text = "";
$j = 0;
while ($j < 400) { $text = $text + "The quick brown fox jumps over the lazy dog, and it's 2024. "; $j = $j + 1; }
$t0 = clock();
$ids = $t.encode_ordinary($text);
$dt = clock() - $t0;
print("        " + str(len($text)) + " bytes -> " + str(len($ids)) + " ids in " + str($dt) + " ms (cached words; clock() is in ms)");

print("");
print("========================================");
print("  PASS: " + str($R.pass) + "   FAIL: " + str($R.fail));
print("========================================");
if ($R.fail > 0) { print("  RESULT: FAILURES PRESENT"); }
if ($R.fail == 0) { print("  RESULT: ALL GREEN"); }
