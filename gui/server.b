// ════════════════════════════════════════════════════════════════════════
//  SplannesAI — the local server behind the desktop window.
//
//    bantu run gui/server.b          (the SplannesAI.exe launcher does this for you)
//
//  Serves the web UI in gui/web and a small JSON API. Everything is local:
//    * it listens on 127.0.0.1 only (BANTU_BIND_HOST, set by the launcher),
//    * every /api call needs a random session token that only the launcher and the window know.
//
//  Generation is one token per request ("step"), so the UI streams smoothly, can stop at any
//  moment, and the server never blocks for the length of a whole reply. The model's KV cache is
//  kept between requests: a follow-up message only processes the NEW part of the conversation.
//
//  Settings (environment): SPLANNES_PORT (17878), BTEXT_THREADS (0 = every core),
//                          BTEXT_MEMORY_MB (cap on the RAM the mode choice may count on)
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "../btext/llm.b" as llm;
include "../btext/gguf.b" as gg;
include "../btext/ooc.b" as ooc;
include "../btext/generate.b" as gen;

$VERSION = "1.0.0";

def _envd($name, $default) {
    $v = env($name);
    if ($v == null || $v == "") { return $default; }
    return $v;
}
def _hex($bytes) {
    $d = "0123456789abcdef";
    $out = "";
    $i = 0;
    while ($i < len($bytes)) {
        $b = $bytes[$i];
        $out = $out + substr($d, floor($b / 16), 1) + substr($d, $b % 16, 1);
        $i = $i + 1;
    }
    return $out;
}
def _utf8_safe($s) {
    $b = bytes($s);
    $n = len($b);
    $i = $n - 1;
    $back = 0;
    while ($i >= 0 && $back < 3 && $b[$i] >= 128 && $b[$i] < 192) { $i = $i - 1; $back = $back + 1; }
    if ($i < 0) { return $n; }
    $lead = $b[$i];
    $need = 1;
    if ($lead >= 192 && $lead < 224) { $need = 2; }
    else if ($lead >= 224 && $lead < 240) { $need = 3; }
    else if ($lead >= 240) { $need = 4; }
    if ($n - $i < $need) { return $i; }
    return $n;
}

// Replace anything that is not valid UTF-8 with U+FFFD, so the JSON we send is always well formed
// (a model can emit arbitrary byte sequences; the window must never choke on them).
def _utf8_clean($s) {
    $b = bytes($s);
    $n = len($b);
    $i = 0;
    $bad = false;
    $out = [];
    while ($i < $n) {
        $c = $b[$i];
        if ($c < 128) { push($out, $c); $i = $i + 1; }
        else {
            $need = 0;
            if ($c >= 194 && $c <= 223) { $need = 1; }
            else if ($c >= 224 && $c <= 239) { $need = 2; }
            else if ($c >= 240 && $c <= 244) { $need = 3; }
            $ok = $need > 0 && $i + $need < $n + 0 + 1 && $i + $need <= $n - 1 + 0;
            if ($ok) {
                $k = 1;
                while ($k <= $need) { if ($b[$i + $k] < 128 || $b[$i + $k] > 191) { $ok = false; } $k = $k + 1; }
                if ($ok && $c == 224 && $b[$i + 1] < 160) { $ok = false; }
                if ($ok && $c == 237 && $b[$i + 1] > 159) { $ok = false; }
                if ($ok && $c == 240 && $b[$i + 1] < 144) { $ok = false; }
                if ($ok && $c == 244 && $b[$i + 1] > 143) { $ok = false; }
            }
            if ($ok) {
                $k = 0;
                while ($k <= $need) { push($out, $b[$i + $k]); $k = $k + 1; }
                $i = $i + $need + 1;
            } else {
                push($out, 239); push($out, 191); push($out, 189);
                $bad = true;
                $i = $i + 1;
            }
        }
    }
    if (!$bad) { return $s; }
    return nd_tobytes(nd($out, "i64"), "u8");
}

bt.set_default_dtype("f32");
nd_set_threads(num(_envd("BTEXT_THREADS", "0")));
qt_mkdir("data");
$TOKEN = _hex(randbytes(16));
writefile("data/token.txt", $TOKEN);
$PORT = num(_envd("SPLANNES_PORT", "17878"));

// ── state ───────────────────────────────────────────────────────────────
$ST = {"model": null, "tok": null, "stops": [], "info": null, "cache": null, "cached": [],
       "sess": null, "sid": 0, "last_ping": clock(), "closing": false, "closing_at": 0};

