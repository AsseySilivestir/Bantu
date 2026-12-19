// ════════════════════════════════════════════════════════════════════════
//  btext/gguf.b — load Qwen2-family models from llama.cpp GGUF files.
//
//  WP1.1 (GGUF half) of BANTU-LLM / SPEC / 001.
//
//  The header (metadata + tensor table) is parsed natively by qt_gguf_header
//  and tensor bytes are read by range, so a model is loaded one tensor at a
//  time and the file is never held whole in memory.
//
//  Tensor types: F32, F16, BF16, Q8_0, Q4_0, Q4_1, Q5_0, Q5_1, Q4_K, Q6_K (what a
//  "Q4_0" or "Q4_K_M" file contains, including llama.cpp's fallbacks for rows whose
//  length is not a multiple of 256). Any other type raises BY NAME at load time.
//
//  Two load modes:
//    "dequant"   (default) every tensor becomes f32. Correct for every
//                supported type, no memory saving.
//    "quantized" Q8_0 and Q4_0 weight matrices stay packed (int8 / int4) and run
//                through qt_matmul; norms, biases and K-quant tensors are f32.
//                A K-quant (Q4_K/Q6_K) matrix is dequantized to f32, not kept
//                packed: Bantu has no K-quant matmul kernel.
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "llm.b" as llm;
include "quant.b" as quant;
include "tokenizer.b" as tk;

// ggml type id -> [name, elements per block, bytes per block]
def _ggml_type($id) {
    if ($id == 0)  { return ["F32", 1, 4]; }
    if ($id == 1)  { return ["F16", 1, 2]; }
    if ($id == 30) { return ["BF16", 1, 2]; }
    if ($id == 2)  { return ["Q4_0", 32, 18]; }
    if ($id == 3)  { return ["Q4_1", 32, 20]; }
    if ($id == 6)  { return ["Q5_0", 32, 22]; }
    if ($id == 7)  { return ["Q5_1", 32, 24]; }
    if ($id == 8)  { return ["Q8_0", 32, 34]; }
    if ($id == 12) { return ["Q4_K", 256, 144]; }
    if ($id == 14) { return ["Q6_K", 256, 210]; }
    return null;
}

def _numel($dims) {
    $n = 1;
    $i = 0;
    while ($i < len($dims)) { $n = $n * $dims[$i]; $i = $i + 1; }
    return $n;
}

// ── split models ─────────────────────────────────────────────────────────
// Big models are published as several files, "name-00001-of-00002.gguf", "name-00002-of-00002.gguf".
// Every shard has its own header and data; the metadata (architecture, tokenizer) is in shard 1.
// Returns null for an ordinary single file, else {prefix, n, total}.
def _split_info($path) {
    $L = len($path);
    if ($L < 22 || substr($path, $L - 5, 5) != ".gguf") { return null; }
    $t = substr($path, $L - 20, 15);
    if (substr($t, 0, 1) != "-" || substr($t, 6, 4) != "-of-") { return null; }
    $n = num(substr($t, 1, 5));
    $total = num(substr($t, 10, 5));
    if ($n == null || $total == null || $total < 1) { return null; }
    return {"prefix": substr($path, 0, $L - 20), "n": $n, "total": $total};
}
def _pad5($n) {
    $s = str($n);
    while (len($s) < 5) { $s = "0" + $s; }
    return $s;
}

// Open a GGUF file (or every shard of a split one):
// {"path" (shard 1), "kv", "tensors": name -> info, "data_offset", "version", "shards"}.
// Each tensor's info carries "path" and "base" (where ITS file's data section starts),
// so a tensor is located by info["path"] and info["base"] + info["offset"].
def gguf_open($path) {
    $paths = [$path];
    $sp = _split_info($path);
    if ($sp != null && $sp["total"] > 1) {
        $paths = [];
        $k = 1;
        while ($k <= $sp["total"]) {
            $pk = $sp["prefix"] + "-" + _pad5($k) + "-of-" + _pad5($sp["total"]) + ".gguf";
            if (!exists($pk)) {
                throw "This model is split into " + str($sp["total"]) + " files, but '" + $pk + "' was not found.\n"
                    + "Download every part and keep them in the same folder; then open any one of them.";
            }
            push($paths, $pk);
            $k = $k + 1;
        }
    }
    $tensors = {};
    $kv = null;
    $dataoff = 0;
    $version = 0;
    $s = 0;
    while ($s < len($paths)) {
        $h = json.parse(qt_gguf_header($paths[$s]));
        if ($s == 0) { $kv = $h["kv"]; $dataoff = $h["data_offset"]; $version = $h["version"]; }
        $i = 0;
        while ($i < len($h["tensors"])) {
            $info = $h["tensors"][$i];
            $info["path"] = $paths[$s];
            $info["base"] = $h["data_offset"];
            $tensors[$info["name"]] = $info;
            $i = $i + 1;
        }
        $s = $s + 1;
    }
    $cnt = $kv["split.count"];
    if ($cnt != null && $cnt > 1 && len($paths) == 1) {
        throw "This file is one part of a model split into " + str($cnt) + " files, but its name does not follow the "
            + "'-00001-of-0000" + str($cnt) + ".gguf' pattern, so the other parts cannot be found.";
    }
    return {"path": $paths[0], "kv": $kv, "tensors": $tensors, "data_offset": $dataoff, "version": $version, "shards": len($paths)};
}

