// ════════════════════════════════════════════════════════════════════════
//  btext/tokenizer.b — byte-level BPE with the Qwen2 pre-tokenizer.
//
//  WP1.2 of BANTU-LLM / SPEC / 001.
//
//  Loads a published vocab.json + merges.txt (GPT-2 / Qwen2 format) and
//  encodes/decodes text. Byte-level BPE works on the 256 raw bytes of UTF-8,
//  so there is no <unk>, and decode(encode(x)) == x byte for byte.
//
//  Pre-tokenization is the Qwen2 pattern, written out by hand because Bantu
//  has no regex engine:
//
//    (?i:'s|'t|'re|'ve|'m|'ll|'d) | [^\r\n\p{L}\p{N}]?\p{L}+ | \p{N}
//    | ?[^\s\p{L}\p{N}]+[\r\n]* | \s*[\r\n]+ | \s+(?!\S) | \s+
//
//  KNOWN DEVIATION: \p{L}, \p{N} and \s are ASCII-exact. Every byte >= 0x80
//  is treated as a LETTER, so non-ASCII text is split as one run of letters.
//  HF would class a non-ASCII digit, punctuation mark or space (e.g. "…",
//  "，", U+00A0) differently, so ids can differ from HF on text containing
//  those. Round-tripping is unaffected (it is byte-exact regardless).
//
//  Speed: pure Bantu. Words are cached, so repeated words are a dict lookup.
// ════════════════════════════════════════════════════════════════════════

// Byte classes: 0 letter, 1 digit, 2 space (not CR/LF), 3 CR/LF, 4 other.
def _classes() {
    $c = [];
    $i = 0;
    while ($i < 256) {
        $k = 4;
        if (($i >= 65 && $i <= 90) || ($i >= 97 && $i <= 122) || $i >= 128) { $k = 0; }
        else if ($i >= 48 && $i <= 57) { $k = 1; }
        else if ($i == 10 || $i == 13) { $k = 3; }
        else if ($i == 32 || $i == 9 || $i == 11 || $i == 12) { $k = 2; }
        push($c, $k);
        $i = $i + 1;
    }
    return $c;
}
$_CLS = _classes();

def _utf8_pair($cp) {
    if ($cp < 128) { return nd_tobytes(nd([$cp], "i64"), "u8"); }
    return nd_tobytes(nd([192 + floor($cp / 64), 128 + ($cp % 64)], "i64"), "u8");
}

// GPT-2's reversible byte <-> printable-character table.
def _byte_tables() {
    $keep = {};
    $i = 33;
    while ($i <= 126) { $keep[str($i)] = true; $i = $i + 1; }
    $i = 161;
    while ($i <= 172) { $keep[str($i)] = true; $i = $i + 1; }
    $i = 174;
    while ($i <= 255) { $keep[str($i)] = true; $i = $i + 1; }
    $b2u = [];
    $u2b = {};
    $n = 0;
    $b = 0;
    while ($b < 256) {
        $cp = $b;
        if ($keep[str($b)] == null) { $cp = 256 + $n; $n = $n + 1; }
        $s = _utf8_pair($cp);
        push($b2u, $s);
        $u2b[$s] = $b;
        $b = $b + 1;
    }
    return {"b2u": $b2u, "u2b": $u2b};
}
$_BT = _byte_tables();