def load_settings() {
    if (!exists("data/settings.json")) { return {"recent": []}; }
    try { return json.parse(readfile("data/settings.json")); } catch ($e) { return {"recent": []}; }
}
def save_settings($s) { try { writefile("data/settings.json", json.stringify($s)); } catch ($e) { } }

def remember($info) {
    $s = load_settings();
    $keep = [{"path": $info["path"], "name": $info["name"], "size": $info["size_bytes"], "mode": $info["mode"], "params_b": $info["params_b"], "types": $info["types"], "ts": clock()}];
    $old = $s["recent"];
    $i = 0;
    while ($i < len($old) && len($keep) < 8) {
        if ($old[$i]["path"] != $info["path"]) { push($keep, $old[$i]); }
        $i = $i + 1;
    }
    $s["recent"] = $keep;
    save_settings($s);
}

def authed($req) {
    $t = $req.headers["x-splannes-token"];
    if ($t == null) { $t = $req.query["t"]; }
    return $t == $TOKEN;
}
// every API route goes through here: token check, error capture, one JSON answer
def route($method, $path, $fn) {
    $h = def($req, $res) {
        $ST["last_ping"] = clock();              // any request is activity, including long loads
        if (!authed($req)) { $res.status(401).json({"error": "unauthorized"}); return null; }
        try { $fn($req, $res); }
        catch ($e) { $res.status(500).json({"ok": false, "error": str($e)}); }
    };
    if ($method == "GET") { sua.server.get($path, $h); } else { sua.server.post($path, $h); }
}

def clean_path($s) { return gg.clean_path($s); }

// What a file is, without loading it.
def inspect_model($path) {
    if ($path == "" || !exists($path)) { return {"ok": false, "error": "File not found: " + $path}; }
    $g = gg.gguf_open($path);
    $sum = gg.gguf_summary($g);
    $bad = gg.gguf_check($g);
    $name = $g["kv"]["general.name"];
    if ($name == null) { $name = $path; }
    $si = qt_sysinfo();
    return {"ok": true, "path": $path, "name": $name, "arch": $sum["arch"], "layers": $sum["layers"],
            "params_b": round($sum["params"] / 10000000.0) / 100, "size_bytes": $sum["file_bytes"],
            "types": $sum["types"], "shards": $g["shards"], "problem": $bad,
            "avail_mb": nd_get($si, [1]), "total_mb": nd_get($si, [0])};
}

def choose_mode($file_bytes, $req_mode) {
    if ($req_mode == "mapped" || $req_mode == "stream" || $req_mode == "resident") { return $req_mode; }
    $si = qt_sysinfo();
    $room = nd_get($si, [1]) * 1048576 * 0.85;
    if (nd_get($si, [1]) == 0) { $room = 3072 * 1048576; }
    $cap = _envd("BTEXT_MEMORY_MB", "");
    if ($cap != "" && num($cap) * 1048576 < $room) { $room = num($cap) * 1048576; }
    if ($file_bytes <= $room) { return "mapped"; }
    return "stream";
}

def reset_cache() {
    if ($ST["model"] != null) { $ST["cache"] = $ST["model"].new_cache(); } else { $ST["cache"] = null; }
    $ST["cached"] = [];
    $ST["sess"] = null;
}

def slice_to($list, $n) {
    $out = [];
    $i = 0;
    while ($i < $n && $i < len($list)) { push($out, $list[$i]); $i = $i + 1; }
    return $out;
}
def slice_from($list, $from) {
    $out = [];
    $i = $from;
    while ($i < len($list)) { push($out, $list[$i]); $i = $i + 1; }
    return $out;
}

// ── routes ──────────────────────────────────────────────────────────────
route("GET", "/api/ping", def($req, $res) {
    $ST["last_ping"] = clock();
    $ST["closing"] = false;
    $res.json({"ok": true, "loaded": $ST["model"] != null});
});
// the launcher asks this to know when the window has gone away
route("GET", "/api/idle", def($req, $res) {
    $res.json({"idle_ms": clock() - $ST["last_ping"], "closing": $ST["closing"], "busy": $ST["sess"] != null});
});
route("POST", "/api/closing", def($req, $res) {
    $ST["closing"] = true;
    $res.json({"ok": true});
});
route("POST", "/api/bye", def($req, $res) {
    $res.json({"ok": true});
    exit(0);
});

