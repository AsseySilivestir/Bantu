// ════════════════════════════════════════════════════════════════════════
//  btext/llm.b — a Qwen2-style decoder, in Bantu, over btorch.
//
//  WP1.3 + WP1.4 of BANTU-LLM / SPEC / 001: causal grouped-query attention
//  with a KV cache, RoPE, RMSNorm, SwiGLU, the pre-norm decoder block, and
//  the full model with tied or untied output head.
//
//  Layout conventions
//    * Everything is 2-D: a sequence is [T, d]. There is no batch axis; a
//      batch is a loop. This keeps every matmul a plain 2-D matmul, which is
//      the only shape btorch's matmul backward is written for.
//    * Linear weights are [in, out] (btorch's layout, not PyTorch's [out, in]).
//      load_hf() transposes on the way in.
//    * Keys are cached AFTER RoPE, as llama.cpp and HF do, so a cached key is
//      never rotated twice.
//    * The causal mask is ADDED before the softmax (-1e9), never applied by
//      zeroing weights afterwards, which would leave rows summing to < 1.
//
//  Run the checks:  bantu run tests/btext_llm_test.b
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btorch/nn.b" as nn;

$MASK_NEG = -1000000000.0;

// ── configuration ───────────────────────────────────────────────────────
// Keys: vocab_size d_model n_layers n_heads n_kv_heads d_ff rope_base
//       rms_eps qkv_bias tie_embeddings  (head_dim is derived)
def qwen_config($vocab, $d_model, $n_layers, $n_heads, $n_kv_heads, $d_ff) {
    return {
        "vocab_size": $vocab, "d_model": $d_model, "n_layers": $n_layers,
        "n_heads": $n_heads, "n_kv_heads": $n_kv_heads, "d_ff": $d_ff,
        "rope_base": 1000000.0, "rms_eps": 0.000001,
        "qkv_bias": true, "tie_embeddings": true
    };
}

// Qwen2.5-0.5B, from its published config.json.
def qwen25_0_5b_config() {
    $c = qwen_config(151936, 896, 24, 14, 2, 4864);
    return $c;
}

// Build a config from the text of a Hugging Face config.json.
def config_from_hf($text) {
    $j = json.parse($text);
    $need = ["vocab_size", "hidden_size", "num_hidden_layers",
             "num_attention_heads", "intermediate_size"];
    $i = 0;
    while ($i < len($need)) {
        if ($j[$need[$i]] == null) {
            throw "btext.config_from_hf: config.json has no '" + $need[$i] + "'";
        }
        $i = $i + 1;
    }
    $kv = $j["num_key_value_heads"];
    if ($kv == null) { $kv = $j["num_attention_heads"]; }
    $c = qwen_config($j["vocab_size"], $j["hidden_size"], $j["num_hidden_layers"],
                     $j["num_attention_heads"], $kv, $j["intermediate_size"]);
    if ($j["rope_theta"] != null) { $c["rope_base"] = $j["rope_theta"] + 0.0; }
    if ($j["rms_norm_eps"] != null) { $c["rms_eps"] = $j["rms_norm_eps"] + 0.0; }
    if ($j["tie_word_embeddings"] != null) { $c["tie_embeddings"] = $j["tie_word_embeddings"]; }
    return $c;
}

// ── RoPE ────────────────────────────────────────────────────────────────
// The "rotate half" convention Qwen2/Llama use: the head vector is split into
// two halves [x1, x2] and rotated as [x1*cos - x2*sin, x2*cos + x1*sin], with
// frequency theta_i = base^(-2i/dim) for i in 0..dim/2.
def rope_tables($start, $T, $dim, $base, $dtype) {
    $half = floor($dim / 2);
    $k = nd_astype(nd_arange(0, $half, null), "f64");
    $inv = nd_power($base, nd_multiply($k, 0.0 - 2.0 / $dim, null), null);
    $pos = nd_astype(nd_arange($start, $start + $T, null), "f64");
    $ang = nd_outer($pos, $inv, null);
    $c = nd_cos($ang, null);
    $s = nd_sin($ang, null);
    return {
        "cos": nd_astype(nd_concat([$c, $c], 1), $dtype),
        "sin": nd_astype(nd_concat([$s, $s], 1), $dtype)
    };
}