def _tensor_bytes($g, $info) {
    $ty = _ggml_type($info["type"]);
    if ($ty == null) {
        throw "btext.gguf: tensor '" + $info["name"] + "' has ggml type " + str($info["type"])
            + ", which is not supported (F32 F16 BF16 Q8_0 Q4_0 Q4_1 Q5_0 Q5_1 Q4_K Q6_K)";
    }
    $n = _numel($info["dims"]);
    if ($n % $ty[1] != 0) {
        throw "btext.gguf: tensor '" + $info["name"] + "' has " + str($n) + " elements, not a whole number of " + $ty[0] + " blocks";
    }
    return qt_read_range($info["path"], $info["base"] + $info["offset"], floor($n / $ty[1]) * $ty[2]);
}

// A tensor as an f32 ndarray, shaped like the numpy/HF array: ggml lists dims
// fastest-first, so [ne0, ne1] is rows=ne1, cols=ne0.
def gguf_tensor($g, $name) {
    $info = $g["tensors"][$name];
    if ($info == null) { throw "btext.gguf: the file has no tensor '" + $name + "'"; }
    $flat = qt_dequant_gguf(_tensor_bytes($g, $info), $info["type"], _numel($info["dims"]));
    $shape = [];
    $i = len($info["dims"]) - 1;
    while ($i >= 0) { push($shape, $info["dims"][$i]); $i = $i - 1; }
    return nd_reshape($flat, $shape);
}

// Model configuration from the qwen2.* metadata.
def gguf_config($g) {
    $kv = $g["kv"];
    if ($kv["general.architecture"] != "qwen2") {
        throw "btext.gguf: architecture is '" + str($kv["general.architecture"]) + "'; only qwen2 is supported";
    }
    $need = ["qwen2.block_count", "qwen2.embedding_length", "qwen2.attention.head_count", "qwen2.feed_forward_length"];
    $i = 0;
    while ($i < len($need)) {
        if ($kv[$need[$i]] == null) { throw "btext.gguf: metadata key '" + $need[$i] + "' is missing"; }
        $i = $i + 1;
    }
    $emb = $g["tensors"]["token_embd.weight"];
    if ($emb == null) { throw "btext.gguf: the file has no 'token_embd.weight'"; }
    $nkv = $kv["qwen2.attention.head_count_kv"];
    if ($nkv == null) { $nkv = $kv["qwen2.attention.head_count"]; }
    $c = llm.qwen_config($emb["dims"][1], $kv["qwen2.embedding_length"], $kv["qwen2.block_count"],
                         $kv["qwen2.attention.head_count"], $nkv, $kv["qwen2.feed_forward_length"]);
    if ($kv["qwen2.rope.freq_base"] != null) { $c["rope_base"] = $kv["qwen2.rope.freq_base"] + 0.0; }
    if ($kv["qwen2.attention.layer_norm_rms_epsilon"] != null) { $c["rms_eps"] = $kv["qwen2.attention.layer_norm_rms_epsilon"] + 0.0; }
    $c["tie_embeddings"] = $g["tensors"]["output.weight"] == null;
    return $c;
}

// The tokenizer stored in the file (tokens in id order, merges in rank order).
def gguf_tokenizer($g) {
    $toks = $g["kv"]["tokenizer.ggml.tokens"];
    $merges = $g["kv"]["tokenizer.ggml.merges"];
    if ($toks == null || $merges == null) { throw "btext.gguf: the file has no tokenizer.ggml.tokens / merges"; }
    $vocab = {};
    $i = 0;
    while ($i < len($toks)) { $vocab[$toks[$i]] = $i; $i = $i + 1; }
    $special = {};
    $names = ["<|endoftext|>", "<|im_start|>", "<|im_end|>"];
    $i = 0;
    while ($i < 3) {
        if ($vocab[$names[$i]] != null) { $special[$names[$i]] = $vocab[$names[$i]]; }
        $i = $i + 1;
    }
    return new _Tokenizer($vocab, $merges, $special);
}