// Split text into pre-tokens: a list of byte lists.
def pretokenize($text) {
    $cls = _classes();
    $b = bytes($text);
    $n = len($b);
    $out = [];
    $i = 0;
    while ($i < $n) {
        $end = -1;
        $ci = $cls[$b[$i]];
        // 1. contractions
        // (inlined: passing the byte list to a function would copy it per byte)
        $cl = 0;
        if ($b[$i] == 39 && $i + 1 < $n) {
            $c1 = $b[$i + 1];
            if ($c1 >= 65 && $c1 <= 90) { $c1 = $c1 + 32; }
            if ($c1 == 115 || $c1 == 116 || $c1 == 109 || $c1 == 100) { $cl = 2; }
            else if ($i + 2 < $n) {
                $c2 = $b[$i + 2];
                if ($c2 >= 65 && $c2 <= 90) { $c2 = $c2 + 32; }
                if (($c1 == 114 && $c2 == 101) || ($c1 == 118 && $c2 == 101) || ($c1 == 108 && $c2 == 108)) { $cl = 3; }
            }
        }
        if ($cl > 0) { $end = $i + $cl; }
        // 2. optional non-letter, then letters
        if ($end < 0) {
            if ($ci == 0) {
                $j = $i + 1;
                while ($j < $n && $cls[$b[$j]] == 0) { $j = $j + 1; }
                $end = $j;
            } else if ($ci != 3 && $ci != 1 && $i + 1 < $n && $cls[$b[$i + 1]] == 0) {
                $j = $i + 2;
                while ($j < $n && $cls[$b[$j]] == 0) { $j = $j + 1; }
                $end = $j;
            }
        }
        // 3. a single digit
        if ($end < 0 && $ci == 1) { $end = $i + 1; }
        // 4. optional space, run of "other", trailing newlines
        if ($end < 0) {
            $s = $i;
            if ($b[$i] == 32 && $i + 1 < $n && $cls[$b[$i + 1]] == 4) { $s = $i + 1; }
            if ($cls[$b[$s]] == 4) {
                $j = $s + 1;
                while ($j < $n && $cls[$b[$j]] == 4) { $j = $j + 1; }
                while ($j < $n && $cls[$b[$j]] == 3) { $j = $j + 1; }
                $end = $j;
            }
        }
        // 5-7. whitespace
        if ($end < 0) {
            $j = $i;
            while ($j < $n && ($cls[$b[$j]] == 2 || $cls[$b[$j]] == 3)) { $j = $j + 1; }
            $lastnl = -1;
            $k = $i;
            while ($k < $j) { if ($cls[$b[$k]] == 3) { $lastnl = $k; } $k = $k + 1; }
            if ($lastnl >= 0) { $end = $lastnl + 1; }              // \s*[\r\n]+
            else if ($j >= $n) { $end = $j; }                       // \s+(?!\S) at end of text
            else if ($j - $i >= 2) { $end = $j - 1; }               // \s+(?!\S), one char back
            else { $end = $j; }                                     // \s+
        }
        $piece = [];
        $k = $i;
        while ($k < $end) { push($piece, $b[$k]); $k = $k + 1; }
        push($out, $piece);
        $i = $end;
    }
    return $out;
}

// ── the tokenizer ───────────────────────────────────────────────────────
class _Tokenizer {
    def init($vocab, $merges, $special) {
        this.vocab = $vocab;                 // token string -> id
        this.rank = {};
        $i = 0;
        while ($i < len($merges)) {
            if ($merges[$i] != "") { this.rank[$merges[$i]] = $i; }
            $i = $i + 1;
        }
        // NOTE: iterate with keys(), never $vocab.items(): a dict KEY shadows a dict METHOD of the
        // same name in Bantu, and Qwen's vocabulary really does contain tokens named "items",
        // "keys" and "values" (this crashed on the real model before it was caught).
        this.id2tok = {};
        $vk = keys($vocab);
        $vi = 0;
        while ($vi < len($vk)) { this.id2tok[str($vocab[$vk[$vi]])] = $vk[$vi]; $vi = $vi + 1; }
        this.special = {};                   // literal -> id
        this.special_list = [];
        this.id2special = {};
        if ($special != null) {
            $sk = keys($special);
            $si = 0;
            while ($si < len($sk)) {
                this.special[$sk[$si]] = $special[$sk[$si]];
                this.id2special[str($special[$sk[$si]])] = $sk[$si];
                push(this.special_list, $sk[$si]);
                $si = $si + 1;
            }
        }
        this.cache = {};
        $tb = _byte_tables();
        this.b2u = $tb["b2u"];
        this.u2b = $tb["u2b"];
    }