// x: Tensor [T, dim]. cos/sin: ndarray [T, dim] from rope_tables.
def rope($x, $cos, $sin) {
    $dim = $x.shape()[1];
    $h = floor($dim / 2);
    $parts = bt.split($x, [$h, $h], 1);
    $rot = bt.cat([bt.neg($parts[1]), $parts[0]], 1);
    return bt.add(bt.mul($x, bt.tensor($cos, false)),
                  bt.mul($rot, bt.tensor($sin, false)));
}


// ── skeleton construction ───────────────────────────────────────────────
// Building a model allocates and randomly initialises every weight. A loader
// that is about to replace most of them with packed int8/int4 would briefly
// hold a full f32 model (~2 GB for Qwen2.5-0.5B). In skeleton mode the layers
// are created with 1-element placeholders that remember their real shapes, so
// nothing large exists until a real tensor is loaded into it.
$_SK = {"on": false};     // a dict, because assigning a plain global inside a function does not propagate
def _lin($in, $out, $bias) {
    if ($_SK["on"]) {
        $l = nn.Linear(1, 1, $bias);
        $l.in_features = $in;
        $l.out_features = $out;
        return $l;
    }
    return nn.Linear($in, $out, $bias);
}
def _embed($vocab, $d) {
    if ($_SK["on"]) { return nn.Embedding(1, 1, null); }
    return nn.Embedding($vocab, $d, null);
}

// A one-element tensor holding `v` in the SAME dtype as tensor `t`. In Bantu, `tensor + 0.000001`
// wraps the number as an f64 array, which silently promotes an f32 activation to f64 for the rest
// of the model (slower, and it disables the native f32 attention path). Use this for every
// scalar that meets an activation.
def _like($t, $v) { return bt.tensor(nd_full([1], $v, nd_dtype($t.data)), false); }

// ── RMSNorm ─────────────────────────────────────────────────────────────
// y = x / sqrt(mean(x^2) + eps) * weight. No mean subtraction and no bias:
// that is the whole difference from LayerNorm.
class _RMSNorm extends Module {
    def init($n, $eps) {
        super();
        this.n = $n;
        this.eps = $eps;
        this.register("weight", bt.ones([$n], true));
    }
    def forward($x) {
        $ms = bt.mean(bt.mul($x, $x), 1, true);
        $r = bt.div($x, bt.sqrt(bt.add($ms, _like($ms, this.eps))));
        return bt.mul($r, this.param("weight"));
    }
}
def RMSNorm($n, $eps) { return new _RMSNorm($n, $eps); }

// ── SwiGLU feed-forward ─────────────────────────────────────────────────
// down( silu(gate(x)) * up(x) ), silu(g) = g * sigmoid(g). No biases.
class _SwiGLU extends Module {
    def init($d_model, $d_ff) {
        super();
        this.add("gate_proj", _lin($d_model, $d_ff, false));
        this.add("up_proj", _lin($d_model, $d_ff, false));
        this.add("down_proj", _lin($d_ff, $d_model, false));
    }
    def forward($x) {
        $g = this.get("gate_proj").forward($x);
        $a = bt.mul($g, bt.sigmoid($g));
        return this.get("down_proj").forward(bt.mul($a, this.get("up_proj").forward($x)));
    }
}
def SwiGLU($d_model, $d_ff) { return new _SwiGLU($d_model, $d_ff); }

