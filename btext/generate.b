// ════════════════════════════════════════════════════════════════════════
//  btext/generate.b — sampling and the chat generation loop (WP1.6).
//
//  Prefill the prompt once (logits for the last row only), then decode one
//  token at a time against the KV cache. temperature 0 is greedy argmax.
//  Sampling is seeded through nd_seed, so a seed reproduces a run exactly.
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "llm.b" as llm;

// logits: ndarray [V]. opts: temperature, top_k (0 = off), top_p (1 = off).
def sample_token($logits, $opts) {
    $temp = $opts["temperature"];
    if ($temp == null) { $temp = 0.0; }
    if ($temp <= 0.0) { return nd_get(nd_reshape(nd_argmax($logits, null), [1]), [0]); }
    $top_k = $opts["top_k"];
    if ($top_k == null) { $top_k = 0; }
    $top_p = $opts["top_p"];
    if ($top_p == null) { $top_p = 1.0; }
    $l = nd_astype($logits, "f64");
    $mx = nd_get(nd_reshape(nd_max($l, null, null), [1]), [0]);
    $e = nd_exp(nd_multiply(nd_subtract($l, $mx, null), 1.0 / $temp, null), null);
    $order = nd_argsort(nd_multiply($e, -1.0, null), null);        // descending
    $n = nd_size($order);
    if ($top_k > 0 && $top_k < $n) { $n = $top_k; }
    $idx = nd_to_list(nd_slice($order, [[0, $n, 1]]));
    $w = nd_to_list(nd_take($e, nd_slice($order, [[0, $n, 1]]), 0));
    $total = 0.0;
    $i = 0;
    while ($i < $n) { $total = $total + $w[$i]; $i = $i + 1; }
    // nucleus: keep the smallest prefix whose mass reaches top_p
    $keep = $n;
    if ($top_p < 1.0) {
        $acc = 0.0;
        $i = 0;
        while ($i < $n) {
            $acc = $acc + $w[$i];
            if ($acc / $total >= $top_p) { $keep = $i + 1; break; }
            $i = $i + 1;
        }
    }
    $mass = 0.0;
    $i = 0;
    while ($i < $keep) { $mass = $mass + $w[$i]; $i = $i + 1; }
    $u = nd_get(nd_random_uniform([1], 0.0, 1.0), [0]) * $mass;
    $acc = 0.0;
    $i = 0;
    while ($i < $keep) {
        $acc = $acc + $w[$i];
        if ($u <= $acc) { return $idx[$i]; }
        $i = $i + 1;
    }
    return $idx[$keep - 1];
}

// Generate from token ids. Returns {"ids": generated ids, "stop": reason}.
// opts: max_tokens (64), temperature, top_k, top_p, seed, stop_ids (list),
//       on_token (function(id, all_ids_so_far), called after each new token).
def generate_ids($model, $prompt_ids, $opts) {
    $max = $opts["max_tokens"];
    if ($max == null) { $max = 64; }
    $stops = $opts["stop_ids"];
    if ($stops == null) { $stops = []; }
    if ($opts["seed"] != null) { nd_seed($opts["seed"]); }
    $out = [];
    $reason = "length";
    bt.no_grad(def() {
        $cache = $model.new_cache();
        $r = $model.forward($prompt_ids, $cache, 0, true);
        $cache = $r["cache"];
        $pos = len($prompt_ids);
        while (len($out) < $max) {
            $lg = nd_reshape($r["logits"].data, [nd_size($r["logits"].data)]);
            $next = sample_token($lg, $opts);
            $hit = false;
            $k = 0;
            while ($k < len($stops)) { if ($stops[$k] == $next) { $hit = true; } $k = $k + 1; }
            if ($hit) { $reason = "stop"; break; }
            push($out, $next);
            if ($opts["on_token"] != null) { $opts["on_token"]($next, $out); }
            $r = $model.forward([$next], $cache, $pos, true);
            $cache = $r["cache"];
            $pos = $pos + 1;
        }
        return null;
    });
    return {"ids": $out, "stop": $reason};
}

// Chat: messages -> reply text. Stops at <|im_end|> / <|endoftext|> when the
// tokenizer has them.
def chat($model, $tok, $messages, $opts) {
    $o = $opts;
    if ($o == null) { $o = {}; }
    if ($o["stop_ids"] == null) {
        $s = [];
        if ($tok.special["<|im_end|>"] != null) { push($s, $tok.special["<|im_end|>"]); }
        if ($tok.special["<|endoftext|>"] != null) { push($s, $tok.special["<|endoftext|>"]); }
        $o["stop_ids"] = $s;
    }
    $ids = $tok.apply_chat_template($messages, true);
    $g = generate_ids($model, $ids, $o);
    return $tok.decode($g["ids"]);
}