// llama.cpp tensor name -> HF name, for layer i or the globals.
def _hf_name($gname) {
    if ($gname == "token_embd.weight") { return "model.embed_tokens.weight"; }
    if ($gname == "output_norm.weight") { return "model.norm.weight"; }
    if ($gname == "output.weight") { return "lm_head.weight"; }
    return null;
}
$_LAYER_MAP = {
    "attn_norm.weight": "input_layernorm.weight", "ffn_norm.weight": "post_attention_layernorm.weight",
    "attn_q.weight": "self_attn.q_proj.weight", "attn_q.bias": "self_attn.q_proj.bias",
    "attn_k.weight": "self_attn.k_proj.weight", "attn_k.bias": "self_attn.k_proj.bias",
    "attn_v.weight": "self_attn.v_proj.weight", "attn_v.bias": "self_attn.v_proj.bias",
    "attn_output.weight": "self_attn.o_proj.weight",
    "ffn_gate.weight": "mlp.gate_proj.weight", "ffn_up.weight": "mlp.up_proj.weight", "ffn_down.weight": "mlp.down_proj.weight"
};

// Any llama.cpp tensor name -> the Hugging Face name (null for tensors a Qwen2
// forward does not use, e.g. rope_freqs).
def hf_name_for($gname) {
    $hf = _hf_name($gname);
    if ($hf == null && len($gname) > 4 && substr($gname, 0, 4) == "blk.") {
        $rest = substr($gname, 4, len($gname));
        $dot = indexOf($rest, ".");
        $hfs = $_LAYER_MAP[substr($rest, $dot + 1, len($rest))];
        if ($hfs != null) { $hf = "model.layers." + substr($rest, 0, $dot) + "." + $hfs; }
    }
    return $hf;
}

// Load a GGUF file into a QwenLM. mode: "dequant" | "quantized". Returns
// {"model", "config", "tokenizer", "gguf"}.
def load_gguf($path, $mode) {
    $m = $mode;
    if ($m == null) { $m = "dequant"; }
    if ($m != "dequant" && $m != "quantized") { throw "btext.load_gguf: mode must be 'dequant' or 'quantized', got '" + str($m) + "'"; }
    $g = gguf_open($path);
    $cfg = gguf_config($g);
    $model = null;
    if ($m == "quantized") { $model = llm.QwenLMSkeleton($cfg); } else { $model = llm.QwenLM($cfg); }
    $sd = {};
    $packed = {};            // HF weight name -> qmat
    for $gname, $info in $g["tensors"].items() {
        $hf = hf_name_for($gname);
        if ($hf == null) { continue; }        // tensors a Qwen2 forward does not use (rope_freqs, ...)
        $isMat = len($info["dims"]) == 2 && contains($gname, ".weight") && !contains($gname, "norm");
        if ($m == "quantized" && $isMat && ($info["type"] == 8 || $info["type"] == 2)) {
            $kind = "q8_0";
            if ($info["type"] == 2) { $kind = "q4_0"; }
            $packed[$hf] = qt_from_blocks(_tensor_bytes($g, $info), $kind, $info["dims"][0], $info["dims"][1]);
        } else {
            $sd[$hf] = gguf_tensor($g, $gname);
        }
    }
    // everything not packed goes through the ordinary loader
    for $hf, $qm in $packed.items() { $model._skip[$hf] = true; }
    $model.load_hf($sd);
    // then install the packed matrices
    $n = $cfg["n_layers"];
    $i = 0;
    while ($i < $n) {
        $p = "model.layers." + str($i) + ".";
        $blk = $model.get("layers." + str($i));
        $att = $blk.get("attn");
        $mlp = $blk.get("mlp");
        $targets = [[$att, "q_proj", "self_attn.q_proj"], [$att, "k_proj", "self_attn.k_proj"],
                    [$att, "v_proj", "self_attn.v_proj"], [$att, "o_proj", "self_attn.o_proj"],
                    [$mlp, "gate_proj", "mlp.gate_proj"], [$mlp, "up_proj", "mlp.up_proj"], [$mlp, "down_proj", "mlp.down_proj"]];
        $j = 0;
        while ($j < len($targets)) {
            $qm = $packed[$p + $targets[$j][2] + ".weight"];
            if ($qm != null) {
                $old = $targets[$j][0].get($targets[$j][1]);
                $b = null;
                if ($old._params["bias"] != null) { $b = $old.param("bias").data; }
                $targets[$j][0]._modules[$targets[$j][1]] = quant.QuantizedLinear($qm, $b);
            }
            $j = $j + 1;
        }
        $i = $i + 1;
    }
    $emb = $packed["model.embed_tokens.weight"];
    if ($emb != null) {
        $model._modules["embed"] = quant.QuantizedEmbedding($emb);
        if ($cfg["tie_embeddings"]) { $model.qhead = $emb; }
    }
    $head = $packed["lm_head.weight"];
    if ($head != null) { $model._modules["lm_head"] = quant.QuantizedLinear($head, null); }
    $model._skip = {};
    return {"model": $model, "config": $cfg, "tokenizer": null, "gguf": $g};
}

