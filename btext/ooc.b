// ════════════════════════════════════════════════════════════════════════
//  btext/ooc.b — out-of-core inference: the weights stay in the GGUF file.
//
//  load_gguf_stream() builds a model whose matrices are not in memory at all.
//  Every matmul calls qt_stream_matmul, which reads the weight in row-blocks of
//  at most `block_bytes` (default 4 MiB) through two page-aligned ping-pong
//  buffers, overlapping the read of block i+1 with the multiply of block i.
//  Resident memory is the small tensors (norms, biases) plus the KV cache and
//  two buffers, independent of model size: a model larger than RAM runs, at
//  the speed of the disk.
//
//  Each token reads the whole model once, so decoding is disk-bound; the
//  remedy for that is speculative decoding (speculative.b), which verifies
//  several tokens per read.
//
//  Inference only: there is no backward through a streamed layer.
//  Not implemented from the original OOC proposal: the Johnson-Lindenstrauss
//  compressed KV cache (lossy, and unvalidated against model quality here).
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "llm.b" as llm;
include "gguf.b" as gg;

class _StreamedLinear extends Module {
    // spec: {path, offset, type, K, N, block, direct}. bias: ndarray or null.
    def init($spec, $bias) {
        super();
        this.spec = $spec;
        this.in_features = $spec["K"];
        this.out_features = $spec["N"];
        this.has_bias = $bias != null;
        if ($bias != null) { this.register("bias", bt.tensor(nd_astype($bias, bt.get_default_dtype()), false)); }
    }
    def forward($x) {
        $s = this.spec;
        $t = bt._asT($x);
        $y = bt.tensor(qt_stream_matmul($t.data, $s["path"], $s["offset"], $s["type"], $s["K"], $s["N"], $s["block"], $s["direct"]), false);
        if (this.has_bias) { $y = bt.add($y, this.param("bias")); }
        return $y;
    }
}

// Rows of a [vocab, d] table read on demand: one small ranged read per token.
class _StreamedEmbedding extends Module {
    def init($spec) {
        super();
        this.spec = $spec;
        $geom = gg._ggml_type($spec["type"]);
        this.rowbytes = floor($spec["K"] / $geom[1]) * $geom[2];
    }
    def forward($ids) {
        $s = this.spec;
        $rows = [];
        $i = 0;
        while ($i < len($ids)) {
            if ($ids[$i] < 0 || $ids[$i] >= $s["N"]) { throw "btext.embedding: token id " + str($ids[$i]) + " is outside the vocabulary (" + str($s["N"]) + ")"; }
            $raw = qt_read_range($s["path"], $s["offset"] + $ids[$i] * this.rowbytes, this.rowbytes);
            push($rows, nd_reshape(qt_dequant_gguf($raw, $s["type"], $s["K"]), [1, $s["K"]]));
            $i = $i + 1;
        }
        return bt.tensor(nd_astype(nd_concat($rows, 0), bt.get_default_dtype()), false);
    }
}

def _map_raw($sp) { return qt_raw_load($sp["path"], $sp["offset"], $sp["type"], $sp["K"], $sp["N"], true); }

class _MappedLinear extends Module {
    def init($raw, $bias) {
        super();
        this.raw = $raw;
        this.has_bias = $bias != null;
        if ($bias != null) { this.register("bias", bt.tensor(nd_astype($bias, bt.get_default_dtype()), false)); }
    }
    def forward($x) {
        $t = bt._asT($x);
        $y = bt.tensor(qt_raw_matmul($t.data, this.raw, false), false);
        if (this.has_bias) { $y = bt.add($y, this.param("bias")); }
        return $y;
    }
}
class _MappedEmbedding extends Module {
    def init($raw) { super(); this.raw = $raw; }
    def forward($ids) {
        return bt.tensor(nd_astype(qt_raw_rows(this.raw, nd($ids, "i64")), bt.get_default_dtype()), false);
    }
}