// ── KV cache ────────────────────────────────────────────────────────────
// One cache per layer: per KV head, the keys (post-RoPE) and values seen so
// far, each an ndarray [S, head_dim]. "len" is S. Memory grows linearly in S.
def new_layer_cache($n_kv_heads) {
    $k = [];
    $v = [];
    $i = 0;
    while ($i < $n_kv_heads) { push($k, null); push($v, null); $i = $i + 1; }
    return {"k": $k, "v": $v, "len": 0, "h": null};
}

// ── causal grouped-query attention ──────────────────────────────────────
class _CausalMHA extends Module {
    def init($d_model, $n_heads, $n_kv_heads, $head_dim, $rope_base, $qkv_bias) {
        super();
        if ($n_heads % $n_kv_heads != 0) {
            throw "btext.CausalMHA: n_heads (" + str($n_heads) + ") must be a multiple of n_kv_heads ("
                + str($n_kv_heads) + ")";
        }
        this.d_model = $d_model;
        this.n_heads = $n_heads;
        this.n_kv_heads = $n_kv_heads;
        this.head_dim = $head_dim;
        this.rope_base = $rope_base;
        this.group = floor($n_heads / $n_kv_heads);
        this.scale = 1.0 / nd_get(nd_sqrt(nd_full([1], $head_dim + 0.0, null), null), [0]);
        this.add("q_proj", _lin($d_model, $n_heads * $head_dim, $qkv_bias));
        this.add("k_proj", _lin($d_model, $n_kv_heads * $head_dim, $qkv_bias));
        this.add("v_proj", _lin($d_model, $n_kv_heads * $head_dim, $qkv_bias));
        this.add("o_proj", _lin($n_heads * $head_dim, $d_model, false));
    }

    // x: Tensor [T, d_model]. cache: a layer cache or null (no caching).
    // position: absolute index of x's first row. Returns {"out", "cache"}.
    def forward($x, $cache, $position) {
        $T = $x.shape()[0];
        $dtype = nd_dtype($x.data);
        // Inference fast path: RoPE, the cache append and the per-head attention in ONE native call
        // (qt_attention) with a preallocated cache that grows in place. Used when no gradient is
        // needed and the model runs in f32; training and f64 checks use the Bantu code below.
        if ($cache != null && $dtype == "f32" && !bt.is_grad_enabled() && $cache["k"][0] == null) {
            if ($cache["h"] == null) { $cache["h"] = qt_kv_new(this.n_kv_heads, this.head_dim, 512); }
            $nq = this.get("q_proj").forward($x);
            $nk = this.get("k_proj").forward($x);
            $nv = this.get("v_proj").forward($x);
            $ctx = qt_attention($nq.data, $nk.data, $nv.data, $cache["h"], $position, this.n_heads, this.rope_base);
            $cache["len"] = qt_kv_len($cache["h"]);
            return {"out": this.get("o_proj").forward(bt.tensor($ctx, false)), "cache": $cache};
        }
        $q = this.get("q_proj").forward($x);
        $k = this.get("k_proj").forward($x);
        $v = this.get("v_proj").forward($x);
        $tab = rope_tables($position, $T, this.head_dim, this.rope_base, $dtype);
        $qh = bt.chunk($q, this.n_heads, 1);
        $kh = bt.chunk($k, this.n_kv_heads, 1);
        $vh = bt.chunk($v, this.n_kv_heads, 1);

        $past = 0;
        if ($cache != null) { $past = $cache["len"]; }
        if ($past != $position && $cache != null) {
            throw "btext.CausalMHA: position " + str($position) + " does not match the cache length "
                + str($past) + " -- a cache must be fed contiguous positions";
        }

        // Rotate and extend the keys/values, one KV head at a time.
        $K = [];
        $V = [];
        $g = 0;
        while ($g < this.n_kv_heads) {
            $kr = rope($kh[$g], $tab["cos"], $tab["sin"]);
            $vv = $vh[$g];
            if ($cache != null && $cache["k"][$g] != null) {
                $kr = bt.cat([bt.tensor($cache["k"][$g], false), $kr], 0);
                $vv = bt.cat([bt.tensor($cache["v"][$g], false), $vv], 0);
            }
            push($K, $kr);
            push($V, $vv);
            $g = $g + 1;
        }
        $S = $past + $T;

        // Additive causal mask: row i is absolute position past+i, and may
        // see columns 0..past+i. A single query row sees everything.
        $mask = null;
        if ($T > 1) {
            $rows = nd_reshape(nd_arange($past, $past + $T, null), [$T, 1]);
            $cols = nd_reshape(nd_arange(0, $S, null), [1, $S]);
            $mask = bt.tensor(nd_multiply(nd_astype(nd_greater($cols, $rows, null), $dtype),
                                          $MASK_NEG, null), false);
        }

        $outs = [];
        $h = 0;
        while ($h < this.n_heads) {
            $j = floor($h / this.group);
            $qr = rope($qh[$h], $tab["cos"], $tab["sin"]);
            $sc = bt.mul(bt.matmul($qr, bt.transpose($K[$j])), _like($qr, this.scale));
            if ($mask != null) { $sc = bt.add($sc, $mask); }
            push($outs, bt.matmul(nn.softmax($sc), $V[$j]));
            $h = $h + 1;
        }
        $ctx = bt.cat($outs, 1);
        $out = this.get("o_proj").forward($ctx);

        // Detached copies go into the cache so it never holds a tape.
        $newc = null;
        if ($cache != null) {
            $nk = [];
            $nv = [];
            $g = 0;
            while ($g < this.n_kv_heads) {
                push($nk, nd_ascontiguous($K[$g].data));
                push($nv, nd_ascontiguous($V[$g].data));
                $g = $g + 1;
            }
            $newc = {"k": $nk, "v": $nv, "len": $S};
        }
        return {"out": $out, "cache": $newc};
    }
}
def CausalMHA($d_model, $n_heads, $n_kv_heads, $head_dim, $rope_base, $qkv_bias) {
    return new _CausalMHA($d_model, $n_heads, $n_kv_heads, $head_dim, $rope_base, $qkv_bias);
}

