#!/usr/bin/env python3
"""
End-to-end test of the SplannesAI server API (standard library only).

    python3 tools/test_gui_api.py http://127.0.0.1:17878 data/token.txt path/to/model.gguf [expect_text]

Walks the same calls the window makes: state, inspect (good / missing), load, a streamed chat turn,
a second turn (the KV cache must be reused), stop mid-reply, auth. Exits non-zero if any check fails.
`expect_text` (optional) must appear in the first reply.
"""
import json, sys, urllib.request, urllib.error

base, token_file, model = sys.argv[1], sys.argv[2], sys.argv[3]
expect = sys.argv[4] if len(sys.argv) > 4 else None
token = open(token_file).read().strip()
fails = 0


def call(path, body=None, tok=True, method=None):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(base + path, data=data, method=method or ("POST" if body is not None else "GET"))
    if body is not None: req.add_header("Content-Type", "application/json")
    if tok: req.add_header("X-Splannes-Token", token)
    try:
        with urllib.request.urlopen(req, timeout=600) as r: return r.status, json.loads(r.read().decode("utf-8", "replace") or "{}")
    except urllib.error.HTTPError as e:
        try: return e.code, json.loads(e.read().decode("utf-8", "replace") or "{}")
        except Exception: return e.code, {}


def check(cond, name, extra=""):
    global fails
    print(("  ok    " if cond else "  FAIL  ") + name + (f"  [{extra}]" if extra else ""), flush=True)
    if not cond: fails += 1


def chat(messages, max_tokens=16, temperature=0, stop_after=None):
    code, r = call("/api/chat/start", {"messages": messages, "max_tokens": max_tokens, "temperature": temperature})
    if code != 200: return None, r
    text, sid, stats, steps = r["delta"], r["sid"], r["stats"], 0
    done = r["done"]
    while not done:
        if stop_after is not None and steps >= stop_after:
            call("/api/chat/stop", {"sid": sid}); return text, {"stopped": True, "stats": stats}
        code, r = call("/api/chat/next", {"sid": sid, "n": 1})
        text += r["delta"]; done = r["done"]; stats = r.get("stats") or stats; steps += 1
    return text, {"stats": stats, "reason": r.get("reason", "")}


print("== auth")
code, _ = call("/api/state", tok=False)
check(code == 401, "an API call without the token is refused", f"HTTP {code}")
code, _ = call("/api/ping")
check(code == 200, "and accepted with it")
print("== state")
code, st = call("/api/state")
check(code == 200 and "version" in st and st["model"] is None, "state reports the app version and no model yet", st.get("version", ""))
print("== inspect")
code, ins = call("/api/inspect", {"path": model})
check(ins.get("ok") and ins.get("problem") is None, "a good model is accepted", f"{ins.get('name')}, {ins.get('params_b')}B, {ins.get('types')}")
code, bad = call("/api/inspect", {"path": "definitely/not/here.gguf"})
check(bad.get("ok") is False and "not found" in bad.get("error", "").lower(), "a missing file is reported, not crashed on")
print("== load")
code, ld = call("/api/load", {"path": '"' + model + '"'})
check(ld.get("ok") is True, "the model loads (quotes around the path are tolerated)", f"mode {ld.get('info', {}).get('mode')}, {ld.get('info', {}).get('load_s')} s")
code, st = call("/api/state")
check(st.get("model") and st["model"].get("name") and len(st.get("recent", [])) >= 1, "it is now the current model and is remembered in the recent list")
print("== chat")
q1 = "What is the capital of France? Answer in one word."
text1, meta1 = chat([{"role": "user", "content": q1}], 24)
print("     reply 1:", json.dumps(text1)[:120], meta1.get("stats"), flush=True)
check(text1 is not None and len(text1) > 0, "a reply streams back token by token")
if expect: check(expect.lower() in (text1 or "").lower(), f"the reply contains '{expect}'")
msgs = [{"role": "user", "content": q1}, {"role": "assistant", "content": text1}, {"role": "user", "content": "And of Italy?"}]
text2, meta2 = chat(msgs, 16)
print("     reply 2:", json.dumps(text2)[:120], meta2.get("stats"), flush=True)
check(text2 is not None and meta2["stats"]["reused_tokens"] > 5, "the second turn reuses the conversation already in the KV cache", f"reused {meta2['stats']['reused_tokens']} of {meta2['stats']['prompt_tokens']} prompt tokens")
t3, m3 = chat([{"role": "user", "content": "Count from one to twenty."}], 40, stop_after=2)
check(m3.get("stopped") is True, "a reply can be stopped part-way")
text4, meta4 = chat([{"role": "user", "content": "Say hi."}], 8)
check(text4 is not None, "and the engine is still usable afterwards")
code, gone = call("/api/chat/next", {"sid": 999999, "n": 1})
check(gone.get("done") is True, "asking for a session that does not exist ends cleanly")
code, ns = call("/api/chat/start", {"messages": [], "max_tokens": 4})
check(code == 400, "an empty conversation is rejected", f"HTTP {code}")
print("== unload")
call("/api/unload", {})
code, r = call("/api/chat/start", {"messages": [{"role": "user", "content": "hi"}]})
check(code == 409, "chatting with no model loaded is a clear error", f"HTTP {code}")
print("FAILURES:", fails)
sys.exit(1 if fails else 0)
