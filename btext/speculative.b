// ════════════════════════════════════════════════════════════════════════
//  btext/speculative.b — draft-and-verify decoding (greedy).
//
//  A small DRAFT model proposes k tokens one at a time (cheap); the large
//  TARGET model then checks all k in ONE forward pass. For a streamed target
//  that pass reads the weights from disk once for k+1 positions instead of
//  once per token. The target's own argmax is used to accept: draft token d_i
//  is kept while it equals what the target would have produced, and the first
//  disagreement is replaced by the target's choice. So the output is EXACTLY
//  what the target alone would produce greedily — only faster when the draft
//  guesses well. (tests/btext_ooc_test.b checks that equality.)
//
//  Only greedy (temperature 0) is implemented. Rejection sampling for
//  temperature > 0 is not.
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "llm.b" as llm;

def _argmax_row($logits_nd, $row) {
    return nd_get(nd_reshape(nd_argmax(nd_slice($logits_nd, [[$row, $row + 1, 1]]), 1), [1]), [0]);
}

// Returns {"ids": generated ids, "stop": "stop"|"length", "rounds", "target_passes",
//          "drafted", "accepted"}.
// opts: max_tokens (64), draft_k (4), stop_ids, on_token(id, all_ids).
def speculative_generate($target, $draft, $prompt_ids, $opts) {
    $max = $opts["max_tokens"]; if ($max == null) { $max = 64; }
    $k = $opts["draft_k"]; if ($k == null) { $k = 4; }
    $stops = $opts["stop_ids"]; if ($stops == null) { $stops = []; }
    $C = [];
    $i = 0;
    while ($i < len($prompt_ids)) { push($C, $prompt_ids[$i]); $i = $i + 1; }
    $n0 = len($C);
    $st = {"reason": "length", "rounds": 0, "passes": 0, "drafted": 0, "accepted": 0, "out": []};
    bt.no_grad(def() {
        $tc = $target.new_cache();
        $dc = $draft.new_cache();
        $tl = 0;     // positions held by the target cache
        $dl = 0;     // positions held by the draft cache
        while (len($C) - $n0 < $max) {
            // 1. the draft proposes up to k tokens
            $room = $max - (len($C) - $n0);
            $kk = $k;
            if ($kk > $room) { $kk = $room; }
            $d = [];
            $feed = [];
            $j = $dl;
            while ($j < len($C)) { push($feed, $C[$j]); $j = $j + 1; }
            $o = $draft.forward($feed, $dc, $dl, true);
            $dc = $o["cache"]; $dl = len($C);
            $t = 0;
            while ($t < $kk) {
                $tok = _argmax_row($o["logits"].data, 0);
                push($d, $tok);
                if ($t < $kk - 1) { $o = $draft.forward([$tok], $dc, $dl, true); $dc = $o["cache"]; $dl = $dl + 1; }
                $t = $t + 1;
            }
            // 2. the target verifies [uncached committed tokens] + drafts in one pass
            $tfeed = [];
            $j = $tl;
            while ($j < len($C)) { push($tfeed, $C[$j]); $j = $j + 1; }
            $nc = len($tfeed);
            $j = 0;
            while ($j < $kk) { push($tfeed, $d[$j]); $j = $j + 1; }
            $o = $target.forward($tfeed, $tc, $tl, false);
            $tc = $o["cache"];
            $st["passes"] = $st["passes"] + 1;
            $lg = $o["logits"].data;          // row r predicts the token after tfeed[r]
            // row (nc-1+i) is the target's choice after C + d[0..i-1]
            $a = 0;
            while ($a < $kk && _argmax_row($lg, $nc - 1 + $a) == $d[$a]) { $a = $a + 1; }
            $bonus = _argmax_row($lg, $nc - 1 + $a);
            $new = [];
            $j = 0;
            while ($j < $a) { push($new, $d[$j]); $j = $j + 1; }
            push($new, $bonus);
            $st["rounds"] = $st["rounds"] + 1;
            $st["drafted"] = $st["drafted"] + $kk;
            $st["accepted"] = $st["accepted"] + $a;
            // 3. commit, honouring stop ids and the token budget
            $stopped = false;
            $j = 0;
            while ($j < len($new) && len($C) - $n0 < $max) {
                $hit = false;
                $q = 0;
                while ($q < len($stops)) { if ($stops[$q] == $new[$j]) { $hit = true; } $q = $q + 1; }
                if ($hit) { $stopped = true; break; }
                push($C, $new[$j]);
                if ($opts["on_token"] != null) { $out = []; $z = $n0; while ($z < len($C)) { push($out, $C[$z]); $z = $z + 1; } $opts["on_token"]($new[$j], $out); }
                $j = $j + 1;
            }
            if ($stopped) { $st["reason"] = "stop"; break; }
            // 4. roll both caches back to what is committed (the newest token stays pending)
            $keep = len(C) - 1;
            $tl = $tl + $nc + $kk;                          // what the target cache now holds
            if ($tl > $keep) { llm.cache_truncate($tc, $keep); $tl = $keep; }
            if ($dl > $keep) { llm.cache_truncate($dc, $keep); $dl = $keep; }
        }
        return null;
    });
    $ids = [];
    $z = $n0;
    while ($z < len($C)) { push($ids, $C[$z]); $z = $z + 1; }
    return {"ids": $ids, "stop": $st["reason"], "rounds": $st["rounds"], "target_passes": $st["passes"],
            "drafted": $st["drafted"], "accepted": $st["accepted"]};
}