// ── decoder block ───────────────────────────────────────────────────────
// x = x + attn(norm1(x));  x = x + mlp(norm2(x))
class _QwenDecoderBlock extends Module {
    def init($cfg) {
        super();
        $hd = floor($cfg["d_model"] / $cfg["n_heads"]);
        this.add("input_norm", RMSNorm($cfg["d_model"], $cfg["rms_eps"]));
        this.add("attn", CausalMHA($cfg["d_model"], $cfg["n_heads"], $cfg["n_kv_heads"], $hd,
                                   $cfg["rope_base"], $cfg["qkv_bias"]));
        this.add("post_norm", RMSNorm($cfg["d_model"], $cfg["rms_eps"]));
        this.add("mlp", SwiGLU($cfg["d_model"], $cfg["d_ff"]));
    }
    def forward($x, $cache, $position) {
        $a = this.get("attn").forward(this.get("input_norm").forward($x), $cache, $position);
        $h = bt.add($x, $a["out"]);
        $m = this.get("mlp").forward(this.get("post_norm").forward($h));
        return {"out": bt.add($h, $m), "cache": $a["cache"]};
    }
}
def QwenDecoderBlock($cfg) { return new _QwenDecoderBlock($cfg); }

// ── the model ───────────────────────────────────────────────────────────
class _QwenLM extends Module {
    def init($cfg) {
        super();
        this.cfg = $cfg;
        this.qhead = null;      // packed tied head, set by quantize_model
        this.rhead = null;      // memory-mapped tied head (a qt_raw_load handle), set by load_gguf_mapped
        this.tracing = false;   // true: forward() records each layer's time and size into this.trace
        this.trace = [];
        this.shead = null;      // streamed tied head {path, offset, type, K, N, block, direct}, set by load_gguf_stream
        this._skip = {};        // HF names already supplied in quantized form
        this.skeleton = false;  // true: weights are placeholders, shapes are not checked on load
        this.add("embed", _embed($cfg["vocab_size"], $cfg["d_model"]));
        $i = 0;
        while ($i < $cfg["n_layers"]) {
            this.add("layers." + str($i), QwenDecoderBlock($cfg));
            $i = $i + 1;
        }
        this.add("norm", RMSNorm($cfg["d_model"], $cfg["rms_eps"]));
        if (!$cfg["tie_embeddings"]) {
            this.add("lm_head", _lin($cfg["d_model"], $cfg["vocab_size"], false));
        }
    }

