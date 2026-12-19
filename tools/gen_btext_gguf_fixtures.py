#!/usr/bin/env python3
"""
gen_btext_gguf_fixtures.py -- GGUF fixtures for tests/btext_gguf_test.b.

Uses the reference `gguf` package (pip install gguf) both to WRITE the files and
to DECODE them, so the expected values come from an implementation Bantu did not
write:

  * gq.<type>.gguf: a tiny Qwen2-shaped model (d=64, 2 layers, 4 heads, 2 KV heads,
    ff=96, vocab 64) with llama.cpp tensor names and qwen2.* metadata, in F32, F16,
    Q8_0 and Q4_0. gq.<type>.expected.json holds the logits a NumPy Qwen2 forward
    gives on the weights AFTER the reference dequantizer has run on them.
  * kq.gguf: raw random Q4_K and Q6_K blocks (the formats of a "Q4_K_M" file),
    with kq.expected.json from gguf.quants.dequantize. The block bytes are random,
    so every scale/min/sign combination is exercised, not just plausible weights.

    python3 tools/gen_btext_gguf_fixtures.py
"""
import json, os, sys
import numpy as np
import gguf
from gguf import GGMLQuantizationType as QT
from gguf.quants import quantize, dequantize

sys.path.insert(0, os.path.dirname(__file__))
OUT = os.path.join(os.path.dirname(__file__), "..", "tests", "fixtures", "btext")

D, NL, NH, NKV, FF, V = 64, 2, 4, 2, 96, 64
HD = D // NH
CFG = dict(hidden_size=D, num_hidden_layers=NL, num_attention_heads=NH, num_key_value_heads=NKV,
           intermediate_size=FF, rope_theta=1000000.0, rms_norm_eps=1e-6, vocab_size=V)

# ── the same independent reference as gen_btext_fixtures.py ──
def rmsnorm(x, w, eps): return x / np.sqrt((x * x).mean(-1, keepdims=True) + eps) * w
def rope(x, pos, base):
    h = x.shape[-1] // 2
    inv = base ** (-(np.arange(h) * 2.0) / x.shape[-1]); ang = np.outer(pos, inv)
    cos = np.concatenate([np.cos(ang)] * 2, -1); sin = np.concatenate([np.sin(ang)] * 2, -1)
    return x * cos + np.concatenate([-x[:, h:], x[:, :h]], -1) * sin
def softmax(x): x = x - x.max(-1, keepdims=True); e = np.exp(x); return e / e.sum(-1, keepdims=True)
def forward(W, ids):
    T = len(ids); pos = np.arange(T); x = W["token_embd.weight"][ids]
    for i in range(NL):
        p = f"blk.{i}."
        h = rmsnorm(x, W[p + "attn_norm.weight"], CFG["rms_norm_eps"])
        q = h @ W[p + "attn_q.weight"].T + W[p + "attn_q.bias"]
        k = h @ W[p + "attn_k.weight"].T + W[p + "attn_k.bias"]
        v = h @ W[p + "attn_v.weight"].T + W[p + "attn_v.bias"]
        outs = []
        for hh in range(NH):
            g = hh // (NH // NKV)
            qh = rope(q[:, hh*HD:(hh+1)*HD], pos, CFG["rope_theta"]); kh = rope(k[:, g*HD:(g+1)*HD], pos, CFG["rope_theta"])
            s = qh @ kh.T / np.sqrt(HD) + np.triu(np.full((T, T), -1e9), 1)
            outs.append(softmax(s) @ v[:, g*HD:(g+1)*HD])
        x = x + np.concatenate(outs, -1) @ W[p + "attn_output.weight"].T
        h = rmsnorm(x, W[p + "ffn_norm.weight"], CFG["rms_norm_eps"])
        g_ = h @ W[p + "ffn_gate.weight"].T; u_ = h @ W[p + "ffn_up.weight"].T
        x = x + ((g_ / (1 + np.exp(-g_))) * u_) @ W[p + "ffn_down.weight"].T
    x = rmsnorm(x, W["output_norm.weight"], CFG["rms_norm_eps"])
    return x @ W["token_embd.weight"].T                      # tied head