    def vocab_size() {
        return len(this.id2tok) + len(this.id2special);
    }

    // BPE over one pre-token (a list of bytes) -> list of ids.
    def _bpe($piece) {
        $key = str($piece);
        $hit = this.cache[$key];
        if ($hit != null) { return $hit; }
        $b2u = this.b2u;
        $syms = [];
        $i = 0;
        while ($i < len($piece)) { push($syms, $b2u[$piece[$i]]); $i = $i + 1; }
        while (len($syms) > 1) {
            $best = -1;
            $bestAt = -1;
            $k = 0;
            while ($k < len($syms) - 1) {
                $r = this.rank[$syms[$k] + " " + $syms[$k + 1]];
                if ($r != null && ($best < 0 || $r < $best)) { $best = $r; $bestAt = $k; }
                $k = $k + 1;
            }
            if ($bestAt < 0) { break; }
            $a = $syms[$bestAt];
            $c = $syms[$bestAt + 1];
            $merged = [];
            $k = 0;
            while ($k < len($syms)) {
                if ($k < len($syms) - 1 && $syms[$k] == $a && $syms[$k + 1] == $c) {
                    push($merged, $a + $c);
                    $k = $k + 2;
                } else {
                    push($merged, $syms[$k]);
                    $k = $k + 1;
                }
            }
            $syms = $merged;
        }
        $ids = [];
        $k = 0;
        while ($k < len($syms)) {
            $id = this.vocab[$syms[$k]];
            if ($id == null) {
                throw "btext.tokenizer: the symbol '" + $syms[$k] + "' is not in the vocabulary "
                    + "(a byte-level vocab must contain all 256 single-byte symbols)";
            }
            push($ids, $id);
            $k = $k + 1;
        }
        this.cache[$key] = $ids;
        return $ids;
    }

    // Encode plain text (no special-token recognition).
    def encode_ordinary($text) {
        $pieces = pretokenize($text);
        $ids = [];
        $i = 0;
        while ($i < len($pieces)) {
            $p = this._bpe($pieces[$i]);
            $k = 0;
            while ($k < len($p)) { push($ids, $p[$k]); $k = $k + 1; }
            $i = $i + 1;
        }
        return $ids;
    }

    // Encode text, recognising special tokens like <|im_start|> as single ids.
    def encode($text) {
        if (len(this.special_list) == 0) { return this.encode_ordinary($text); }
        $ids = [];
        $rest = $text;
        while (len($rest) > 0) {
            $at = -1;
            $which = "";
            $i = 0;
            while ($i < len(this.special_list)) {
                $p = indexOf($rest, this.special_list[$i]);
                if ($p >= 0 && ($at < 0 || $p < $at || ($p == $at && len(this.special_list[$i]) > len($which)))) {
                    $at = $p;
                    $which = this.special_list[$i];
                }
                $i = $i + 1;
            }
            if ($at < 0) {
                $tail = this.encode_ordinary($rest);
                $k = 0;
                while ($k < len($tail)) { push($ids, $tail[$k]); $k = $k + 1; }
                break;
            }
            if ($at > 0) {
                $head = this.encode_ordinary(substr($rest, 0, $at));
                $k = 0;
                while ($k < len($head)) { push($ids, $head[$k]); $k = $k + 1; }
            }
            push($ids, this.special[$which]);
            $rest = substr($rest, $at + len($which), len($rest));
        }
        return $ids;
    }

