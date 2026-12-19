// ════════════════════════════════════════════════════════════════════════
//  btext/lora.b — LoRA adapters (WP2.3) and the warmup+cosine schedule.
//
//  LoRALinear computes  base(x) + (alpha/rank) * (x @ A) @ B  with the base
//  weight frozen. A is initialised small and random, B at zero, so training
//  starts exactly at the base model. The base layer is held as a plain
//  attribute, NOT a registered child, so parameters() returns only A and B.
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btorch/nn.b" as nn;
include "llm.b" as llm;
include "safetensors.b" as st;

class _LoRALinear extends Module {
    def init($base, $rank, $alpha) {
        super();
        this.base = $base;
        this.rank = $rank;
        this.alpha = $alpha;
        this.scale = 0.0;
        $in = $base.in_features;
        $out = $base.out_features;
        if ($rank > 0) {
            this.scale = $alpha / $rank;
            $dt = bt.get_default_dtype();
            this.register("lora_A", bt.tensor(nd_astype(nn.kaiming_uniform([$in, $rank], $in), $dt), true));
            this.register("lora_B", bt.tensor(nd_astype(nd_full([$rank, $out], 0.0, null), $dt), true));
        }
    }
    def forward($x) {
        $b = this.base.forward($x);
        if (this.rank == 0) { return $b; }
        $d = bt.matmul(bt.matmul($x, this.param("lora_A")), this.param("lora_B"));
        return bt.add($b, bt.mul($d, llm._like($d, this.scale)));
    }
    // Fold the update into the base weight; returns the plain Linear.
    def merge() {
        if (this.base.has_bias != null) {   // only QuantizedLinear has this attribute
            throw "btext.LoRALinear.merge: the base layer is quantized and cannot absorb an adapter; "
                + "keep the adapter separate, or merge into a dequantized model and re-quantize";
        }
        if (this.rank > 0) {
            $w = this.base.param("weight");
            $upd = nd_multiply(nd_matmul(this.param("lora_A").data, this.param("lora_B").data, null), this.scale, null);
            $w.data = nd_astype(nd_add($w.data, $upd, null), nd_dtype($w.data));
        }
        return this.base;
    }
}
def LoRALinear($base, $rank, $alpha) { return new _LoRALinear($base, $rank, $alpha); }

def _is_lora($m) { return $m.rank != null && $m.base != null; }

// Freeze the whole model, then wrap the attention projections (and the MLP's
// when $include_mlp) with LoRA. Only the new A/B matrices require grad.
def lora_wrap($model, $rank, $alpha, $include_mlp) {
    llm.freeze($model);
    $n = $model.cfg["n_layers"];
    $i = 0;
    while ($i < $n) {
        $blk = $model.get("layers." + str($i));
        $att = $blk.get("attn");
        $names = ["q_proj", "k_proj", "v_proj", "o_proj"];
        $j = 0;
        while ($j < 4) {
            $att._modules[$names[$j]] = LoRALinear($att.get($names[$j]), $rank, $alpha);
            $j = $j + 1;
        }
        if ($include_mlp == true) {
            $mlp = $blk.get("mlp");
            $mn = ["gate_proj", "up_proj", "down_proj"];
            $j = 0;
            while ($j < 3) {
                $mlp._modules[$mn[$j]] = LoRALinear($mlp.get($mn[$j]), $rank, $alpha);
                $j = $j + 1;
            }
        }
        $i = $i + 1;
    }
    return $model;
}

// Parameters that are LoRA matrices: [name, tensor] pairs.
def lora_named_parameters($model) {
    $np = $model.named_parameters();
    $out = [];
    $i = 0;
    while ($i < len($np)) {
        if (contains($np[$i][0], "lora_")) { push($out, $np[$i]); }
        $i = $i + 1;
    }
    return $out;
}
def lora_parameters($model) {
    $np = lora_named_parameters($model);
    $out = [];
    $i = 0;
    while ($i < len($np)) { push($out, $np[$i][1]); $i = $i + 1; }
    return $out;
}

// Fold every adapter into its base weight and put the plain Linears back.
def lora_merge($model) {
    $n = $model.cfg["n_layers"];
    $i = 0;
    while ($i < $n) {
        $blk = $model.get("layers." + str($i));
        $subs = [$blk.get("attn"), $blk.get("mlp")];
        $s = 0;
        while ($s < 2) {
            $mod = $subs[$s];
            $keys = [];
            for $k, $v in $mod._modules.items() { push($keys, $k); }
            $j = 0;
            while ($j < len($keys)) {
                $c = $mod._modules[$keys[$j]];
                if (_is_lora($c)) { $mod._modules[$keys[$j]] = $c.merge(); }
                $j = $j + 1;
            }
            $s = $s + 1;
        }
        $i = $i + 1;
    }
    return $model;
}

// Adapters as a safetensors file holding only A and B (F32).
def save_lora($model, $path) {
    $np = lora_named_parameters($model);
    $d = {};
    $i = 0;
    while ($i < len($np)) { $d[$np[$i][0]] = $np[$i][1].data; $i = $i + 1; }
    return st.save_safetensors($path, $d, {"format": "btext-lora"});
}
def load_lora($model, $path) {
    $d = st.load_safetensors($path, "f64");
    $np = lora_named_parameters($model);
    if (len($np) != len(keys($d))) {
        throw "btext.load_lora: the adapter has " + str(len(keys($d))) + " tensors but the model has "
            + str(len($np)) + " LoRA parameters (wrong rank, target set or architecture?)";
    }
    $i = 0;
    while ($i < len($np)) {
        $src = $d[$np[$i][0]];
        if ($src == null) { throw "btext.load_lora: the adapter has no tensor '" + $np[$i][0] + "'"; }
        if (str(nd_shape($src)) != str($np[$i][1].shape())) {
            throw "btext.load_lora: '" + $np[$i][0] + "' has shape " + str(nd_shape($src)) + ", the model wants " + str($np[$i][1].shape());
        }
        $np[$i][1].data = nd_astype($src, nd_dtype($np[$i][1].data));
        $i = $i + 1;
    }
    return $model;
}

// Linear warmup 0 -> peak over warmup_steps, then cosine decay to min_lr.
class _CosineWithWarmup {
    def init($total, $warmup, $peak, $min_lr) {
        this.total = $total; this.warmup = $warmup; this.peak = $peak; this.min_lr = $min_lr;
    }
    def lr_at($step) {
        if (this.warmup > 0 && $step < this.warmup) { return this.peak * ($step + 1) / this.warmup; }
        $span = this.total - this.warmup;
        if ($span <= 0) { return this.peak; }
        $p = ($step - this.warmup) / $span;
        if ($p > 1.0) { $p = 1.0; }
        $c = nd_get(nd_cos(nd_full([1], 3.141592653589793 * $p, null), null), [0]);
        return this.min_lr + (this.peak - this.min_lr) * 0.5 * (1.0 + $c);
    }
}
def CosineWithWarmup($total, $warmup, $peak, $min_lr) {
    return new _CosineWithWarmup($total, $warmup, $peak, $min_lr);
}