def _spec($g, $name, $block, $direct) {
    $t = $g["tensors"][$name];
    if ($t == null) { throw "btext.gguf: the file has no tensor '" + $name + "'"; }
    if (len($t["dims"]) != 2) { throw "btext.gguf: tensor '" + $name + "' is not a matrix"; }
    return {"path": $t["path"], "offset": $t["base"] + $t["offset"], "type": $t["type"],
            "K": $t["dims"][0], "N": $t["dims"][1], "block": $block, "direct": $direct};
}

// opts: block_bytes (4194304), direct (false: bypass the page cache with
// O_DIRECT on Linux; falls back to buffered reads if refused).
// Returns {"model", "config", "tokenizer", "gguf"} like load_gguf.
def load_gguf_stream($path, $opts) { return _load_external($path, $opts, "stream"); }

// Memory-mapped: the matrices are not copied anywhere. They are the operating system's cache of
// the GGUF file, read in by the OS on first use and evicted by it under memory pressure. Fast
// whenever the file fits in free RAM (no per-word disk reads); private memory use stays tiny.
def load_gguf_mapped($path, $opts) { return _load_external($path, $opts, "mapped"); }

def _load_external($path, $opts, $kind) {
    $block = 4194304;
    $direct = false;
    if ($opts != null && $opts["block_bytes"] != null) { $block = $opts["block_bytes"]; }
    if ($opts != null && $opts["direct"] != null) { $direct = $opts["direct"]; }
    $g = gg.gguf_open($path);
    $cfg = gg.gguf_config($g);
    $model = llm.QwenLMSkeleton($cfg);
    $sd = {};
    $streamed = {};
    for $gname, $info in $g["tensors"].items() {
        $hf = gg.hf_name_for($gname);
        if ($hf == null) { continue; }
        $isMat = len($info["dims"]) == 2 && contains($gname, ".weight") && !contains($gname, "norm");
        if ($isMat) { $streamed[$hf] = _spec($g, $gname, $block, $direct); }
        else { $sd[$hf] = gg.gguf_tensor($g, $gname); }
    }
    for $hf, $sp in $streamed.items() { $model._skip[$hf] = true; }
    $model.load_hf($sd);
    $i = 0;
    while ($i < $cfg["n_layers"]) {
        $p = "model.layers." + str($i) + ".";
        $blk = $model.get("layers." + str($i));
        $att = $blk.get("attn");
        $mlp = $blk.get("mlp");
        $targets = [[$att, "q_proj", "self_attn.q_proj"], [$att, "k_proj", "self_attn.k_proj"],
                    [$att, "v_proj", "self_attn.v_proj"], [$att, "o_proj", "self_attn.o_proj"],
                    [$mlp, "gate_proj", "mlp.gate_proj"], [$mlp, "up_proj", "mlp.up_proj"], [$mlp, "down_proj", "mlp.down_proj"]];
        $j = 0;
        while ($j < len($targets)) {
            $sp = $streamed[$p + $targets[$j][2] + ".weight"];
            if ($sp != null) {
                $old = $targets[$j][0].get($targets[$j][1]);
                $b = null;
                if ($old._params["bias"] != null) { $b = $old.param("bias").data; }
                if ($kind == "mapped") { $targets[$j][0]._modules[$targets[$j][1]] = new _MappedLinear(_map_raw($sp), $b); }
                else { $targets[$j][0]._modules[$targets[$j][1]] = new _StreamedLinear($sp, $b); }
            }
            $j = $j + 1;
        }
        $i = $i + 1;
    }
    $emb = $streamed["model.embed_tokens.weight"];
    if ($emb != null) {
        if ($kind == "mapped") {
            $raw = _map_raw($emb);
            $model._modules["embed"] = new _MappedEmbedding($raw);
            if ($cfg["tie_embeddings"]) { $model.rhead = $raw; }
        } else {
            $model._modules["embed"] = new _StreamedEmbedding($emb);
            if ($cfg["tie_embeddings"]) { $model.shead = $emb; }
        }
    }
    $head = $streamed["lm_head.weight"];
    if ($head != null) {
        if ($kind == "mapped") { $model._modules["lm_head"] = new _MappedLinear(_map_raw($head), null); }
        else { $model._modules["lm_head"] = new _StreamedLinear($head, null); }
    }
    $model._skip = {};
    return {"model": $model, "config": $cfg, "tokenizer": null, "gguf": $g};
}