    def new_cache() {
        $c = [];
        $i = 0;
        while ($i < this.cfg["n_layers"]) {
            push($c, new_layer_cache(this.cfg["n_kv_heads"]));
            $i = $i + 1;
        }
        return $c;
    }

    // ids: list of token ids. cache: new_cache() or null. position: index of
    // ids[0]. last_only: return logits for the final row only (what generation
    // needs, and 1/T of the cost of the LM head during prefill).
    // Returns {"logits": Tensor, "cache": updated cache or null}.
    def forward($ids, $cache, $position, $last_only) {
        $x = this.get("embed").forward($ids);
        $newc = null;
        if ($cache != null) { $newc = []; }
        $i = 0;
        while ($i < this.cfg["n_layers"]) {
            $lc = null;
            if ($cache != null) { $lc = $cache[$i]; }
            $t0 = clock();
            $r = this.get("layers." + str($i)).forward($x, $lc, $position);
            $x = $r["out"];
            if ($cache != null) { push($newc, $r["cache"]); }
            if (this.tracing) {
                // what the live view shows: real time spent in this layer, and the largest value in its output
                push(this.trace, {"layer": $i + 1, "ms": clock() - $t0,
                     "mag": nd_get(nd_reshape(nd_max(nd_abs($x.data), null, null), [1]), [0])});
            }
            $i = $i + 1;
        }
        $x = this.get("norm").forward($x);
        if ($last_only == true) {
            $T = $x.shape()[0];
            $x = bt.index_select($x, 0, [$T - 1]);
        }
        $logits = null;
        if (this.rhead != null) {
            $logits = bt.tensor(qt_raw_matmul($x.data, this.rhead, false), false);
        } else if (this.shead != null) {
            $sh = this.shead;
            $logits = bt.tensor(qt_stream_matmul($x.data, $sh["path"], $sh["offset"], $sh["type"], $sh["K"], $sh["N"], $sh["block"], $sh["direct"]), false);
        } else if (this.qhead != null) {
            $qh = this.qhead;
            $logits = bt._mk(qt_matmul($x.data, $qh), [$x], "qhead", def($gr) { return [qt_matmul_t($gr, $qh)]; });
        } else if (this.cfg["tie_embeddings"]) {
            // logits^T = E @ x^T. Written this way round so the 151936 x d embedding
            // table is the left operand as stored; x @ E^T makes numba build a
            // transposed working copy of the table (1.09 GB at Qwen2.5-0.5B's size).
            $logits = bt.transpose(bt.matmul(this.get("embed").param("weight"), bt.transpose($x)));
        } else {
            $logits = this.get("lm_head").forward($x);
        }
        return {"logits": $logits, "cache": $newc};
    }

