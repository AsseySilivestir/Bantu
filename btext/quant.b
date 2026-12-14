// ════════════════════════════════════════════════════════════════════════
//  btext/quant.b — int8 / int4 weights for inference and QLoRA (WP1.5, CPU).
//
//  A QuantizedLinear holds a packed weight (native handle from qt_pack or
//  qt_from_blocks) and runs y = x @ W^T with the native qt_matmul: activations
//  are quantized per group of 32, products accumulate in int32, scales apply in
//  float. The packed weight is not a parameter and never changes.
//
//  Backward: the gradient with respect to x is  g @ W  with W dequantized
//  (qt_matmul_t). That treats the activation rounding in the forward pass as
//  the identity (a straight-through estimator), the standard choice for
//  training through quantized layers. It is why LoRA adapters can be trained
//  on top of a quantized base.
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btorch/nn.b" as nn;
include "llm.b" as llm;

def _qbackward($qm) {
    return def($gr) { return [qt_matmul_t($gr, $qm)]; };
}

// y = x @ W^T for a packed W, differentiable in x only.
def qlinear_apply($x, $qm) {
    $tx = bt._asT($x);
    return bt._mk(qt_matmul($tx.data, $qm), [$tx], "qmatmul", _qbackward($qm));
}

class _QuantizedLinear extends Module {
    // qm: packed weight, [N=out, K=in]. bias: ndarray [out] or null.
    def init($qm, $bias) {
        super();
        this.qm = $qm;
        $sh = qt_shape($qm);
        this.in_features = nd_get($sh, [0]);
        this.out_features = nd_get($sh, [1]);
        if ($bias != null) {
            $b = bt.tensor(nd_astype($bias, bt.get_default_dtype()), false);
            this.register("bias", $b);
        }
        this.has_bias = $bias != null;
    }
    def forward($x) {
        $y = qlinear_apply($x, this.qm);
        if (this.has_bias) { $y = bt.add($y, this.param("bias")); }
        return $y;
    }
}
def QuantizedLinear($qm, $bias) { return new _QuantizedLinear($qm, $bias); }

// Embedding lookup from a packed [vocab, d] table (rows dequantized on demand).
class _QuantizedEmbedding extends Module {
    def init($qm) { super(); this.qm = $qm; }
    def forward($ids) {
        return bt.tensor(nd_astype(qt_rows(this.qm, nd($ids, "i64")), bt.get_default_dtype()), false);
    }
}
def QuantizedEmbedding($qm) { return new _QuantizedEmbedding($qm); }

// Replace every Linear in the decoder blocks with a QuantizedLinear of `bits`
// (8 or 4), and quantize the embedding / tied output head too when $head.
// The float weights are dropped, which is the whole point: int8 is ~1/4 and
// int4 ~1/8 of f32. Returns the model.
def quantize_model($model, $bits, $head) {
    $n = $model.cfg["n_layers"];
    $i = 0;
    while ($i < $n) {
        $blk = $model.get("layers." + str($i));
        $att = $blk.get("attn");
        $mlp = $blk.get("mlp");
        $targets = [[$att, "q_proj"], [$att, "k_proj"], [$att, "v_proj"], [$att, "o_proj"],
                    [$mlp, "gate_proj"], [$mlp, "up_proj"], [$mlp, "down_proj"]];
        $j = 0;
        while ($j < len($targets)) {
            $lin = $targets[$j][0].get($targets[$j][1]);
            $b = null;
            if ($lin._params["bias"] != null) { $b = $lin.param("bias").data; }
            $targets[$j][0]._modules[$targets[$j][1]] = QuantizedLinear(qt_pack($lin.param("weight").data, $bits, false), $b);
            $j = $j + 1;
        }
        $i = $i + 1;
    }
    if ($head == true) {
        $e = $model.get("embed").param("weight").data;
        $qm = qt_pack($e, $bits, true);          // [V, d] is already output-major
        $model._modules["embed"] = QuantizedEmbedding($qm);
        if ($model.cfg["tie_embeddings"]) { $model.qhead = $qm; }
    }
    return $model;
}

// Total bytes of weights held by the model's quantized layers + float params.
def model_bytes($model) {
    $total = 0;
    $ps = $model.parameters();
    $i = 0;
    while ($i < len($ps)) { $total = $total + $ps[$i].size() * 4; $i = $i + 1; }
    return $total;
}
