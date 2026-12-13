#!/usr/bin/env python3
"""
gen_btext_tokenizer_fixtures.py -- differential fixtures for btext/tokenizer.b.

Trains a small byte-level BPE with Hugging Face `tokenizers` (the real
implementation) using the Qwen2 pre-tokenizer pattern, writes vocab.json and
merges.txt in the published format, and records the ids HF produces for a set of
strings: hand-picked edge cases plus a seeded fuzz set. tests/btext_tokenizer_test.b
must reproduce them exactly.

    pip install tokenizers
    python3 tools/gen_btext_tokenizer_fixtures.py
"""
import json, os, random
from tokenizers import Tokenizer, Regex, models, pre_tokenizers, decoders, trainers

OUT = os.path.join(os.path.dirname(__file__), "..", "tests", "fixtures", "btext")
os.makedirs(OUT, exist_ok=True)

QWEN2 = r"(?i:'s|'t|'re|'ve|'m|'ll|'d)|[^\r\n\p{L}\p{N}]?\p{L}+|\p{N}| ?[^\s\p{L}\p{N}]+[\r\n]*|\s*[\r\n]+|\s+(?!\S)|\s+"

tok = Tokenizer(models.BPE())
tok.pre_tokenizer = pre_tokenizers.Sequence([
    pre_tokenizers.Split(Regex(QWEN2), behavior="isolated", invert=False),
    pre_tokenizers.ByteLevel(add_prefix_space=False, use_regex=False),
])
tok.decoder = decoders.ByteLevel()

corpus = [
    "The quick brown fox jumps over the lazy dog. It's a fine day, isn't it? We'll see; they've gone.",
    "def add(a, b):\n    return a + b\n\nprint(add(2, 3))  # prints 5\n",
    "Habari yako? Mimi ni mzima. Karibu sana Dar es Salaam, jiji kubwa la Tanzania.",
    "In 2024 there were 1,234,567 visitors; 3.14159 is pi. Call 555-0100 now!!!",
    "Paraphrase: the cat sat on the mat. Answer the question and follow the instructions carefully.",
    "    indented line\n\twith tab\r\nand CRLF\n\n\nthree newlines   trailing   ",
    "naive café résumé 世界 你好 über straße",
    "<html><body class=\"x\">hello &amp; goodbye</body></html> {\"key\": [1, 2, 3]}",
] * 30
tr = trainers.BpeTrainer(vocab_size=700, min_frequency=2, show_progress=False,
                         initial_alphabet=pre_tokenizers.ByteLevel.alphabet(),
                         special_tokens=["<|endoftext|>", "<|im_start|>", "<|im_end|>"])
tok.train_from_iterator(corpus, tr)
tok.model.save(OUT, "tok")           # tok-vocab.json, tok-merges.txt
os.replace(f"{OUT}/tok-vocab.json", f"{OUT}/tok.vocab.json")
os.replace(f"{OUT}/tok-merges.txt", f"{OUT}/tok.merges.txt")

vocab = json.load(open(f"{OUT}/tok.vocab.json"))
special = {t: vocab[t] for t in ["<|endoftext|>", "<|im_start|>", "<|im_end|>"]}

def ids(s):
    return tok.encode(s, add_special_tokens=False).ids

cases = [
    "", "a", "hello", "Hello, world!", "  leading and trailing  ", "it's they're we've I'm you'll he'd SHE'S",
    "x=1234567", "a\nb\r\nc\n\n\nd", "   \n  \n", "tabs\t\tand  spaces", "end with newline\n", "......!!!???",
    " (parenthesised) [bracketed] {braced} <angled>", "'quoted' \"double\" `tick`", "snake_case camelCase kebab-case",
    "naive café résumé", "你好世界", "über straße", "Habari za asubuhi, mzee wangu.",
    "1 22 333 4444", "price: $19.99 (20% off)", "\n\nParagraph one.\n\nParagraph two.\n",
    "def f(x):\n    return x*2\n", "http://example.com/path?q=1&r=2#frag", "ALL CAPS and MiXeD cAsE",
]
rng = random.Random(1234)
alpha = list("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789    \n\n\t'.,;:!?-_()[]{}<>/\\\"#$%&*+=@") + ["\r\n", "'s", "'re", "'LL"]
for _ in range(300):
    cases.append("".join(rng.choice(alpha) for _ in range(rng.randint(1, 40))))

data = {"cases": [{"text": c, "ids": ids(c)} for c in cases],
        "special": special,
        "roundtrip": [  # byte-exact round trip only (the pre-tokenizer deviation does not affect it)
            "emoji 😀 and flags 🇹🇿", "mixed 世界!? café… “quotes” — dash", "\u00a0nbsp\u2003em space", "\x00\x01 control \x7f",
            "".join(chr(i) for i in range(32, 127)), "a" * 500,
        ]}
SYS = "<|im_start|>system\nYou are Qwen, created by Alibaba Cloud. You are a helpful assistant.<|im_end|>\n"
chat = [
    ([{"role": "user", "content": "paraphrase: the cat sat on the mat"}],
     SYS + "<|im_start|>user\nparaphrase: the cat sat on the mat<|im_end|>\n<|im_start|>assistant\n"),
    ([{"role": "system", "content": "Be brief."}, {"role": "user", "content": "Hi"},
      {"role": "assistant", "content": "Hello!"}, {"role": "user", "content": "Bye"}],
     "<|im_start|>system\nBe brief.<|im_end|>\n<|im_start|>user\nHi<|im_end|>\n<|im_start|>assistant\nHello!<|im_end|>\n<|im_start|>user\nBye<|im_end|>\n<|im_start|>assistant\n"),
]
def with_specials(text):
    out, rest = [], text
    toks = list(special)
    while rest:
        pos = [(rest.find(t), t) for t in toks if rest.find(t) >= 0]
        if not pos:
            out += ids(rest); break
        p, t = min(pos)
        if p: out += ids(rest[:p])
        out.append(special[t]); rest = rest[p + len(t):]
    return out
data["chat"] = [{"messages": m, "text": t, "ids": with_specials(t)} for m, t in chat]
data["special_text"] = [{"text": t, "ids": with_specials(t)} for t in
                        ["<|im_start|>user\nhi<|im_end|>", "no specials here", "<|endoftext|>", "a<|im_end|>b<|im_end|>"]]
json.dump(data, open(f"{OUT}/tok.cases.json", "w"))
print("vocab", len(vocab), "cases", len(cases))