def make_weights(seed):
    r = np.random.default_rng(seed); t = {}
    t["token_embd.weight"] = r.normal(0, 0.5, (V, D)); t["output_norm.weight"] = 1 + r.normal(0, 0.1, D)
    for i in range(NL):
        p = f"blk.{i}."
        t[p + "attn_norm.weight"] = 1 + r.normal(0, 0.1, D); t[p + "ffn_norm.weight"] = 1 + r.normal(0, 0.1, D)
        t[p + "attn_q.weight"] = r.normal(0, 0.3, (NH * HD, D)); t[p + "attn_q.bias"] = r.normal(0, 0.1, NH * HD)
        t[p + "attn_k.weight"] = r.normal(0, 0.3, (NKV * HD, D)); t[p + "attn_k.bias"] = r.normal(0, 0.1, NKV * HD)
        t[p + "attn_v.weight"] = r.normal(0, 0.3, (NKV * HD, D)); t[p + "attn_v.bias"] = r.normal(0, 0.1, NKV * HD)
        t[p + "attn_output.weight"] = r.normal(0, 0.3, (D, NH * HD))
        t[p + "ffn_gate.weight"] = r.normal(0, 0.3, (FF, D)); t[p + "ffn_up.weight"] = r.normal(0, 0.3, (FF, D))
        t[p + "ffn_down.weight"] = r.normal(0, 0.3, (D, FF))
    return t

def write_model(name, qt, ids):
    w = make_weights(5)
    path = f"{OUT}/gq.{name}.gguf"
    wr = gguf.GGUFWriter(path, "qwen2")
    wr.add_block_count(NL); wr.add_embedding_length(D); wr.add_feed_forward_length(FF)
    wr.add_head_count(NH); wr.add_head_count_kv(NKV); wr.add_layer_norm_rms_eps(CFG["rms_norm_eps"])
    wr.add_rope_freq_base(CFG["rope_theta"]); wr.add_context_length(512)
    toks = [f"t{i}" for i in range(V)]
    wr.add_token_list(toks); wr.add_token_merges(["t1 t2", "t3 t4"])
    stored = {}
    for k, a in w.items():
        a32 = a.astype(np.float32)
        is_mat = k.endswith(".weight") and a.ndim == 2
        if is_mat and qt in (QT.Q8_0, QT.Q4_0):
            q = quantize(a32, qt); wr.add_tensor(k, q, raw_dtype=qt)
            stored[k] = dequantize(q, qt).astype(np.float64)
        elif is_mat and qt == QT.F16:
            x = a32.astype(np.float16); wr.add_tensor(k, x); stored[k] = x.astype(np.float64)
        else:
            wr.add_tensor(k, a32); stored[k] = a32.astype(np.float64)
    wr.write_header_to_file(); wr.write_kv_data_to_file(); wr.write_tensors_to_file(); wr.close()
    json.dump({"ids": ids, "logits": forward(stored, ids).tolist()}, open(f"{OUT}/gq.{name}.expected.json", "w"))
    print(name, os.path.getsize(path), "bytes")

ids = [3, 17, 5, 42, 8, 1, 29]
write_model("f32", QT.F32, ids); write_model("f16", QT.F16, ids)
write_model("q8_0", QT.Q8_0, ids); write_model("q4_0", QT.Q4_0, ids)

