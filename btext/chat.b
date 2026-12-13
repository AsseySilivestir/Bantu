// btext/chat.b — run a Qwen2-family model from a local Hugging Face folder.
//
//   BTEXT_MODEL=/path/to/Qwen2.5-0.5B-Instruct \
//   BTEXT_PROMPT="paraphrase: the cat sat on the mat" \
//   bantu run btext/chat.b
//
// The folder needs config.json, model.safetensors, vocab.json, merges.txt.
// Optional: BTEXT_LORA (adapter .safetensors, merged into the base for speed),
//           BTEXT_MAX_TOKENS (default 128), BTEXT_TEMP (default 0 = greedy).
// Weights load as f32 (half the memory of f64). This is a CPU interpreter: see
// docs/btext.md for what speed and memory to expect.

include "../btorch/btorch.b" as bt;
include "llm.b" as llm;
include "tokenizer.b" as tk;
include "safetensors.b" as st;
include "generate.b" as gen;
include "lora.b" as lora;

$dir = env("BTEXT_MODEL");
$prompt = env("BTEXT_PROMPT");
if ($dir == null || $dir == "" || $prompt == null || $prompt == "") {
    print("usage: BTEXT_MODEL=<folder> BTEXT_PROMPT=<text> bantu run btext/chat.b");
} else {
    bt.set_default_dtype("f32");
    $cfg = llm.config_from_hf(readfile($dir + "/config.json"));
    $tok = tk.load_tokenizer($dir + "/vocab.json", $dir + "/merges.txt", tk.qwen_special());
    $model = llm.QwenLM($cfg);
    $model.load_hf(st.load_safetensors($dir + "/model.safetensors", "f32"));
    $ad = env("BTEXT_LORA");
    if ($ad != null && $ad != "") {
        $info = st.safetensors_info($ad);
        $any = null;
        for $n, $t in $info.items() { if (contains($n, "layers.0.attn.q_proj.lora_A")) { $any = $t; } }
        if ($any == null) { throw "btext.chat: " + $ad + " has no layers.0.attn.q_proj.lora_A"; }
        $rank = $any["shape"][1];
        $mlp = false;
        for $n, $t in $info.items() { if (contains($n, "mlp.")) { $mlp = true; } }
        lora.lora_wrap($model, $rank, float($rank), $mlp);   // alpha is only a scale; see docs
        lora.load_lora($model, $ad);
        lora.lora_merge($model);
    }
    $mt = env("BTEXT_MAX_TOKENS");
    $tp = env("BTEXT_TEMP");
    $opts = {"max_tokens": 128, "temperature": 0.0};
    if ($mt != null && $mt != "") { $opts["max_tokens"] = int($mt); }
    if ($tp != null && $tp != "") { $opts["temperature"] = float($tp); }
    print(gen.chat($model, $tok, [{"role": "user", "content": $prompt}], $opts));
}
