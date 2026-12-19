// ════════════════════════════════════════════════════════════════════════
//  btext/app.b — interactive chat with a local GGUF model of your choice.
//
//    bantu run btext/app.b
//
//  On start it asks for the path of a .gguf file (drag the file into the window, or
//  paste its path). It remembers the last model and offers it next time.
//  Supported: the Qwen2 family (Qwen2, Qwen2.5, Qwen2.5-Coder, ...), any size.
//  A model too big for memory is read from disk block by block ("streaming").
//
//  In the chat:  /load <path>  switch model     /model  show the loaded model
//                /mode auto|resident|stream     /reset  forget the conversation
//                /help   /exit
//
//  Settings (environment variables, all optional):
//    BTEXT_MODEL        a .gguf path; skips the question
//    BTEXT_MODE         auto (default) | resident | stream
//    BTEXT_MEMORY_MB    how much RAM the model may use before "auto" streams (default 3072)
//    BTEXT_THREADS      CPU threads for the matrix math (default 0 = every core)
//    BTEXT_DRAFT        a small .gguf used as a draft model for speculative decoding
//    BTEXT_MAX_TOKENS   per reply (default 256)
//    BTEXT_PROMPT       ask one question, print the answer, exit
//    BTEXT_DIRECT       1: bypass the OS page cache with O_DIRECT in stream mode (Linux)
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "llm.b" as llm;
include "gguf.b" as gg;
include "ooc.b" as ooc;
include "generate.b" as gen;
include "speculative.b" as spec;

$DEFAULT_MODEL = "models/qwen2.5-0.5b-instruct-q4_0.gguf";
$LAST_FILE = "lastmodel.txt";
$S = {"model": null, "tok": null, "stops": [], "path": "", "mode": "", "draft": null, "streamed": false};

def _envd($name, $default) {
    $v = env($name);
    if ($v == null || $v == "") { return $default; }
    return $v;
}

// Length of the longest prefix of $s that does not end inside a UTF-8 character.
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

def slice_from($list, $from) {
    $out = [];
    $i = $from;
    while ($i < len($list)) { push($out, $list[$i]); $i = $i + 1; }
    return $out;
}

def remember_model($path) {
    try { writefile($LAST_FILE, $path); } catch ($e) { }
}
def last_model() {
    if (!exists($LAST_FILE)) { return ""; }
    $p = gg.clean_path(readfile($LAST_FILE));
    if ($p != "" && exists($p)) { return $p; }
    return "";
}