// CPU threads for the matrix math (1..8). Lets the window compare speeds without a restart.
route("POST", "/api/threads", def($req, $res) {
    $n = _num($req.body["n"], 0);
    if ($n < 0) { $n = 0; }
    if ($n > 16) { $n = 16; }
    nd_set_threads($n);
    $res.json({"ok": true, "threads": nd_get_threads()});
});

route("GET", "/api/state", def($req, $res) {
    $s = load_settings();
    $si = qt_sysinfo();
    $found = [];
    $dirs = ["models", "../models"];
    $d = 0;
    while ($d < len($dirs)) {
        $files = qt_list_files($dirs[$d], ".gguf", 2);
        $i = 0;
        while ($i < len($files)) { push($found, $files[$i]); $i = $i + 1; }
        $d = $d + 1;
    }
    $res.json({"version": $VERSION, "model": $ST["info"], "recent": $s["recent"], "found": $found,
               "avail_mb": nd_get($si, [1]), "total_mb": nd_get($si, [0]), "threads": nd_get_threads(),
               "can_browse": env("OS") == "Windows_NT"});
});

route("POST", "/api/browse", def($req, $res) {
    $p = qt_pick_file("Choose a model (.gguf)", "GGUF models (*.gguf)", "*.gguf");
    $res.json({"path": $p});
});

route("POST", "/api/inspect", def($req, $res) {
    $path = clean_path(str($req.body["path"]));
    try { $res.json(inspect_model($path)); }
    catch ($e) { $res.json({"ok": false, "error": "Could not read that file: " + str($e)}); }
});

route("POST", "/api/load", def($req, $res) {
    $path = clean_path(str($req.body["path"]));
    $t0 = clock();
    $info = null;
    try { $info = inspect_model($path); }
    catch ($e) { $res.json({"ok": false, "error": "Could not read that file: " + str($e)}); return null; }
    if (!$info["ok"]) { $res.json($info); return null; }
    if ($info["problem"] != null) { $res.json({"ok": false, "error": $info["problem"]}); return null; }
    $mode = choose_mode($info["size_bytes"], str($req.body["mode"]));
    // let go of the previous model first so two never sit in memory together
    $ST["model"] = null; $ST["tok"] = null; $ST["cache"] = null; $ST["cached"] = []; $ST["sess"] = null; $ST["info"] = null;
    $loaded = null;
    try {
        if ($mode == "stream") { $loaded = ooc.load_gguf_stream($path, {}); }
        else if ($mode == "mapped") { $loaded = ooc.load_gguf_mapped($path, {}); }
        else { $loaded = gg.load_gguf($path, "quantized"); }
        $tok = gg.gguf_tokenizer($loaded["gguf"]);
        $stops = [];
        if ($tok.special["<|im_end|>"] != null) { push($stops, $tok.special["<|im_end|>"]); }
        if ($tok.special["<|endoftext|>"] != null) { push($stops, $tok.special["<|endoftext|>"]); }
        $info["mode"] = $mode;
        $info["chatml"] = $tok.special["<|im_start|>"] != null;
        $info["load_s"] = round((clock() - $t0) / 100.0) / 10;
        $ST["model"] = $loaded["model"];
        $ST["tok"] = $tok;
        $ST["stops"] = $stops;
        $ST["info"] = $info;
        reset_cache();
        remember($info);
        $res.json({"ok": true, "info": $info});
    } catch ($e) {
        $res.json({"ok": false, "error": "Could not load the model: " + str($e)});
    }
});

route("POST", "/api/unload", def($req, $res) {
    $ST["model"] = null; $ST["tok"] = null; $ST["cache"] = null; $ST["cached"] = []; $ST["sess"] = null; $ST["info"] = null;
    $res.json({"ok": true});
});

// ── generation: one token per request ────────────────────────────────────
def _num($v, $default) {
    if ($v == null) { return $default; }
    return num(str($v));
}

def sess_decode($sess, $final) {
    $text = $ST["tok"].decode_lenient($sess["gen"]);
    $safe = len($text);
    if (!$final) { $safe = _utf8_safe($text); }
    $delta = "";
    if ($safe > $sess["printed"]) { $delta = substr($text, $sess["printed"], $safe - $sess["printed"]); $sess["printed"] = $safe; }
    return _utf8_clean($delta);
}