    // Weights from a Hugging Face state dict (name -> ndarray, [out, in]).
    // Every tensor is checked for presence and shape; a mismatch raises by
    // name rather than loading something silently wrong.
    def load_hf($sd) {
        $dt = bt.get_default_dtype();
        $cfg = this.cfg;
        this._put($sd, "model.embed_tokens.weight", this.get("embed").param("weight"), false, $dt);
        this._put($sd, "model.norm.weight", this.get("norm").param("weight"), false, $dt);
        $i = 0;
        while ($i < $cfg["n_layers"]) {
            $p = "model.layers." + str($i) + ".";
            $b = this.get("layers." + str($i));
            $a = $b.get("attn");
            this._put($sd, $p + "input_layernorm.weight", $b.get("input_norm").param("weight"), false, $dt);
            this._put($sd, $p + "post_attention_layernorm.weight", $b.get("post_norm").param("weight"), false, $dt);
            $names = ["q_proj", "k_proj", "v_proj"];
            $j = 0;
            while ($j < 3) {
                $lin = $a.get($names[$j]);
                this._put($sd, $p + "self_attn." + $names[$j] + ".weight", $lin.param("weight"), true, $dt);
                if ($cfg["qkv_bias"]) {
                    this._put($sd, $p + "self_attn." + $names[$j] + ".bias", $lin.param("bias"), false, $dt);
                }
                $j = $j + 1;
            }
            this._put($sd, $p + "self_attn.o_proj.weight", $a.get("o_proj").param("weight"), true, $dt);
            this._put($sd, $p + "mlp.gate_proj.weight", $b.get("mlp").get("gate_proj").param("weight"), true, $dt);
            this._put($sd, $p + "mlp.up_proj.weight", $b.get("mlp").get("up_proj").param("weight"), true, $dt);
            this._put($sd, $p + "mlp.down_proj.weight", $b.get("mlp").get("down_proj").param("weight"), true, $dt);
            $i = $i + 1;
        }
        if (!$cfg["tie_embeddings"]) {
            this._put($sd, "lm_head.weight", this.get("lm_head").param("weight"), true, $dt);
        }
        return this;
    }
    def _put($sd, $name, $param, $transpose, $dt) {
        if (this._skip[$name] != null) { return null; }
        $src = $sd[$name];
        if ($src == null) { throw "btext.load_hf: the checkpoint has no tensor '" + $name + "'"; }
        if ($transpose) { $src = nd_ascontiguous(nd_transpose($src, null)); }
        $want = $param.shape();
        $got = nd_shape($src);
        if (!this.skeleton && str($want) != str($got)) {
            throw "btext.load_hf: '" + $name + "' has shape " + str($got) + " but the model wants " + str($want);
        }
        $param.data = nd_astype($src, $dt);
    }
}
def QwenLM($cfg) { return new _QwenLM($cfg); }

// A model whose weights are placeholders until load_hf / a loader fills them in.
// Every tensor must then be supplied (or installed packed) before use.
def QwenLMSkeleton($cfg) {
    $_SK["on"] = true;
    $m = new _QwenLM($cfg);
    $_SK["on"] = false;
    $m.skeleton = true;
    return $m;
}

// Freeze every parameter of a module (no gradients are tracked for them).
def freeze($module) {
    $ps = $module.parameters();
    $i = 0;
    while ($i < len($ps)) { $ps[$i].requires_grad = false; $i = $i + 1; }
    return $module;
}

// Keep only the first $n positions of a model cache (what a speculative round
// does with the draft tokens the target rejected).
def cache_truncate($cache, $n) {
    $i = 0;
    while ($i < len($cache)) {
        $lc = $cache[$i];
        if ($lc["h"] != null) {
            if ($lc["len"] > $n) { qt_kv_truncate($lc["h"], $n); $lc["len"] = qt_kv_len($lc["h"]); }
        } else if ($lc["len"] > $n) {
            $g = 0;
            while ($g < len($lc["k"])) {
                if ($lc["k"][$g] != null) {
                    $lc["k"][$g] = nd_ascontiguous(nd_slice($lc["k"][$g], [[0, $n, 1]]));
                    $lc["v"][$g] = nd_ascontiguous(nd_slice($lc["v"][$g], [[0, $n, 1]]));
                }
                $g = $g + 1;
            }
            $lc["len"] = $n;
        }
        $i = $i + 1;
    }
    return $cache;
}