# ── raw K-quant blocks ──
r = np.random.default_rng(99)
wr = gguf.GGUFWriter(f"{OUT}/kq.gguf", "qwen2"); exp = {}
for nm, qt, blk in (("kq4", QT.Q4_K, 144), ("kq6", QT.Q6_K, 210)):
    rows, cols = 6, 512                                    # 6 rows x 2 blocks
    raw = r.integers(0, 256, size=(rows, cols // 256 * blk), dtype=np.uint8)
    # keep the f16 scales finite and moderate so the comparison is not about inf/nan
    for row in raw:
        for b in range(cols // 256):
            o = b * blk
            if qt == QT.Q4_K:
                row[o:o+2] = np.frombuffer(np.float16(r.uniform(0.01, 0.5)).tobytes(), np.uint8)
                row[o+2:o+4] = np.frombuffer(np.float16(r.uniform(0.01, 0.5)).tobytes(), np.uint8)
            else:
                row[o+208:o+210] = np.frombuffer(np.float16(r.uniform(0.01, 0.5)).tobytes(), np.uint8)
    wr.add_tensor(nm, raw, raw_dtype=qt)
    exp[nm] = dequantize(raw, qt).astype(np.float64).tolist()
wr.write_header_to_file(); wr.write_kv_data_to_file(); wr.write_tensors_to_file(); wr.close()
json.dump(exp, open(f"{OUT}/kq.expected.json", "w"))
print("kq ok")


# ── app.q8_0.gguf: a random tiny model that carries a real byte-level tokenizer, so
#    btext/app.b can be exercised end to end (the replies are noise; the plumbing is real) ──
def write_app_model():
    vocab = json.load(open(f"{OUT}/tok.vocab.json"))
    toks = [None] * len(vocab)
    for t, i in vocab.items(): toks[i] = t
    merges = [l.rstrip("\n") for l in open(f"{OUT}/tok.merges.txt") if l.strip() and not l.startswith("#")]
    V2, D2, FF2 = len(toks), 64, 96
    r = np.random.default_rng(7); w = gguf.GGUFWriter(f"{OUT}/app.q8_0.gguf", "qwen2")
    w.add_block_count(2); w.add_embedding_length(D2); w.add_feed_forward_length(FF2)
    w.add_head_count(4); w.add_head_count_kv(2); w.add_layer_norm_rms_eps(1e-6); w.add_rope_freq_base(10000.0); w.add_context_length(512)
    w.add_token_list(toks); w.add_token_merges(merges)
    def mat(n, a, b): w.add_tensor(n, quantize((r.standard_normal((a, b)) * 0.3).astype(np.float32), QT.Q8_0), raw_dtype=QT.Q8_0)
    def vec(n, m, base=0.0): w.add_tensor(n, (base + r.standard_normal(m) * 0.05).astype(np.float32))
    mat("token_embd.weight", V2, D2); vec("output_norm.weight", D2, 1.0)
    for i in range(2):
        p = f"blk.{i}."
        vec(p + "attn_norm.weight", D2, 1.0); vec(p + "ffn_norm.weight", D2, 1.0)
        mat(p + "attn_q.weight", 64, D2); vec(p + "attn_q.bias", 64); mat(p + "attn_k.weight", 32, D2); vec(p + "attn_k.bias", 32)
        mat(p + "attn_v.weight", 32, D2); vec(p + "attn_v.bias", 32); mat(p + "attn_output.weight", D2, 64)
        mat(p + "ffn_gate.weight", FF2, D2); mat(p + "ffn_up.weight", FF2, D2); mat(p + "ffn_down.weight", D2, FF2)
    w.write_header_to_file(); w.write_kv_data_to_file(); w.write_tensors_to_file(); w.close()
    print("app model", V2, "tokens")
write_app_model()


# ── files the loader must REFUSE politely ──
def write_refusals():
    w = gguf.GGUFWriter(f"{OUT}/llama.gguf", "llama")
    w.add_block_count(2); w.add_embedding_length(64); w.add_feed_forward_length(96); w.add_head_count(4)
    w.add_token_list(["a", "b"]); w.add_token_merges([])
    w.add_tensor("token_embd.weight", np.zeros((8, 64), dtype=np.float32))
    w.write_header_to_file(); w.write_kv_data_to_file(); w.write_tensors_to_file(); w.close()
    # an unsupported quantization (Q2_K): raw bytes, never decoded
    w = gguf.GGUFWriter(f"{OUT}/q2k.gguf", "qwen2")
    w.add_block_count(1); w.add_embedding_length(256); w.add_feed_forward_length(256); w.add_head_count(4); w.add_head_count_kv(2)
    w.add_token_list(["a", "b"]); w.add_token_merges([])
    w.add_tensor("token_embd.weight", np.zeros((4, 84 * 1), dtype=np.uint8), raw_dtype=QT.Q2_K)
    w.write_header_to_file(); w.write_kv_data_to_file(); w.write_tensors_to_file(); w.close()
    print("refusal fixtures ok")
write_refusals()


# ── a SPLIT model, as llama.cpp's gguf-split writes it: shard 1 carries the metadata and part of
#    the tensors; shard 2 carries the rest. Same weights as gq.q8_0.gguf, so the expected logits match. ──
def write_split():
    w5 = make_weights(5)
    names = list(w5.keys())
    first = [n for n in names if n in ("token_embd.weight", "output_norm.weight") or n.startswith("blk.0.")]
    second = [n for n in names if n not in first]
    for idx, group in ((1, first), (2, second)):
        wr = gguf.GGUFWriter(f"{OUT}/gqsplit-0000{idx}-of-00002.gguf", "qwen2")
        wr.add_uint16("split.no", idx - 1); wr.add_uint16("split.count", 2); wr.add_int32("split.tensors.count", len(names))
        if idx == 1:
            wr.add_block_count(NL); wr.add_embedding_length(D); wr.add_feed_forward_length(FF)
            wr.add_head_count(NH); wr.add_head_count_kv(NKV); wr.add_layer_norm_rms_eps(CFG["rms_norm_eps"])
            wr.add_rope_freq_base(CFG["rope_theta"]); wr.add_context_length(512)
            wr.add_token_list([f"t{i}" for i in range(V)]); wr.add_token_merges(["t1 t2", "t3 t4"])
        for k in group:
            a32 = w5[k].astype(np.float32)
            if k.endswith(".weight") and w5[k].ndim == 2:
                wr.add_tensor(k, quantize(a32, QT.Q8_0), raw_dtype=QT.Q8_0)
            else:
                wr.add_tensor(k, a32)
        wr.write_header_to_file(); wr.write_kv_data_to_file(); wr.write_tensors_to_file(); wr.close()
    print("split fixtures ok:", len(first), "+", len(second), "tensors")
write_split()
