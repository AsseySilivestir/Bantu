// Times a model file: THR=threads MODE=stream|mapped|resident GG=path bantu run tools/bench_7b_shape.b --quiet
include "../btorch/btorch.b" as bt;
include "../btext/gguf.b" as gg;
include "../btext/ooc.b" as ooc;
bt.set_default_dtype("f32");
nd_set_threads(num(env("THR")));
$mode = env("MODE");
$r = null;
$c0 = clock();
if ($mode == "stream") { $r = ooc.load_gguf_stream(env("GG"), {}); }
else if ($mode == "mapped") { $r = ooc.load_gguf_mapped(env("GG"), {}); }
else { $r = gg.load_gguf(env("GG"), "quantized"); }
print("threads " + str(nd_get_threads()) + "  mode " + $mode + "  load ms " + str(clock() - $c0));
$m = $r["model"];
$ids = []; $i = 0; while ($i < 24) { push($ids, 3 + $i); $i = $i + 1; }
bt.no_grad(def() {
    $cache = $m.new_cache();
    $c0 = clock(); $o = $m.forward($ids, $cache, 0, true); print("PREFILL24 " + str(clock() - $c0));
    $cache = $o["cache"]; $c0 = clock(); $k = 0;
    while ($k < 3) { $o = $m.forward([7], $cache, 24 + $k, true); $cache = $o["cache"]; $k = $k + 1; }
    print("DECODE " + str((clock() - $c0) / 3));
    return null;
});