    // ids -> string. Unknown ids raise.
    def decode($ids) {
        $u2b = this.u2b;
        $out = [];
        $i = 0;
        while ($i < len($ids)) {
            $sp = this.id2special[str($ids[$i])];
            if ($sp != null) {
                $sb = bytes($sp);
                $k = 0;
                while ($k < len($sb)) { push($out, $sb[$k]); $k = $k + 1; }
            } else {
                $t = this.id2tok[str($ids[$i])];
                if ($t == null) { throw "btext.tokenizer.decode: unknown token id " + str($ids[$i]); }
                $tb = bytes($t);
                $k = 0;
                while ($k < len($tb)) {
                    if ($tb[$k] < 128) {
                        push($out, $u2b[chr($tb[$k])]);
                        $k = $k + 1;
                    } else {
                        $pair = nd_tobytes(nd([$tb[$k], $tb[$k + 1]], "i64"), "u8");
                        $bb = $u2b[$pair];
                        if ($bb == null) { throw "btext.tokenizer.decode: token '" + $t + "' is not a byte-level symbol"; }
                        push($out, $bb);
                        $k = $k + 2;
                    }
                }
            }
            $i = $i + 1;
        }
        if (len($out) == 0) { return ""; }
        return nd_tobytes(nd($out, "i64"), "u8");
    }

    // Like decode(), but ids that are not in the vocabulary are skipped instead of raising.
    // A model's output layer can have more rows than the tokenizer has tokens (Qwen's does:
    // 151,936 vs 151,665), so a chat program should not crash if one is ever produced.
    def decode_lenient($ids) {
        $keep = [];
        $i = 0;
        while ($i < len($ids)) {
            if (this.id2special[str($ids[$i])] != null || this.id2tok[str($ids[$i])] != null) { push($keep, $ids[$i]); }
            $i = $i + 1;
        }
        return this.decode($keep);
    }

    // Qwen2.5 chat template. messages: [{"role": .., "content": ..}, ...].
    // With no leading system message the Qwen2.5 default is inserted.
    def chat_text($messages, $add_generation_prompt) {
        $s = "";
        $start = 0;
        if (len($messages) > 0 && $messages[0]["role"] == "system") {
            $s = "<|im_start|>system\n" + $messages[0]["content"] + "<|im_end|>\n";
            $start = 1;
        } else {
            $s = "<|im_start|>system\nYou are Qwen, created by Alibaba Cloud. You are a helpful assistant.<|im_end|>\n";
        }
        $i = $start;
        while ($i < len($messages)) {
            $s = $s + "<|im_start|>" + $messages[$i]["role"] + "\n" + $messages[$i]["content"] + "<|im_end|>\n";
            $i = $i + 1;
        }
        if ($add_generation_prompt != false) { $s = $s + "<|im_start|>assistant\n"; }
        return $s;
    }
    def apply_chat_template($messages, $add_generation_prompt) {
        return this.encode(this.chat_text($messages, $add_generation_prompt));
    }
}

// vocab_json / merges_txt are the TEXT of the two files. special: dict
// literal -> id (for Qwen2.5: <|endoftext|> 151643, <|im_start|> 151644,
// <|im_end|> 151645); pass null for none.
def Tokenizer($vocab_json, $merges_txt, $special) {
    $vocab = json.parse($vocab_json);
    $lines = split($merges_txt, "\n");
    $merges = [];
    $i = 0;
    while ($i < len($lines)) {
        $ln = $lines[$i];
        if (len($ln) > 0 && substr($ln, 0, 1) != "#") {
            if (substr($ln, len($ln) - 1, len($ln)) == "\r") { $ln = substr($ln, 0, len($ln) - 1); }
            push($merges, $ln);
        }
        $i = $i + 1;
    }
    return new _Tokenizer($vocab, $merges, $special);
}

def load_tokenizer($vocab_path, $merges_path, $special) {
    return Tokenizer(readfile($vocab_path), readfile($merges_path), $special);
}

// Qwen2.5's special tokens, for a vocab with 151643 ordinary entries.
def qwen_special() {
    return {"<|endoftext|>": 151643, "<|im_start|>": 151644, "<|im_end|>": 151645};
}
