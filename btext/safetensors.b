// ════════════════════════════════════════════════════════════════════════
//  btext/safetensors.b — read and write Hugging Face .safetensors files.
//
//  WP1.1 of BANTU-LLM / SPEC / 001 (the safetensors half; GGUF is not done).
//
//  File layout: 8 bytes little-endian u64 N, then N bytes of JSON
//  {"name": {"dtype": "BF16", "shape": [..], "data_offsets": [b, e]}, ...},
//  then the raw tensors, offsets counted from the end of the JSON.
//
//  Supported dtypes: F32, F64, F16, BF16 (all returned as the requested float
//  dtype), and I64/I32/I16/I8/U8 (returned as i64). Anything else raises BY
//  NAME at load time rather than loading a wrong answer.
//
//  Memory: the whole file is read into one string (Bantu has no seek), so a
//  single shard must fit in RAM alongside its decoded tensors. Hugging Face
//  shards at ~5 GB, and Qwen2.5-0.5B is a single ~1 GB file.
// ════════════════════════════════════════════════════════════════════════

$ST_CHUNK = 4000000;

// Decode BF16 by padding each 2-byte value with two zero low bytes, which is
// exactly how a bf16 is defined: the top 16 bits of an f32. Chunked, because
// the transient is 6 i64s per element.
def _bf16($raw, $n, $dtype) {
    $parts = [];
    $off = 0;
    while ($off < $n) {
        $cnt = $n - $off;
        if ($cnt > $ST_CHUNK) { $cnt = $ST_CHUNK; }
        $a = nd_frombytes(substr($raw, $off * 2, $cnt * 2), "u8", [$cnt, 2]);
        $z = nd_full([$cnt, 2], 0, "i64");
        $f = nd_frombytes(nd_tobytes(nd_concat([$z, $a], 1), "u8"), "f32le", null);
        push($parts, nd_astype($f, $dtype));
        $off = $off + $cnt;
    }
    if (len($parts) == 1) { return $parts[0]; }
    return nd_concat($parts, 0);
}

// IEEE half: sign(1) exponent(5) mantissa(10). Inf/NaN raise; a weight file
// containing one is corrupt for inference purposes.
def _f16($raw, $n, $dtype) {
    $parts = [];
    $off = 0;
    while ($off < $n) {
        $cnt = $n - $off;
        if ($cnt > $ST_CHUNK) { $cnt = $ST_CHUNK; }
        $u = nd_frombytes(substr($raw, $off * 2, $cnt * 2), "u16le", null);
        $s = nd_floor_divide($u, 32768, null);
        $e = nd_mod(nd_floor_divide($u, 1024, null), 32, null);
        $m = nd_astype(nd_mod($u, 1024, null), "f64");
        if (nd_get(nd_reshape(nd_max(nd_astype($e, "f64"), null, null), [1]), [0]) >= 31) {
            throw "btext.safetensors: an F16 tensor contains inf/NaN";
        }
        $normal = nd_multiply(nd_add(1.0, nd_multiply($m, 1.0 / 1024.0, null), null),
                              nd_power(2.0, nd_astype(nd_add($e, -15, null), "f64"), null), null);
        $sub = nd_multiply($m, 1.0 / 16777216.0, null);
        $val = nd_where(nd_greater($e, 0, null), $normal, $sub, null);
        $sign = nd_add(1.0, nd_multiply(nd_astype($s, "f64"), -2.0, null), null);
        push($parts, nd_astype(nd_multiply($val, $sign, null), $dtype));
        $off = $off + $cnt;
    }
    if (len($parts) == 1) { return $parts[0]; }
    return nd_concat($parts, 0);
}

def _prod($shape) {
    $p = 1;
    $i = 0;
    while ($i < len($shape)) { $p = $p * $shape[$i]; $i = $i + 1; }
    return $p;
}

