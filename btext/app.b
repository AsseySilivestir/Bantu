// ════════════════════════════════════════════════════════════════════════
//  btext/app.b — interactive chat with a local Qwen2 GGUF model.
//
//    bantu run btext/app.b
//
//  Settings come from environment variables (the Windows launcher sets them):
//    BTEXT_MODEL       path to a .gguf file       (default models/qwen2.5-0.5b-instruct-q4_0.gguf)
//    BTEXT_MODE        resident (default) | stream — "stream" keeps the weights in
//                      the file and reads them block by block: tiny RAM, disk speed
//    BTEXT_DRAFT       optional second .gguf: a small draft model; the main model
//                      then verifies its guesses (speculative decoding, same output)
//    BTEXT_MAX_TOKENS  per reply (default 256)
//    BTEXT_PROMPT      ask one question, print the answer, exit (no chat loop)
//    BTEXT_THREADS     CPU threads for the matrix math (default 0 = use every core)
//    BTEXT_DIRECT      1: bypass the OS page cache with O_DIRECT in stream mode (Linux)
//  In the chat:  /reset  forget the conversation   /help   /exit
// ════════════════════════════════════════════════════════════════════════

include "../btorch/btorch.b" as bt;
include "llm.b" as llm;
include "gguf.b" as gg;
include "ooc.b" as ooc;
include "generate.b" as gen;
include "speculative.b" as spec;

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

qt_console_utf8();
bt.set_default_dtype("f32");
// numba runs single-threaded until asked; results are bit-identical at any thread count.
nd_set_threads(num(_envd("BTEXT_THREADS", "0")));
$path = _envd("BTEXT_MODEL", "models/qwen2.5-0.5b-instruct-q4_0.gguf");
$mode = _envd("BTEXT_MODE", "resident");
$max_tokens = num(_envd("BTEXT_MAX_TOKENS", "256"));
$direct = _envd("BTEXT_DIRECT", "0") == "1";

if (!exists($path)) {
    qt_out("Model file not found: " + $path + "\n");
    qt_out("Download it (about 400 MB) with:\n  curl -L --fail -o \"" + $path + "\" \"https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/qwen2.5-0.5b-instruct-q4_0.gguf\"\n");
} else {
    $thr = " threads";
    if (nd_get_threads() == 1) { $thr = " thread"; }
    qt_out("Loading " + $path + " (" + $mode + ", " + str(nd_get_threads()) + $thr + ") ...\n");
    $t0 = clock();
    $loaded = null;
    if ($mode == "stream") { $loaded = ooc.load_gguf_stream($path, {"direct": $direct}); }
    else { $loaded = gg.load_gguf($path, "quantized"); }
    $model = $loaded["model"];
    $tok = gg.gguf_tokenizer($loaded["gguf"]);
    $draft = null;
    if (_envd("BTEXT_DRAFT", "") != "") { $draft = gg.load_gguf(_envd("BTEXT_DRAFT", ""), "quantized")["model"]; }
    qt_out("Ready in " + str(round((clock() - $t0) / 1000.0 * 10) / 10) + " s.");
    if ($draft != null) { qt_out("  Speculative decoding on."); }
    qt_out("\n");

    $stops = [];
    if ($tok.special["<|im_end|>"] != null) { push($stops, $tok.special["<|im_end|>"]); }
    if ($tok.special["<|endoftext|>"] != null) { push($stops, $tok.special["<|endoftext|>"]); }
    $state = {"printed": 0};

    def ask($messages) {
        $ids = $tok.apply_chat_template($messages, true);
        $state["printed"] = 0;
        $show = def($id, $all) {
            $text = $tok.decode($all);
            $safe = _utf8_safe($text);
            if ($safe > $state["printed"]) {
                qt_out(substr($text, $state["printed"], $safe - $state["printed"]));
                $state["printed"] = $safe;
            }
        };
        $t1 = clock();
        $res = null;
        if ($draft != null) { $res = spec.speculative_generate($model, $draft, $ids, {"max_tokens": $max_tokens, "draft_k": 4, "stop_ids": $stops, "on_token": $show}); }
        else { $res = gen.generate_ids($model, $ids, {"max_tokens": $max_tokens, "temperature": 0.0, "stop_ids": $stops, "on_token": $show}); }
        $secs = (clock() - $t1) / 1000.0;
        $text = $tok.decode($res["ids"]);
        if (len($text) > $state["printed"]) { qt_out(substr($text, $state["printed"], len($text) - $state["printed"])); }
        qt_out("\n");
        if ($secs > 0 && len($res["ids"]) > 0) {
            qt_out("  [" + str(len($res["ids"])) + " tokens, " + str(round(len($res["ids"]) / $secs * 10) / 10) + " tok/s]\n");
        }
        return $text;
    }

    $one = _envd("BTEXT_PROMPT", "");
    if ($one != "") {
        ask([{"role": "user", "content": $one}]);
    } else {
        qt_out("Chat with the model. Type /exit to quit, /reset to start over.\n");
        $messages = [];
        $running = true;
        while ($running) {
            qt_out("\nYou> ");
            $line = qt_stdin_line();
            if ($line == null) { $running = false; }
            else if ($line == "/exit" || $line == "/quit") { $running = false; }
            else if ($line == "/reset") { $messages = []; qt_out("(conversation cleared)\n"); }
            else if ($line == "/help") { qt_out("/reset  forget the conversation\n/exit   quit\n"); }
            else if (len(trim($line)) > 0) {
                push($messages, {"role": "user", "content": $line});
                // keep the prompt inside a 2048-token window by dropping the oldest exchange
                while (len($tok.apply_chat_template($messages, true)) > 2048 - $max_tokens && len($messages) > 1) {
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

def slice_from($list, $from) {
    $out = [];
    $i = $from;
    while ($i < len($list)) { push($out, $list[$i]); $i = $i + 1; }
    return $out;
}