// the live view: the top candidates for the next word, with their probabilities
// one token may hold part of a multi-byte character; make it valid UTF-8 before it is written as JSON
def _tok_text($id) { return _utf8_clean($ST["tok"].decode_lenient([$id])); }
def _topk($lg, $k) {
    $mx = nd_get(nd_reshape(nd_max($lg, null, null), [1]), [0]);
    $e = nd_exp(nd_subtract(nd_astype($lg, "f64"), $mx, null), null);
    $z = nd_get(nd_reshape(nd_sum($e, null, null), [1]), [0]);
    $order = nd_argsort(nd_multiply($e, -1.0, null), null);
    $out = [];
    $i = 0;
    while ($i < $k && $i < nd_size($order)) {
        $id = nd_get($order, [$i]);
        push($out, {"id": $id, "text": _tok_text($id), "p": nd_get($e, [$id]) / $z});
        $i = $i + 1;
    }
    return $out;
}
// run the model with layer tracing on; returns the output and the layer records of this run
def traced_forward($ids, $cache, $pos) {
    $m = $ST["model"];
    $m.tracing = true;
    $m.trace = [];
    $o = $m.forward($ids, $cache, $pos, true);
    $lay = $m.trace;
    $m.trace = [];
    return {"o": $o, "lay": $lay};
}

// advance one token: sample from the pending logits, emit it, feed it
def sess_step($sess) {
    $out = {"delta": "", "done": false, "reason": ""};
    if ($sess["done"]) { $out["done"] = true; $out["reason"] = $sess["reason"]; return $out; }
    $lg = nd_reshape($sess["logits"], [nd_size($sess["logits"])]);
    $next = gen.sample_token($lg, $sess["opts"]);
    $hit = false;
    $k = 0;
    while ($k < len($ST["stops"])) { if ($ST["stops"][$k] == $next) { $hit = true; } $k = $k + 1; }
    if ($hit) {
        $sess["done"] = true; $sess["reason"] = "stop";
        $out["delta"] = sess_decode($sess, true);
        $out["done"] = true; $out["reason"] = "stop";
        return $out;
    }
    push($sess["gen"], $next);
    push($sess["events"], {"kind": "token", "id": $next, "text": _tok_text($next), "cands": _topk($lg, 5), "layers": $sess["lay"]});
    if ($sess["t_first"] == 0) { $sess["t_first"] = clock(); }
    if (len($sess["gen"]) >= $sess["max"]) {
        $sess["done"] = true; $sess["reason"] = "length";
        $out["delta"] = sess_decode($sess, true);
        $out["done"] = true; $out["reason"] = "length";
        return $out;
    }
    // feed the token so the next step has fresh logits; the cache now holds it
    $tr = traced_forward([$next], $ST["cache"], $sess["pos"]);
    $o = $tr["o"];
    $sess["lay"] = $tr["lay"];
    $ST["cache"] = $o["cache"];
    push($ST["cached"], $next);
    $sess["pos"] = $sess["pos"] + 1;
    $sess["logits"] = $o["logits"].data;
    $out["delta"] = sess_decode($sess, false);
    return $out;
}

def sess_stats($sess) {
    $now = clock();
    $gen_s = ($now - $sess["t_first"]) / 1000.0;
    $rate = 0;
    if (len($sess["gen"]) > 1 && $gen_s > 0) { $rate = (len($sess["gen"]) - 1) / $gen_s; }
    return {"prompt_tokens": $sess["prompt_tokens"], "reused_tokens": $sess["reused"],
            "first_s": round(($sess["t_first"] - $sess["t0"]) / 100.0) / 10, "tokens": len($sess["gen"]),
            "tok_per_s": round($rate * 10) / 10, "reason": $sess["reason"]};
}