// ── describing and vetting a model before loading it ────────────────────
// Iterates with keys(), never .items(): a dict key shadows a dict method of the same name.

def fmt_bytes($n) {
    if ($n >= 1073741824) { return str(round($n / 1073741824.0 * 10) / 10) + " GB"; }
    return str(round($n / 1048576.0 * 10) / 10) + " MB";
}

// {arch, name, layers, params, file_bytes, resident_bytes, types, bad_types}
//   file_bytes      weights as stored
//   resident_bytes  memory "resident" mode needs: Q8_0/Q4_0 matrices stay packed, every
//                   other tensor type is expanded to f32 (4 bytes/weight)
//   types           e.g. "Q4_K x196, Q6_K x29, F32 x141"
//   bad_types       ggml type ids this loader cannot decode
def gguf_summary($g) {
    $kv = $g["kv"];
    $names = keys($g["tensors"]);
    $params = 0;
    $file = 0;
    $res = 0;
    $counts = {};
    $order = [];
    $bad = [];
    $i = 0;
    while ($i < len($names)) {
        $t = $g["tensors"][$names[$i]];
        $n = _numel($t["dims"]);
        $params = $params + $n;
        $ty = _ggml_type($t["type"]);
        $label = "type " + str($t["type"]);
        if ($ty == null) {
            $seen = false;
            $j = 0;
            while ($j < len($bad)) { if ($bad[$j] == $t["type"]) { $seen = true; } $j = $j + 1; }
            if (!$seen) { push($bad, $t["type"]); }
        } else {
            $label = $ty[0];
            $bytes = floor($n / $ty[1]) * $ty[2];
            $file = $file + $bytes;
            if (len($t["dims"]) == 2 && ($t["type"] == 2 || $t["type"] == 8)) { $res = $res + $bytes; }
            else { $res = $res + $n * 4; }
        }
        if ($counts[$label] == null) { $counts[$label] = 0; push($order, $label); }
        $counts[$label] = $counts[$label] + 1;
        $i = $i + 1;
    }
    $parts = [];
    $i = 0;
    while ($i < len($order)) { push($parts, $order[$i] + " x" + str($counts[$order[$i]])); $i = $i + 1; }
    $arch = $kv["general.architecture"];
    $layers = null;
    if ($arch != null) { $layers = $kv[$arch + ".block_count"]; }
    return {"arch": $arch, "name": $kv["general.name"], "layers": $layers, "params": $params,
            "file_bytes": $file, "resident_bytes": $res, "types": join($parts, ", "), "bad_types": $bad};
}

// null if this loader can run the model, otherwise a plain-English reason.
def gguf_check($g) {
    $arch = $g["kv"]["general.architecture"];
    if ($arch != "qwen2") {
        $what = "unknown";
        if ($arch != null) { $what = "'" + $arch + "'"; }
        return "This model's architecture is " + $what + ". Only the Qwen2 family (Qwen2, Qwen2.5, Qwen2.5-Coder and\n"
             + "models built on them) is supported so far. Llama, Mistral, Gemma and Phi models are not implemented yet.";
    }
    $s = gguf_summary($g);
    if (len($s["bad_types"]) > 0) {
        return "This file stores weights in ggml type(s) " + str($s["bad_types"]) + ", which are not supported.\n"
             + "Supported: F32 F16 BF16 Q4_0 Q4_1 Q5_0 Q5_1 Q8_0 Q4_K Q6_K. Try a Q4_0, Q8_0 or Q4_K_M download of the same model.";
    }
    $need = ["qwen2.block_count", "qwen2.embedding_length", "qwen2.attention.head_count", "qwen2.feed_forward_length"];
    $i = 0;
    while ($i < len($need)) {
        if ($g["kv"][$need[$i]] == null) { return "The file is missing the metadata key '" + $need[$i] + "', so the model's shape is unknown."; }
        $i = $i + 1;
    }
    if ($g["tensors"]["token_embd.weight"] == null) { return "The file has no 'token_embd.weight' tensor."; }
    if ($g["kv"]["tokenizer.ggml.tokens"] == null) { return "The file carries no tokenizer (tokenizer.ggml.tokens), so text cannot be encoded."; }
    return null;
}

// A path as typed or dragged into a console: trim, drop surrounding quotes.
def clean_path($s) {
    $t = trim($s);
    if (len($t) >= 2) {
        $f = substr($t, 0, 1);
        $l = substr($t, len($t) - 1, 1);
        if (($f == "\"" && $l == "\"") || ($f == "'" && $l == "'")) { $t = substr($t, 1, len($t) - 2); }
    }
    return trim($t);
}