// Load $path into $S. $mode_req: auto | resident | stream. Returns true on success;
// on failure it says why and leaves the previously loaded model (if any) in place.
def load_model($path, $mode_req) {
    if (!exists($path)) {
        qt_out("  File not found: " + $path + "\n");
        return false;
    }
    try {
        $g = gg.gguf_open($path);
        $bad = gg.gguf_check($g);
        if ($bad != null) { qt_out("  " + $bad + "\n"); return false; }
        $sum = gg.gguf_summary($g);
        $nm = $sum["name"];
        if ($nm == null) { $nm = $path; }
        qt_out("  Model:   " + $nm + "\n");
        qt_out("  Size:    " + str(round($sum["params"] / 10000000.0) / 100) + " billion parameters, " + str($sum["layers"]) + " layers, "
               + gg.fmt_bytes($sum["file_bytes"]) + " on disk\n");
        qt_out("  Weights: " + $sum["types"] + "\n");
        if ($g["shards"] > 1) { qt_out("  Files:   split into " + str($g["shards"]) + " parts (all found)\n"); }
        $budget = num(_envd("BTEXT_MEMORY_MB", "3072")) * 1048576;
        $mode = $mode_req;
        if ($mode == "auto" || $mode == "" || $mode == null) {
            $mode = "resident";
            if ($sum["resident_bytes"] > $budget) { $mode = "stream"; }
            qt_out("  Memory:  loading it fully needs about " + gg.fmt_bytes($sum["resident_bytes"]) + " (limit " + gg.fmt_bytes($budget) + ") -> using '" + $mode + "' mode\n");
        } else {
            qt_out("  Memory:  loading it fully needs about " + gg.fmt_bytes($sum["resident_bytes"]) + "; mode '" + $mode + "' (your choice)\n");
        }
        if ($mode == "stream" && $sum["file_bytes"] > 1500000000) {
            qt_out("  Note:    streaming reads the whole " + gg.fmt_bytes($sum["file_bytes"]) + " for every word, so replies are slow\n"
                   + "           (a fast SSD and more CPU cores help; the first reply takes longest).\n");
        }
        if ($mode == "resident" && $sum["resident_bytes"] > $budget * 2) {
            qt_out("  Warning: this may not fit in memory. If it fails, use /mode stream.\n");
        }
        qt_out("  Loading ...\n");
        $t0 = clock();
        $loaded = null;
        if ($mode == "stream") { $loaded = ooc.load_gguf_stream($path, {"direct": _envd("BTEXT_DIRECT", "0") == "1"}); }
        else { $loaded = gg.load_gguf($path, "quantized"); }
        $tok = gg.gguf_tokenizer($loaded["gguf"]);
        $stops = [];
        if ($tok.special["<|im_end|>"] != null) { push($stops, $tok.special["<|im_end|>"]); }
        if ($tok.special["<|endoftext|>"] != null) { push($stops, $tok.special["<|endoftext|>"]); }
        if ($tok.special["<|im_start|>"] == null) {
            qt_out("  Warning: this model does not use the ChatML format (<|im_start|>); replies may be poor.\n");
        }
        $S["model"] = $loaded["model"];
        $S["tok"] = $tok;
        $S["stops"] = $stops;
        $S["path"] = $path;
        $S["mode"] = $mode;
        qt_out("  Ready in " + str(round((clock() - $t0) / 100.0) / 10) + " s.\n");
        remember_model($path);
        return true;
    } catch ($e) {
        qt_out("  Could not load that file: " + str($e) + "\n");
        return false;
    }
}

def ask($messages) {
    $tok = $S["tok"];
    $model = $S["model"];
    $ids = $tok.apply_chat_template($messages, true);
    $max_tokens = num(_envd("BTEXT_MAX_TOKENS", "256"));
    $printed = {"n": 0};
    $show = def($id, $all) {
        $text = $tok.decode_lenient($all);
        $safe = _utf8_safe($text);
        if ($safe > $printed["n"]) {
            qt_out(substr($text, $printed["n"], $safe - $printed["n"]));
            $printed["n"] = $safe;
        }
    };
    $t1 = clock();
    $res = null;
    if ($S["draft"] != null) { $res = spec.speculative_generate($model, $S["draft"], $ids, {"max_tokens": $max_tokens, "draft_k": 4, "stop_ids": $S["stops"], "on_token": $show}); }
    else { $res = gen.generate_ids($model, $ids, {"max_tokens": $max_tokens, "temperature": 0.0, "stop_ids": $S["stops"], "on_token": $show}); }
    $secs = (clock() - $t1) / 1000.0;
    $text = $tok.decode_lenient($res["ids"]);
    if (len($text) > $printed["n"]) { qt_out(substr($text, $printed["n"], len($text) - $printed["n"])); }
    qt_out("\n");
    if ($secs > 0 && len($res["ids"]) > 0) {
        qt_out("  [" + str(len($res["ids"])) + " tokens, " + str(round(len($res["ids"]) / $secs * 10) / 10) + " tok/s]\n");
    }
    return $text;
}

// Keep asking for a model path until one loads (or the user gives up). Returns true/false.
def choose_model($initial) {
    $suggest = last_model();
    if ($suggest == "" && exists($DEFAULT_MODEL)) { $suggest = $DEFAULT_MODEL; }
    $path = $initial;
    $tries = 0;
    while ($tries < 20) {
        if ($path == "") {
            qt_out("\nWhich model? Type or paste the path to a .gguf file (you can drag the file into this window).\n");
            if ($suggest != "") { qt_out("Press Enter to use: " + $suggest + "\n"); }
            qt_out("Model path> ");
            $line = qt_stdin_line();
            if ($line == null) { return false; }
            $path = gg.clean_path($line);
            if ($path == "/exit" || $path == "/quit") { return false; }
            if ($path == "" && $suggest != "") { $path = $suggest; }
            if ($path == "") {
                qt_out("  No default model found. To download the small Qwen2.5-0.5B (about 400 MB):\n"
                       + "    curl -L --fail -o \"" + $DEFAULT_MODEL + "\" \"https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/qwen2.5-0.5b-instruct-q4_0.gguf\"\n");
            }
        }
        if ($path != "") {
            if (load_model($path, _envd("BTEXT_MODE", "auto"))) { return true; }
            $path = "";
            $suggest = "";
            if (_envd("BTEXT_PROMPT", "") != "" || _envd("BTEXT_MODEL", "") != "") { return false; }
        }
        $tries = $tries + 1;
    }
    return false;
}

