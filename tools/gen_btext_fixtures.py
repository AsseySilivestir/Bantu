#!/usr/bin/env python3
"""
gen_btext_fixtures.py -- write the fixtures tests/btext_llm_test.b checks against.

A tiny Qwen2-shaped model is built with random weights and run through an
independent NumPy implementation of the Qwen2 forward pass (HF conventions:
rotate-half RoPE, GQA by repeating KV heads, RMSNorm, SwiGLU, additive causal
mask). The weights are written as real .safetensors files, in F32, BF16 and F16,
rounded to that format FIRST so the reference runs on exactly the values the
file stores. The expected logits go beside them as JSON.

No PyTorch is needed or used: the reference is plain NumPy, written from the
Qwen2 definition. It is a differential check against a second implementation,
not against transformers.Qwen2DecoderLayer.

    python3 tools/gen_btext_fixtures.py
"""
import json, struct, os
import numpy as np

OUT = os.path.join(os.path.dirname(__file__), "..", "tests", "fixtures", "btext")
os.makedirs(OUT, exist_ok=True)


def bf16_round(a):
    a32 = np.asarray(a, dtype=np.float32)
    u = a32.view(np.uint32).astype(np.uint64)
    rounded = ((u + 0x7FFF + ((u >> 16) & 1)) >> 16).astype(np.uint16)  # RNE
    return rounded


def bf16_to_f64(u16):
    return (u16.astype(np.uint32) << 16).view(np.float32).astype(np.float64)


def write_st(path, tensors, dtype):
    """tensors: name -> float64 array. Returns name -> the float64 values stored."""
    header, blobs, stored, off = {}, [], {}, 0
    for name, a in tensors.items():
        if dtype == "F32":
            x = a.astype(np.float32); raw = x.tobytes(); stored[name] = x.astype(np.float64)
        elif dtype == "BF16":
            u = bf16_round(a); raw = u.tobytes(); stored[name] = bf16_to_f64(u)
        elif dtype == "F16":
            x = a.astype(np.float16); raw = x.tobytes(); stored[name] = x.astype(np.float64)
        header[name] = {"dtype": dtype, "shape": list(a.shape), "data_offsets": [off, off + len(raw)]}
        blobs.append(raw); off += len(raw)
    hj = json.dumps(header).encode()
    hj += b" " * ((8 - len(hj) % 8) % 8)
    with open(path, "wb") as f:
        f.write(struct.pack("<Q", len(hj))); f.write(hj)
        for b in blobs: f.write(b)
    return stored


# ── the independent reference ───────────────────────────────────────────
def rmsnorm(x, w, eps):
    return x / np.sqrt((x * x).mean(-1, keepdims=True) + eps) * w

def rope(x, pos, base):                       # x [T, hd]
    hd = x.shape[-1]; h = hd // 2
    inv = base ** (-(np.arange(h) * 2.0) / hd)
    ang = np.outer(pos, inv)
    cos = np.concatenate([np.cos(ang)] * 2, -1); sin = np.concatenate([np.sin(ang)] * 2, -1)
    rot = np.concatenate([-x[:, h:], x[:, :h]], -1)
    return x * cos + rot * sin

def softmax(x):
    x = x - x.max(-1, keepdims=True); e = np.exp(x); return e / e.sum(-1, keepdims=True)

