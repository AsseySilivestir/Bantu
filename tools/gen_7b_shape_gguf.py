"""Writes a Qwen2.5-7B-SHAPED GGUF with random weights and NL layers (for speed measurements only).
usage: gen_7b_shape_gguf.py q4_k|q4_0 NL out.gguf fixtures_dir   (fixtures_dir has tok.vocab.json / tok.merges.txt)"""
import numpy as np, gguf, sys, json, time
from gguf import GGMLQuantizationType as QT
kind, NL, out, OUTD = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
D,NH,NKV,FF,V=3584,28,4,18944,152064; HD=D//NH
r=np.random.default_rng(5)
vocab=json.load(open(f"{OUTD}/tok.vocab.json", encoding="utf-8")); toks=[None]*len(vocab)
for t,i in vocab.items(): toks[i]=t
merges=[l.rstrip("\n") for l in open(f"{OUTD}/tok.merges.txt", encoding="utf-8") if l.strip() and not l.startswith("#")]
w=gguf.GGUFWriter(out,"qwen2")
w.add_block_count(NL); w.add_embedding_length(D); w.add_feed_forward_length(FF); w.add_head_count(NH); w.add_head_count_kv(NKV)
w.add_token_list(toks); w.add_token_merges(merges)
w.add_layer_norm_rms_eps(1e-6); w.add_rope_freq_base(1000000.0); w.add_context_length(2048)
def mat(name,rows,cols,qt):
    if qt==QT.Q4_K: blk,per=144,256
    elif qt==QT.Q6_K: blk,per=210,256
    else: blk,per=18,32
    nb=cols//per
    a=r.integers(0,256,size=(rows,nb*blk),dtype=np.uint8); v=a.reshape(rows,nb,blk)
    if qt==QT.Q4_K: v[:,:,0]=0x66; v[:,:,1]=0x2E; v[:,:,2]=0x66; v[:,:,3]=0x2A
    elif qt==QT.Q6_K: v[:,:,208]=0x66; v[:,:,209]=0x2E
    else: v[:,:,0]=0x66; v[:,:,1]=0x2A
    w.add_tensor(name,a,raw_dtype=qt)
def vec(name,n,base=0.0): w.add_tensor(name,(base+r.standard_normal(n,dtype=np.float32)*0.05).astype(np.float32))
main = QT.Q4_K if kind=="q4_k" else QT.Q4_0
head = QT.Q6_K if kind=="q4_k" else QT.Q4_0
mat("token_embd.weight",V,D,main); mat("output.weight",V,D,head); vec("output_norm.weight",D,1.0)
for i in range(NL):
    p=f"blk.{i}."
    vec(p+"attn_norm.weight",D,1.0); vec(p+"ffn_norm.weight",D,1.0)
    mat(p+"attn_q.weight",NH*HD,D,main); vec(p+"attn_q.bias",NH*HD); mat(p+"attn_k.weight",NKV*HD,D,main); vec(p+"attn_k.bias",NKV*HD)
    mat(p+"attn_v.weight",NKV*HD,D,main); vec(p+"attn_v.bias",NKV*HD); mat(p+"attn_output.weight",D,NH*HD,main)
    mat(p+"ffn_gate.weight",FF,D,main); mat(p+"ffn_up.weight",FF,D,main); mat(p+"ffn_down.weight",D,FF,main)
w.write_header_to_file(); w.write_kv_data_to_file(); w.write_tensors_to_file(); w.close()