def _decode($raw, $dtype_name, $shape, $out_dtype, $who) {
    $n = _prod($shape);
    $flat = null;
    if ($dtype_name == "F32") { $flat = nd_astype(nd_frombytes($raw, "f32le", null), $out_dtype); }
    else if ($dtype_name == "F64") { $flat = nd_astype(nd_frombytes($raw, "f64le", null), $out_dtype); }
    else if ($dtype_name == "BF16") { $flat = _bf16($raw, $n, $out_dtype); }
    else if ($dtype_name == "F16") { $flat = _f16($raw, $n, $out_dtype); }
    else if ($dtype_name == "I64") { $flat = nd_frombytes($raw, "i64le", null); }
    else if ($dtype_name == "I32") { $flat = nd_frombytes($raw, "i32le", null); }
    else if ($dtype_name == "I16") { $flat = nd_frombytes($raw, "i16le", null); }
    else if ($dtype_name == "I8") { $flat = nd_frombytes($raw, "i8", null); }
    else if ($dtype_name == "U8") { $flat = nd_frombytes($raw, "u8", null); }
    else {
        throw "btext.safetensors: tensor '" + $who + "' has dtype " + $dtype_name
            + ", which is not supported (F32 F64 F16 BF16 I64 I32 I16 I8 U8 are)";
    }
    if (nd_size($flat) != $n) {
        throw "btext.safetensors: tensor '" + $who + "' holds " + str(nd_size($flat))
            + " elements but its shape " + str($shape) + " needs " + str($n);
    }
    return nd_reshape($flat, $shape);
}

def _header($raw, $path) {
    if (len($raw) < 8) { throw "btext.safetensors: '" + $path + "' is too short to be a safetensors file"; }
    $hn = nd_get(nd_frombytes(substr($raw, 0, 8), "u64le", null), [0]);
    if ($hn <= 0 || 8 + $hn > len($raw)) {
        throw "btext.safetensors: '" + $path + "' has an impossible header length " + str($hn);
    }
    return {"meta": json.parse(substr($raw, 8, $hn)), "base": 8 + $hn};
}

// Header only: name -> {"dtype", "shape"}. Reads the file once.
def safetensors_info($path) {
    $raw = readfile($path, "rb");
    $h = _header($raw, $path);
    $out = {};
    for $name, $t in $h["meta"].items() {
        if ($name != "__metadata__") { $out[$name] = {"dtype": $t["dtype"], "shape": $t["shape"]}; }
    }
    return $out;
}

// Load every tensor as `dtype` (default "f32"). Returns name -> ndarray.
def load_safetensors($path, $dtype) {
    $dt = $dtype;
    if ($dt == null) { $dt = "f32"; }
    $raw = readfile($path, "rb");
    $h = _header($raw, $path);
    $out = {};
    for $name, $t in $h["meta"].items() {
        if ($name == "__metadata__") { continue; }
        $b = $t["data_offsets"][0];
        $e = $t["data_offsets"][1];
        if ($b < 0 || $e < $b || $h["base"] + $e > len($raw)) {
            throw "btext.safetensors: tensor '" + $name + "' points outside the file";
        }
        $out[$name] = _decode(substr($raw, $h["base"] + $b, $e - $b), $t["dtype"], $t["shape"], $dt, $name);
    }
    return $out;
}

// Write float tensors as F32 (what a LoRA adapter needs). tensors: name -> ndarray.
def save_safetensors($path, $tensors, $metadata) {
    $meta = {};
    if ($metadata != null) { $meta["__metadata__"] = $metadata; }
    $body = "";
    $parts = [];
    $off = 0;
    for $name, $a in $tensors.items() {
        $bytes = nd_tobytes(nd_astype($a, "f64"), "f32le");
        $meta[$name] = {"dtype": "F32", "shape": nd_shape($a), "data_offsets": [$off, $off + len($bytes)]};
        push($parts, $bytes);
        $off = $off + len($bytes);
    }
    $hdr = json.stringify($meta);
    while (len($hdr) % 8 != 0) { $hdr = $hdr + " "; }
    $lenbytes = nd_tobytes(nd([len($hdr)], "i64"), "u64le");
    writefile($path, $lenbytes + $hdr + join($parts, ""), "wb");
    return len($hdr) + 8 + $off;
}