def forward(cfg, W, ids):
    d, nh, nkv = cfg["hidden_size"], cfg["num_attention_heads"], cfg["num_key_value_heads"]
    hd = d // nh; grp = nh // nkv; base = cfg["rope_theta"]; eps = cfg["rms_norm_eps"]
    T = len(ids); pos = np.arange(T)
    x = W["model.embed_tokens.weight"][ids]
    for i in range(cfg["num_hidden_layers"]):
        p = f"model.layers.{i}."
        h = rmsnorm(x, W[p + "input_layernorm.weight"], eps)
        q = h @ W[p + "self_attn.q_proj.weight"].T + W[p + "self_attn.q_proj.bias"]
        k = h @ W[p + "self_attn.k_proj.weight"].T + W[p + "self_attn.k_proj.bias"]
        v = h @ W[p + "self_attn.v_proj.weight"].T + W[p + "self_attn.v_proj.bias"]
        outs = []
        for hh in range(nh):
            g = hh // grp
            qh = rope(q[:, hh*hd:(hh+1)*hd], pos, base)
            kh = rope(k[:, g*hd:(g+1)*hd], pos, base)
            vh = v[:, g*hd:(g+1)*hd]
            s = qh @ kh.T / np.sqrt(hd)
            s = s + np.triu(np.full((T, T), -1e9), 1)
            outs.append(softmax(s) @ vh)
        x = x + np.concatenate(outs, -1) @ W[p + "self_attn.o_proj.weight"].T
        h = rmsnorm(x, W[p + "post_attention_layernorm.weight"], eps)
        g_ = h @ W[p + "mlp.gate_proj.weight"].T; u_ = h @ W[p + "mlp.up_proj.weight"].T
        x = x + ((g_ / (1 + np.exp(-g_))) * u_) @ W[p + "mlp.down_proj.weight"].T
    x = rmsnorm(x, W["model.norm.weight"], eps)
    head = W["lm_head.weight"] if "lm_head.weight" in W else W["model.embed_tokens.weight"]
    return x @ head.T


def make(name, cfg, seed, ids):
    rng = np.random.default_rng(seed)
    d, nh, nkv, ff, V = cfg["hidden_size"], cfg["num_attention_heads"], cfg["num_key_value_heads"], cfg["intermediate_size"], cfg["vocab_size"]
    hd = d // nh
    t = {"model.embed_tokens.weight": rng.normal(0, 0.5, (V, d)), "model.norm.weight": 1 + rng.normal(0, 0.1, d)}
    for i in range(cfg["num_hidden_layers"]):
        p = f"model.layers.{i}."
        t[p + "input_layernorm.weight"] = 1 + rng.normal(0, 0.1, d)
        t[p + "post_attention_layernorm.weight"] = 1 + rng.normal(0, 0.1, d)
        t[p + "self_attn.q_proj.weight"] = rng.normal(0, 0.3, (nh * hd, d)); t[p + "self_attn.q_proj.bias"] = rng.normal(0, 0.1, nh * hd)
        t[p + "self_attn.k_proj.weight"] = rng.normal(0, 0.3, (nkv * hd, d)); t[p + "self_attn.k_proj.bias"] = rng.normal(0, 0.1, nkv * hd)
        t[p + "self_attn.v_proj.weight"] = rng.normal(0, 0.3, (nkv * hd, d)); t[p + "self_attn.v_proj.bias"] = rng.normal(0, 0.1, nkv * hd)
        t[p + "self_attn.o_proj.weight"] = rng.normal(0, 0.3, (d, nh * hd))
        t[p + "mlp.gate_proj.weight"] = rng.normal(0, 0.3, (ff, d)); t[p + "mlp.up_proj.weight"] = rng.normal(0, 0.3, (ff, d))
        t[p + "mlp.down_proj.weight"] = rng.normal(0, 0.3, (d, ff))
    if not cfg["tie_word_embeddings"]:
        t["lm_head.weight"] = rng.normal(0, 0.3, (V, d))
    json.dump(cfg, open(f"{OUT}/{name}.config.json", "w"))
    for dt in ("F32", "BF16", "F16"):
        stored = write_st(f"{OUT}/{name}.{dt.lower()}.safetensors", t, dt)
        logits = forward(cfg, stored, ids)
        json.dump({"ids": ids, "logits": logits.tolist()}, open(f"{OUT}/{name}.{dt.lower()}.expected.json", "w"))
    print(name, "ok")


make("tiny", dict(vocab_size=50, hidden_size=16, num_hidden_layers=2, num_attention_heads=4, num_key_value_heads=2,
                  intermediate_size=24, rope_theta=1000000.0, rms_norm_eps=1e-6, tie_word_embeddings=True),
     seed=1, ids=[3, 17, 5, 42, 8, 1, 29])
make("untied", dict(vocab_size=40, hidden_size=12, num_hidden_layers=3, num_attention_heads=6, num_key_value_heads=3,
                    intermediate_size=20, rope_theta=10000.0, rms_norm_eps=1e-5, tie_word_embeddings=False),
     seed=2, ids=[7, 7, 0, 39, 21])