// ── main ────────────────────────────────────────────────────────────────
qt_console_utf8();
bt.set_default_dtype("f32");
// numba runs single-threaded until asked; results are bit-identical at any thread count.
nd_set_threads(num(_envd("BTEXT_THREADS", "0")));
$thr = " threads";
if (nd_get_threads() == 1) { $thr = " thread"; }
qt_out("Qwen-family chat on Bantu  (" + str(nd_get_threads()) + $thr + ")\n");

$first = gg.clean_path(_envd("BTEXT_MODEL", ""));
if (choose_model($first)) {
    if (_envd("BTEXT_DRAFT", "") != "") {
        try { $S["draft"] = gg.load_gguf(gg.clean_path(_envd("BTEXT_DRAFT", "")), "quantized")["model"]; qt_out("  Speculative decoding on.\n"); }
        catch ($e) { qt_out("  Could not load the draft model: " + str($e) + "\n"); }
    }
    $one = _envd("BTEXT_PROMPT", "");
    if ($one != "") {
        ask([{"role": "user", "content": $one}]);
    } else {
        qt_out("\nChat with the model. Type /help for commands, /exit to quit.\n");
        $messages = [];
        $running = true;
        while ($running) {
            qt_out("\nYou> ");
            $line = qt_stdin_line();
            if ($line == null) { $running = false; }
            else if ($line == "/exit" || $line == "/quit") { $running = false; }
            else if ($line == "/reset") { $messages = []; qt_out("(conversation cleared)\n"); }
            else if ($line == "/help") {
                qt_out("/load <path>              switch to another .gguf model\n/model                    show the loaded model\n"
                       + "/mode auto|resident|stream  how the weights are held (reloads the model)\n/reset                    forget the conversation\n/exit                     quit\n");
            }
            else if ($line == "/model") { qt_out("  " + $S["path"] + "   (" + $S["mode"] + " mode)\n"); }
            else if (len($line) >= 5 && substr($line, 0, 5) == "/mode") {
                $m = trim(substr($line, 5, len($line)));
                if ($m != "auto" && $m != "resident" && $m != "stream") { qt_out("  usage: /mode auto|resident|stream\n"); }
                else { if (load_model($S["path"], $m)) { $messages = []; } }
            }
            else if (len($line) >= 5 && substr($line, 0, 5) == "/load") {
                $p = gg.clean_path(substr($line, 5, len($line)));
                if ($p == "") { qt_out("  usage: /load <path to a .gguf file>\n"); }
                else { if (load_model($p, _envd("BTEXT_MODE", "auto"))) { $messages = []; } }
            }
            else if (substr($line, 0, 1) == "/") { qt_out("  unknown command; /help lists them\n"); }
            else if (len(trim($line)) > 0) {
                push($messages, {"role": "user", "content": $line});
                // keep the prompt inside a 2048-token window by dropping the oldest exchange
                $mx = num(_envd("BTEXT_MAX_TOKENS", "256"));
                while (len($S["tok"].apply_chat_template($messages, true)) > 2048 - $mx && len($messages) > 1) {
                    $messages = slice_from($messages, 2);
                }
                qt_out("Qwen> ");
                try {
                    $reply = ask($messages);
                    push($messages, {"role": "assistant", "content": $reply});
                } catch ($e) {
                    qt_out("\n[error] " + str($e) + "\n");
                    $messages = [];
                }
            }
        }
        qt_out("Bye.\n");
    }
}