route("POST", "/api/chat/start", def($req, $res) {
    if ($ST["model"] == null) { $res.status(409).json({"ok": false, "error": "No model is loaded."}); return null; }
    $b = $req.body;
    $sysm = "";
    if ($b["system"] != null) { $sysm = trim(str($b["system"])); }
    $rest = [];
    $src = $b["messages"];
    $i = 0;
    while ($i < len($src)) {
        $r = str($src[$i]["role"]);
        if ($r == "user" || $r == "assistant") { push($rest, {"role": $r, "content": str($src[$i]["content"])}); }
        $i = $i + 1;
    }
    if (len($rest) == 0) { $res.status(400).json({"ok": false, "error": "No messages."}); return null; }
    // keep the prompt inside a 4096-token window by dropping the oldest exchange (never the newest)
    $room = 4096 - _num($b["max_tokens"], 512);
    $ids = null;
    $msgs = null;
    $fits = false;
    while (!$fits) {
        $msgs = [];
        if ($sysm != "") { push($msgs, {"role": "system", "content": $sysm}); }
        $j = 0;
        while ($j < len($rest)) { push($msgs, $rest[$j]); $j = $j + 1; }
        $ids = $ST["tok"].apply_chat_template($msgs, true);
        if (len($ids) <= $room || len($rest) <= 1) { $fits = true; }
        else { $rest = slice_from($rest, 2); if (len($rest) == 0) { $fits = true; } }
    }
    // reuse the cache for the part of the prompt we have already processed
    if ($ST["cache"] == null) { reset_cache(); }
    $cached = $ST["cached"];
    $lcp = 0;
    $lim = len($cached);
    if (len($ids) - 1 < $lim) { $lim = len($ids) - 1; }
    while ($lcp < $lim && $cached[$lcp] == $ids[$lcp]) { $lcp = $lcp + 1; }
    if ($lcp < len($cached)) { llm.cache_truncate($ST["cache"], $lcp); $ST["cached"] = slice_to($cached, $lcp); }
    $new = [];
    $j = $lcp;
    while ($j < len($ids)) { push($new, $ids[$j]); $j = $j + 1; }
    $opts = {"temperature": _num($b["temperature"], 0.0), "top_p": _num($b["top_p"], 1.0), "top_k": 0};
    if ($opts["temperature"] > 0) { nd_seed(clock()); }
    $ST["sid"] = $ST["sid"] + 1;
    $sess = {"id": $ST["sid"], "gen": [], "events": [], "lay": [], "printed": 0, "max": _num($b["max_tokens"], 512), "opts": $opts, "done": false,
             "reason": "", "pos": len($ids), "logits": null, "t0": clock(), "t_first": 0,
             "prompt_tokens": len($ids), "reused": $lcp};
    $ST["sess"] = $sess;
    try {
        $tr = traced_forward($new, $ST["cache"], $lcp);
        $o = $tr["o"];
        $sess["lay"] = $tr["lay"];
        $ptoks = [];
        $pi = 0;
        while ($pi < len($ids)) { push($ptoks, {"id": $ids[$pi], "text": _tok_text($ids[$pi])}); $pi = $pi + 1; }
        push($sess["events"], {"kind": "prompt", "tokens": $ptoks, "reused": $lcp, "layers": $tr["lay"]});
        $ST["cache"] = $o["cache"];
        $k = 0;
        while ($k < len($new)) { push($ST["cached"], $new[$k]); $k = $k + 1; }
        $sess["logits"] = $o["logits"].data;
    } catch ($e) {
        reset_cache();
        $res.status(500).json({"ok": false, "error": "The model failed while reading the prompt: " + str($e)});
        return null;
    }
    $step = sess_step($sess);
    $ans = {"ok": true, "sid": $sess["id"], "delta": $step["delta"], "done": $step["done"], "reason": $step["reason"], "stats": sess_stats($sess), "events": $sess["events"]};
    $sess["events"] = [];
    if ($step["done"]) { $ST["sess"] = null; }
    $res.json($ans);
});

route("POST", "/api/chat/next", def($req, $res) {
    $sess = $ST["sess"];
    if ($sess == null || $sess["id"] != _num($req.body["sid"], -1)) { $res.json({"ok": true, "delta": "", "done": true, "reason": "gone", "stats": null}); return null; }
    $n = _num($req.body["n"], 1);
    if ($n < 1) { $n = 1; }
    if ($n > 8) { $n = 8; }
    $delta = "";
    $done = false;
    $reason = "";
    $k = 0;
    try {
        while ($k < $n && !$done) {
            $st = sess_step($sess);
            $delta = $delta + $st["delta"];
            $done = $st["done"];
            $reason = $st["reason"];
            $k = $k + 1;
        }
    } catch ($e) {
        reset_cache();
        $res.status(500).json({"ok": false, "error": "The model failed while generating: " + str($e)});
        return null;
    }
    $ans = {"ok": true, "delta": $delta, "done": $done, "reason": $reason, "stats": sess_stats($sess), "events": $sess["events"]};
    $sess["events"] = [];
    if ($done) { $ST["sess"] = null; }
    $res.json($ans);
});

route("POST", "/api/chat/stop", def($req, $res) {
    $ST["sess"] = null;
    $res.json({"ok": true});
});
route("POST", "/api/reset", def($req, $res) {
    reset_cache();
    $res.json({"ok": true});
});

sua.server.static("gui/web");

print("SplannesAI server " + $VERSION + " on 127.0.0.1:" + str($PORT));
sua.server.listen($PORT);
