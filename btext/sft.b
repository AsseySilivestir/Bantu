// ════════════════════════════════════════════════════════════════════════
//  btext/sft.b — supervised fine-tuning on instruction pairs (WP2.5).
//
//  Loss is computed on the RESPONSE tokens only (the prompt is masked), the
//  way chat SFT is normally done. Supports gradient accumulation, AdamW with a
//  warmup+cosine schedule, and gradient-norm clipping. CPU only, f64/f32.
//  Not provided: mixed precision, gradient checkpointing, streaming datasets.
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btorch/nn.b" as nn;
include "../btorch/optim.b" as optim;
include "lora.b" as lora;

// examples: [{"prompt": text, "response": text}]. Returns [{"ids", "start"}]
// where loss applies to positions start..len-1.
def sft_encode($tok, $examples, $max_len) {
    $out = [];
    $i = 0;
    while ($i < len($examples)) {
        $p = $tok.apply_chat_template([{"role": "user", "content": $examples[$i]["prompt"]}], true);
        $r = $tok.encode($examples[$i]["response"] + "<|im_end|>\n");
        $ids = [];
        $k = 0;
        while ($k < len($p)) { push($ids, $p[$k]); $k = $k + 1; }
        $k = 0;
        while ($k < len($r)) { push($ids, $r[$k]); $k = $k + 1; }
        if (len($ids) > $max_len) {
            $cut = [];
            $k = 0;
            while ($k < $max_len) { push($cut, $ids[$k]); $k = $k + 1; }
            $ids = $cut;
        }
        if (len($p) < len($ids)) { push($out, {"ids": $ids, "start": len($p)}); }
        $i = $i + 1;
    }
    return $out;
}

// Mean cross-entropy over the response positions of one example.
def sft_loss($model, $ex) {
    $ids = $ex["ids"];
    $T = len($ids);
    $inp = [];
    $k = 0;
    while ($k < $T - 1) { push($inp, $ids[$k]); $k = $k + 1; }
    $logits = $model.forward($inp, null, 0, false)["logits"];
    $rows = [];
    $tgt = [];
    $k = $ex["start"] - 1;
    while ($k < $T - 1) { push($rows, $k); push($tgt, $ids[$k + 1]); $k = $k + 1; }
    return nn.cross_entropy(bt.index_select($logits, 0, $rows), $tgt, "mean");
}

// cfg: epochs, lr, warmup, accum (examples per optimizer step), clip,
//      weight_decay, min_lr. Trains the LoRA parameters. Returns per-step losses.
def sft_train($model, $encoded, $cfg) {
    $epochs = $cfg["epochs"]; if ($epochs == null) { $epochs = 1; }
    $lr = $cfg["lr"]; if ($lr == null) { $lr = 0.001; }
    $accum = $cfg["accum"]; if ($accum == null) { $accum = 1; }
    $clip = $cfg["clip"]; if ($clip == null) { $clip = 1.0; }
    $wd = $cfg["weight_decay"]; if ($wd == null) { $wd = 0.0; }
    $minlr = $cfg["min_lr"]; if ($minlr == null) { $minlr = 0.0; }
    $params = lora.lora_parameters($model);
    if (len($params) == 0) { throw "btext.sft_train: the model has no LoRA parameters (call lora_wrap first)"; }
    $per_epoch = floor(len($encoded) / $accum);
    if ($per_epoch < 1) { $per_epoch = 1; }
    $total = $epochs * $per_epoch;
    $warm = $cfg["warmup"]; if ($warm == null) { $warm = 0; }
    $sched = lora.CosineWithWarmup($total, $warm, $lr, $minlr);
    $opt = optim.AdamW($params, $lr, $wd, null, null);
    $losses = [];
    $step = 0;
    $e = 0;
    while ($e < $epochs) {
        $i = 0;
        while ($i + $accum <= len($encoded) || ($i == 0 && len($encoded) > 0)) {
            $opt.zero_grad();
            $acc = 0.0;
            $n = 0;
            while ($n < $accum && $i < len($encoded)) {
                $loss = sft_loss($model, $encoded[$i]);
                bt.mul($loss, 1.0 / $accum).backward(null);
                $acc = $acc + $loss.item();
                $n = $n + 1;
                $i = $i + 1;
            }
            nn.clip_grad_norm($params, $clip);
            $opt.set_lr($sched.lr_at($step));
            $opt.step();
            push($losses, $acc / $n);
            $step = $step + 1;
            if ($i >= len($encoded)) { break; }
        }
        $e = $e + 1;
    }
    return $losses;
}
