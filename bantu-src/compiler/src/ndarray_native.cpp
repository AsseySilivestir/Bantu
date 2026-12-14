/**
 * numba — builtin registration and the Bantu-facing surface.
 *
 * The ONLY translation unit that includes ndarray_native.hpp, so it is the one
 * the build scripts compile at -O3 while everything else stays at -O2 (N11).
 *
 * Phase 1 scope: the array itself, buffers, zero-copy views, creation,
 * introspection, shape operations and element access. Broadcasting and the
 * ufuncs arrive in Phase 2; see numba-suite/ROADMAP.md.
 */

#include "ndarray_native.hpp"
#include "parallel.hpp"
#include <fstream>
#include <cstring>      // memcpy, for the nd_frombytes/nd_tobytes float paths
#include "ndarray_api.hpp"
#include "ndarray_ufunc_reg.hpp"
#include "ndarray_reduce_reg.hpp"
#include "ndarray_sort_reg.hpp"
#include "ndarray_manip_reg.hpp"
#include "ndarray_linalg_reg.hpp"
#include "ndarray_dispatch.hpp"
#include "tree_native.hpp"      // the tree_ family (bkit K7)
#include "quant_native.hpp"     // the qt_ family (int8/int4 weights, GGUF blocks)

namespace numba {

// ═════════════════════════════════════════════════════════════════════════════
// Argument helpers
//
// Every one of these raises a std::exception on bad input, which registerBuiltins
// turns into a catchable Bantu error naming the builtin. Nothing here may kill
// the process: the sua.udp review is the precedent, where two of four defects
// were fatal because one unvalidated argument reached an allocation.
// ═════════════════════════════════════════════════════════════════════════════

static void needArgs(const std::vector<Value>& a, size_t n, const char* usage) {
    if (a.size() < n) throw std::runtime_error(std::string("usage: ") + usage);
}

// One non-negative, integral extent.
static size_t extentFrom(const Value& v, const char* what) {
    if (!v.isNumber()) {
        throw std::runtime_error(std::string(what) + ": a dimension must be a number (got " +
                                 v.toString() + ")");
    }
    const double d = v.numberVal;
    if (std::isnan(d) || std::isinf(d)) {
        throw std::runtime_error(std::string(what) + ": a dimension must be finite (got " +
                                 v.toString() + ")");
    }
    if (d < 0) {
        throw std::runtime_error(std::string(what) + ": a dimension cannot be negative (got " +
                                 v.toString() + ")");
    }
    if (d != std::floor(d)) {
        throw std::runtime_error(std::string(what) + ": a dimension must be a whole number (got " +
                                 v.toString() + ")");
    }
    if (d > 9007199254740992.0) {   // 2^53: beyond this a double is not exact
        throw std::runtime_error(std::string(what) + ": dimension " + v.toString() +
                                 " is too large to be represented exactly");
    }
    return (size_t)d;
}

// A shape: either a single number (1-D) or a list of numbers. An empty list is
// a 0-d scalar, which is a legitimate shape, not an error.
static std::vector<size_t> shapeFrom(const Value& v, const char* what) {
    std::vector<size_t> shape;
    if (v.isNumber()) { shape.push_back(extentFrom(v, what)); return shape; }
    if (!v.isList()) {
        throw std::runtime_error(std::string(what) +
            ": shape must be a number or a list of numbers (got " + v.toString() + ")");
    }
    if (v.listVal.size() > 32) {
        throw std::runtime_error(std::string(what) + ": " + std::to_string(v.listVal.size()) +
                                 " dimensions is more than the 32 supported");
    }
    for (const Value& e : v.listVal) shape.push_back(extentFrom(e, what));
    // Validated here so every later size() can multiply without checking.
    shapeProduct(shape, what);
    return shape;
}

static DType dtypeArg(const std::vector<Value>& a, size_t i, DType dflt) {
    if (a.size() <= i || a[i].isNull()) return dflt;
    if (!a[i].isString()) {
        throw std::runtime_error("dtype must be a string: \"f64\", \"i64\" or \"bool\" (got " +
                                 a[i].toString() + ")");
    }
    return dtypeFromName(a[i].stringVal);
}

static double numArg(const std::vector<Value>& a, size_t i, double dflt, const char* what) {
    if (a.size() <= i || a[i].isNull()) return dflt;
    if (!a[i].isNumber()) {
        throw std::runtime_error(std::string(what) + ": expected a number (got " +
                                 a[i].toString() + ")");
    }
    return a[i].numberVal;
}

// ═════════════════════════════════════════════════════════════════════════════
// Nested Bantu list -> array
// ═════════════════════════════════════════════════════════════════════════════

// Shape is taken from the first element at each level, then every sibling is
// checked against it -- a ragged list is an error, with the offending depth and
// both lengths named.
static void inferShape(const Value& v, std::vector<size_t>& shape, size_t depth) {
    if (!v.isList()) return;
    if (depth > 32) throw std::runtime_error("nd: nesting deeper than 32 levels");
    shape.push_back(v.listVal.size());
    if (!v.listVal.empty()) inferShape(v.listVal[0], shape, depth + 1);
}

static void checkRectangular(const Value& v, const std::vector<size_t>& shape, size_t depth) {
    if (depth >= shape.size()) {
        if (v.isList()) {
            throw std::runtime_error("nd: the nesting is ragged -- a list appears at depth " +
                                     std::to_string(depth) + " where a scalar was expected");
        }
        return;
    }
    if (!v.isList()) {
        throw std::runtime_error("nd: the nesting is ragged -- a scalar appears at depth " +
                                 std::to_string(depth) + " where a list of " +
                                 std::to_string(shape[depth]) + " was expected");
    }
    if (v.listVal.size() != shape[depth]) {
        throw std::runtime_error("nd: the nesting is ragged -- depth " + std::to_string(depth) +
                                 " has a list of " + std::to_string(v.listVal.size()) +
                                 " where " + std::to_string(shape[depth]) + " was expected");
    }
    for (const Value& e : v.listVal) checkRectangular(e, shape, depth + 1);
}

// bool if every element is a bool; i64 if every element is a whole number;
// f64 otherwise. Matches what NumPy infers for the same literals.
static void inferDType(const Value& v, bool& allBool, bool& allInt, bool& any) {
    if (v.isList()) { for (const Value& e : v.listVal) inferDType(e, allBool, allInt, any); return; }
    any = true;
    if (v.isBool()) return;
    allBool = false;
    if (!v.isNumber()) {
        throw std::runtime_error("nd: elements must be numbers or booleans (got " +
                                 v.toString() + ")");
    }
    const double d = v.numberVal;
    if (std::isnan(d) || std::isinf(d) || d != std::floor(d)) allInt = false;
}

static void fillNested(const Value& v, NdArray& out, size_t& k) {
    if (v.isList()) { for (const Value& e : v.listVal) fillNested(e, out, k); return; }
    if (v.isBool()) setFromDouble(out, k++, v.boolVal ? 1.0 : 0.0);
    else            setFromDouble(out, k++, v.numberVal);
}

// ═════════════════════════════════════════════════════════════════════════════
// repr
// ═════════════════════════════════════════════════════════════════════════════

static void reprScalar(std::ostringstream& o, const NdArray& a, size_t flat) {
    Value v = getAsValue(a, flat);
    o << v.toString();
}

static void reprRecurse(std::ostringstream& o, const NdArray& a,
                        size_t depth, ptrdiff_t off, bool summarize) {
    const size_t kEdge = 3;
    if (depth == a.ndim()) { reprScalar(o, a, (size_t)off); return; }

    const size_t n = a.shape[depth];
    const ptrdiff_t st = a.strides[depth];
    o << "[";
    if (!summarize || n <= 2 * kEdge + 1) {
        for (size_t i = 0; i < n; i++) {
            if (i) o << ", ";
            reprRecurse(o, a, depth + 1, off + (ptrdiff_t)i * st, summarize);
        }
    } else {
        for (size_t i = 0; i < kEdge; i++) {
            if (i) o << ", ";
            reprRecurse(o, a, depth + 1, off + (ptrdiff_t)i * st, summarize);
        }
        o << ", ...";
        for (size_t i = n - kEdge; i < n; i++) {
            o << ", ";
            reprRecurse(o, a, depth + 1, off + (ptrdiff_t)i * st, summarize);
        }
    }
    o << "]";
}

std::string reprArray(const NdArray& a) {
    std::ostringstream o;
    if (!a.buf) return "<ndarray>";
    // NumPy's threshold: print everything up to 1000 elements, summarize above.
    const bool summarize = a.size() > 1000;
    if (a.ndim() == 0) {
        reprScalar(o, a, a.offset);
    } else {
        reprRecurse(o, a, 0, (ptrdiff_t)a.offset, summarize);
    }
    o << "  (shape=" << shapeStr(a.shape) << ", dtype=" << dtypeName(a.dtype) << ")";
    return o.str();
}

// ═════════════════════════════════════════════════════════════════════════════
// Registration
// ═════════════════════════════════════════════════════════════════════════════

void registerBuiltins(const DefineFn& rawDefine) {
    // Every builtin is also remembered under its short name, so `$a.sum()` and
    // `nd_sum($a)` are the same NativeFn rather than two implementations.
    DefineFn define = [&rawDefine](const char* name, NativeFn fn) {
        noteMethod(name, fn);
        rawDefine(name, std::move(fn));
    };

    // print($a) renders the array rather than "<ndarray>".
    registerHandleRepr(NDARRAY_TAG, &reprArrayHandle);
    // len($a) is the first axis, as in NumPy. A 0-d array has no length, and
    // saying so beats answering 0 -- which is what len() of any handle did
    // before, making a loop over an array silently never run.
    registerHandleLen(NDARRAY_TAG, [](const std::shared_ptr<void>& h) -> long long {
        if (!h) return 0;
        const NdArray& a = *std::static_pointer_cast<NdArray>(h);
        if (a.shape.empty()) return -1;
        return (long long)a.shape[0];
    });

    // Read BANTU_ND_MAX_BYTES once, here, before any script line runs and so
    // before sua has spawned a connection thread.
    initLimits();

    // ── threading (D3) ───────────────────────────────────────────────────────
    // Default 1, i.e. opt-in -- because this interpreter is embedded in sua,
    // where a request handler must not silently take twelve cores for one
    // request, and nothing in the process can tell a web server from a
    // training script. One process, one answer, so the answer is the
    // conservative one and code that wants the machine asks for it.
    //
    // This comment used to justify the default by saying that results would
    // change on a machine with more cores. They do not: the fixed partition
    // (DECISIONS N25) gives bit-identical results at every thread count, which
    // was verified byte-for-byte at 1, 3, 7, 8 and 12 threads over a
    // 1,000,003-element sum and mean and a 997x1013x601 matmul. Opting in is a
    // performance decision and never a correctness one -- which means it is
    // free for anyone not serving concurrent requests, i.e. for most numeric
    // code. The old wording implied a risk that does not exist and left every
    // ML package in the ecosystem at a fifth of the machine's throughput
    // (docs/generative-architecture.md G1/G7).
    //
    // Process-global rather than thread_local, unlike the PRNG (N18/N32): a
    // shared PRNG lets one sua request reshape another's results, a shared
    // thread count cannot.
    define("nd_set_threads", [](std::vector<Value> a) -> Value {
        if (a.empty() || a[0].isNull()) {
            throw std::runtime_error("nd_set_threads(n): n is the thread count, "
                                     "or 0 for as many as the hardware reports");
        }
        if (!a[0].isNumber()) {
            throw std::runtime_error("nd_set_threads: expected a number (got " +
                                     a[0].toString() + ")");
        }
        const double d = a[0].numberVal;
        if (std::isnan(d) || std::isinf(d) || d < 0 || d != std::floor(d)) {
            throw std::runtime_error("nd_set_threads: expected a non-negative whole "
                                     "number, got " + std::to_string(d));
        }
        if (d > 4096) {
            throw std::runtime_error("nd_set_threads: " + std::to_string((long long)d) +
                                     " threads is past any plausible machine; the cap is 256");
        }
        return Value((double)setThreads((size_t)d));
    });
    define("nd_get_threads", [](std::vector<Value>) -> Value {
        return Value((double)getThreads());
    });
    define("nd_hardware_threads", [](std::vector<Value>) -> Value {
        return Value((double)hardwareThreads());
    });

    // ── the allocation ceiling ───────────────────────────────────────────────
    define("nd_max_bytes", [](std::vector<Value> a) -> Value {
        if (!a.empty() && !a[0].isNull()) {
            const double d = a[0].numberVal;
            if (!a[0].isNumber() || d < 1024 || std::isnan(d) || std::isinf(d)) {
                throw std::runtime_error("nd_max_bytes: expected a byte count of at least 1024");
            }
            // Converting a double larger than SIZE_MAX to size_t is undefined,
            // so bound it before the cast. 2^53 bytes is 9 PB -- past any real
            // ceiling, and the point where a double stops being exact anyway.
            if (d > 9007199254740992.0) {
                throw std::runtime_error("nd_max_bytes: a ceiling above 2^53 bytes is not "
                                         "representable exactly");
            }
            // The ratchet (N17): script may lower the ceiling for itself, never
            // raise it past what the operator set in BANTU_ND_MAX_BYTES. A limit
            // the untrusted side can raise is documentation, not a control.
            const size_t want = (size_t)d;
            const size_t hard = hardMaxBytesRef().load(std::memory_order_relaxed);
            if (want > hard) {
                std::ostringstream o;
                o << "nd_max_bytes: " << want << " exceeds the hard ceiling of " << hard
                  << " set by BANTU_ND_MAX_BYTES; a script cannot raise its own limit";
                throw std::runtime_error(o.str());
            }
            maxBytesRef().store(want, std::memory_order_relaxed);
        }
        return Value((double)maxBytesRef().load(std::memory_order_relaxed));
    });

    // Bytes held by live arrays right now — the number the ceiling is actually
    // tested against, so it has to be inspectable or the limit is unexplainable.
    define("nd_live_bytes", [](std::vector<Value>) -> Value {
        return Value((double)liveBytesRef().load(std::memory_order_relaxed));
    });

    // nd_shares_memory(a, b) — do these two address any of the same memory?
    // Conservative like np.may_share_memory: overlapping extents count as
    // sharing even where the stride patterns would never actually collide.
    define("nd_shares_memory", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_shares_memory(a, b)");
        return Value(sharesMemory(*asArray(a[0]), *asArray(a[1])));
    });

    // ── creation ─────────────────────────────────────────────────────────────

    // nd(nestedList, dtype?) — shape inferred from the nesting depth.
    define("nd", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd(list, dtype?)");
        if (a[0].isNumber() || a[0].isBool()) {          // a 0-d scalar array
            DType dt = dtypeArg(a, 1, a[0].isBool() ? DType::BOOL : DType::F64);
            auto out = makeArray({}, dt, "nd");
            setFromDouble(*out, 0, a[0].isBool() ? (a[0].boolVal ? 1.0 : 0.0) : a[0].numberVal);
            return wrap(out);
        }
        if (!a[0].isList()) {
            throw std::runtime_error("nd: expected a list or a number (got " + a[0].toString() + ")");
        }
        std::vector<size_t> shape;
        inferShape(a[0], shape, 0);
        checkRectangular(a[0], shape, 0);

        bool allBool = true, allInt = true, any = false;
        inferDType(a[0], allBool, allInt, any);
        DType inferred = DType::F64;
        if (any) inferred = allBool ? DType::BOOL : (allInt ? DType::I64 : DType::F64);
        DType dt = dtypeArg(a, 1, inferred);

        auto out = makeArray(shape, dt, "nd");
        size_t k = 0;
        fillNested(a[0], *out, k);
        return wrap(out);
    });

    define("nd_zeros", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_zeros(shape, dtype?)");
        return wrap(makeArray(shapeFrom(a[0], "nd_zeros"), dtypeArg(a, 1, DType::F64), "nd_zeros"));
    });

    // Buffers arrive zero-filled, so "empty" is zeros. Kept as a separate name
    // because it documents intent, and because a later free-list would make it
    // genuinely uninitialized.
    define("nd_empty", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_empty(shape, dtype?)");
        // Genuinely uninitialised (N20). It memset like everything else until
        // now, which made the name a lie and made nd_empty exactly as slow as
        // nd_zeros -- for a buffer whose whole purpose is to be overwritten,
        // as every ufunc `out=` destination is.
        return wrap(makeArray(shapeFrom(a[0], "nd_empty"), dtypeArg(a, 1, DType::F64),
                              "nd_empty", false));
    });

    auto filled = [](const std::vector<Value>& a, double v, const char* what) -> Value {
        auto out = makeArray(shapeFrom(a[0], what), dtypeArg(a, 1, DType::F64), what);
        const size_t n = out->size();
        for (size_t i = 0; i < n; i++) setFromDouble(*out, i, v);
        return wrap(out);
    };
    define("nd_ones", [filled](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_ones(shape, dtype?)");
        return filled(a, 1.0, "nd_ones");
    });
    define("nd_full", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_full(shape, value, dtype?)");
        if (!a[1].isNumber() && !a[1].isBool()) {
            throw std::runtime_error("nd_full: the fill value must be a number or a boolean (got " +
                                     a[1].toString() + ")");
        }
        const double v = a[1].isBool() ? (a[1].boolVal ? 1.0 : 0.0) : a[1].numberVal;
        DType dflt = a[1].isBool() ? DType::BOOL : DType::F64;
        auto out = makeArray(shapeFrom(a[0], "nd_full"), dtypeArg(a, 2, dflt), "nd_full");
        const size_t n = out->size();
        for (size_t i = 0; i < n; i++) setFromDouble(*out, i, v);
        return wrap(out);
    });

    auto likeOf = [](const std::vector<Value>& a, double v, const char* what) -> Value {
        auto src = asArray(a[0]);
        auto out = makeArray(src->shape, dtypeArg(a, 1, src->dtype), what);
        const size_t n = out->size();
        for (size_t i = 0; i < n; i++) setFromDouble(*out, i, v);
        return wrap(out);
    };
    define("nd_zeros_like", [likeOf](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_zeros_like(array, dtype?)");
        return likeOf(a, 0.0, "nd_zeros_like");
    });
    define("nd_ones_like", [likeOf](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_ones_like(array, dtype?)");
        return likeOf(a, 1.0, "nd_ones_like");
    });
    define("nd_full_like", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_full_like(array, value, dtype?)");
        auto src = asArray(a[0]);
        if (!a[1].isNumber() && !a[1].isBool()) {
            throw std::runtime_error("nd_full_like: the fill value must be a number or a boolean");
        }
        const double v = a[1].isBool() ? (a[1].boolVal ? 1.0 : 0.0) : a[1].numberVal;
        auto out = makeArray(src->shape, dtypeArg(a, 2, src->dtype), "nd_full_like");
        const size_t n = out->size();
        for (size_t i = 0; i < n; i++) setFromDouble(*out, i, v);
        return wrap(out);
    });

    // nd_arange(stop) | nd_arange(start, stop) | nd_arange(start, stop, step)
    // Arity dispatch, because Bantu builtins cannot have default parameters --
    // that is what the numba.b facade exists to paper over for everything else.
    define("nd_arange", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_arange(stop) | nd_arange(start, stop, step?)");
        double start = 0, stop = 0, step = 1;
        if (a.size() == 1 || a[1].isNull()) { stop = numArg(a, 0, 0, "nd_arange"); }
        else {
            start = numArg(a, 0, 0, "nd_arange");
            stop  = numArg(a, 1, 0, "nd_arange");
            step  = numArg(a, 2, 1, "nd_arange");
        }
        if (step == 0) throw std::runtime_error("nd_arange: step cannot be zero");
        if (std::isnan(start) || std::isnan(stop) || std::isnan(step) ||
            std::isinf(start) || std::isinf(stop) || std::isinf(step)) {
            throw std::runtime_error("nd_arange: start, stop and step must be finite");
        }
        double raw = std::ceil((stop - start) / step);
        if (raw < 0) raw = 0;
        if (raw > 9007199254740992.0) {
            throw std::runtime_error("nd_arange: that range would produce more elements than "
                                     "can be counted exactly");
        }
        const size_t n = (size_t)raw;
        const bool integral = (start == std::floor(start) && step == std::floor(step));
        auto out = makeArray({n}, dtypeArg(a, 3, integral ? DType::I64 : DType::F64), "nd_arange");
        for (size_t i = 0; i < n; i++) setFromDouble(*out, i, start + (double)i * step);
        return wrap(out);
    });

    // nd_linspace(start, stop, num?, endpoint?) — num defaults to 50, as NumPy.
    define("nd_linspace", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_linspace(start, stop, num?, endpoint?)");
        const double start = numArg(a, 0, 0, "nd_linspace");
        const double stop  = numArg(a, 1, 0, "nd_linspace");
        const double numD  = numArg(a, 2, 50, "nd_linspace");
        if (numD < 0 || numD != std::floor(numD) || std::isnan(numD) || std::isinf(numD)) {
            throw std::runtime_error("nd_linspace: num must be a whole number of at least 0 (got " +
                                     std::to_string(numD) + ")");
        }
        const bool endpoint = (a.size() <= 3 || a[3].isNull()) ? true : a[3].isTruthy();
        const size_t n = (size_t)numD;
        auto out = makeArray({n}, DType::F64, "nd_linspace");
        if (n == 1) { setFromDouble(*out, 0, start); return wrap(out); }
        const double div = endpoint ? (double)(n - 1) : (double)n;
        for (size_t i = 0; i < n; i++) {
            setFromDouble(*out, i, start + (stop - start) * ((double)i / div));
        }
        // Land exactly on `stop` rather than within one ulp of it.
        if (endpoint && n > 0) setFromDouble(*out, n - 1, stop);
        return wrap(out);
    });

    // nd_eye(n, m?, k?) — ones on the k-th diagonal.
    define("nd_eye", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_eye(n, m?, k?)");
        const size_t n = extentFrom(a[0], "nd_eye");
        const size_t m = (a.size() > 1 && !a[1].isNull()) ? extentFrom(a[1], "nd_eye") : n;
        const ptrdiff_t k = (ptrdiff_t)std::llround(numArg(a, 2, 0, "nd_eye"));
        auto out = makeArray({n, m}, dtypeArg(a, 3, DType::F64), "nd_eye");
        for (size_t i = 0; i < n; i++) {
            const ptrdiff_t j = (ptrdiff_t)i + k;
            if (j >= 0 && (size_t)j < m) setFromDouble(*out, i * m + (size_t)j, 1.0);
        }
        return wrap(out);
    });
    define("nd_identity", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_identity(n, dtype?)");
        const size_t n = extentFrom(a[0], "nd_identity");
        auto out = makeArray({n, n}, dtypeArg(a, 1, DType::F64), "nd_identity");
        for (size_t i = 0; i < n; i++) setFromDouble(*out, i * n + i, 1.0);
        return wrap(out);
    });

    // ── random ───────────────────────────────────────────────────────────────
    define("nd_seed", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_seed(n)");
        if (!a[0].isNumber()) throw std::runtime_error("nd_seed: expected a number");
        rng().seed((uint64_t)(int64_t)std::llround(a[0].numberVal));
        return Value();
    });
    define("nd_random_uniform", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_random_uniform(shape, lo?, hi?)");
        const double lo = numArg(a, 1, 0.0, "nd_random_uniform");
        const double hi = numArg(a, 2, 1.0, "nd_random_uniform");
        auto out = makeArray(shapeFrom(a[0], "nd_random_uniform"), DType::F64, "nd_random_uniform");
        const size_t n = out->size();
        for (size_t i = 0; i < n; i++) setFromDouble(*out, i, lo + (hi - lo) * rng().uniform());
        return wrap(out);
    });
    define("nd_random_normal", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_random_normal(shape, mu?, sigma?)");
        const double mu    = numArg(a, 1, 0.0, "nd_random_normal");
        const double sigma = numArg(a, 2, 1.0, "nd_random_normal");
        auto out = makeArray(shapeFrom(a[0], "nd_random_normal"), DType::F64, "nd_random_normal");
        const size_t n = out->size();
        // Box-Muller: two normals per pair of uniforms. Adequate here; a
        // Ziggurat is a Phase 7 concern and only if profiling asks for it.
        for (size_t i = 0; i < n; i += 2) {
            double u1 = rng().uniform();
            const double u2 = rng().uniform();
            if (u1 < 1e-300) u1 = 1e-300;                 // log(0) guard
            const double r = std::sqrt(-2.0 * std::log(u1));
            const double t = 6.283185307179586 * u2;
            setFromDouble(*out, i, mu + sigma * r * std::cos(t));
            if (i + 1 < n) setFromDouble(*out, i + 1, mu + sigma * r * std::sin(t));
        }
        return wrap(out);
    });
    define("nd_random_int", [](std::vector<Value> a) -> Value {
        needArgs(a, 3, "nd_random_int(shape, lo, hi)");
        const double lo = numArg(a, 1, 0, "nd_random_int");
        const double hi = numArg(a, 2, 0, "nd_random_int");
        if (hi <= lo) throw std::runtime_error("nd_random_int: hi must be greater than lo");
        const uint64_t span = (uint64_t)(hi - lo);          // half-open [lo, hi)
        auto out = makeArray(shapeFrom(a[0], "nd_random_int"), DType::I64, "nd_random_int");
        const size_t n = out->size();
        for (size_t i = 0; i < n; i++) {
            setFromDouble(*out, i, lo + (double)(rng().next() % span));
        }
        return wrap(out);
    });

    // ── introspection ────────────────────────────────────────────────────────
    define("nd_shape", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_shape(array)");
        auto x = asArray(a[0]);
        std::vector<Value> out;
        for (size_t d : x->shape) out.push_back(Value((double)d));
        return Value(std::move(out));
    });
    define("nd_ndim", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_ndim(array)"); return Value((double)asArray(a[0])->ndim()); });
    define("nd_size", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_size(array)"); return Value((double)asArray(a[0])->size()); });
    define("nd_dtype", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_dtype(array)");
        return Value(std::string(dtypeName(asArray(a[0])->dtype))); });
    define("nd_itemsize", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_itemsize(array)");
        return Value((double)itemsize(asArray(a[0])->dtype)); });
    define("nd_nbytes", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_nbytes(array)");
        auto x = asArray(a[0]);
        return Value((double)(x->size() * itemsize(x->dtype))); });
    define("nd_strides", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_strides(array)");
        auto x = asArray(a[0]);
        std::vector<Value> out;
        for (ptrdiff_t s : x->strides) out.push_back(Value((double)s));
        return Value(std::move(out));
    });
    define("nd_writable", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_writable(array)"); return Value(asArray(a[0])->writable); });
    define("nd_is_contiguous", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_is_contiguous(array, order?)");
        auto x = asArray(a[0]);
        const std::string order = (a.size() > 1 && a[1].isString()) ? a[1].stringVal : "C";
        if (order == "F" || order == "f") return Value(x->isFContig());
        return Value(x->isCContig());
    });
    // "Does this array share memory with another one?" -- the question a user
    // actually has, because it decides whether writing through this handle is
    // visible elsewhere. Covering the whole buffer is NOT enough to answer it:
    // a transposed view covers exactly the same bytes as its base, so
    // ownsAll() alone would call it an independent array. The buffer's
    // reference count is what makes sharing observable.
    define("nd_is_view", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_is_view(array)");
        auto x = asArray(a[0]);
        return Value(x->buf.use_count() > 1 || !x->ownsAll());
    });
    // The stable identity of the underlying buffer. This is how a test PROVES
    // two arrays share memory rather than merely comparing equal.
    define("nd_base_id", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_base_id(array)");
        auto x = asArray(a[0]);
        return Value((double)(uintptr_t)x->buf->data);
    });

    // ── element access ───────────────────────────────────────────────────────
    auto indexList = [](const Value& v, const NdArray& x, const char* what)
                     -> std::vector<size_t> {
        std::vector<size_t> idx;
        if (v.isNumber()) idx.push_back(0);       // placeholder, filled below
        std::vector<Value> raw;
        if (v.isList())        raw = v.listVal;
        else if (v.isNumber()) raw = { v };
        else throw std::runtime_error(std::string(what) +
                 ": the index must be a number or a list of numbers (got " + v.toString() + ")");
        if (raw.size() != x.ndim()) {
            throw std::runtime_error(std::string(what) + ": got " + std::to_string(raw.size()) +
                " index" + (raw.size() == 1 ? "" : "es") + " for a " +
                std::to_string(x.ndim()) + "-dimensional array of shape " + shapeStr(x.shape));
        }
        idx.clear();
        for (size_t d = 0; d < raw.size(); d++) {
            if (!raw[d].isNumber()) {
                throw std::runtime_error(std::string(what) + ": index " + std::to_string(d) +
                                         " is not a number (got " + raw[d].toString() + ")");
            }
            idx.push_back(normIndex(raw[d].numberVal, x.shape[d], d));
        }
        return idx;
    };

    define("nd_get", [indexList](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_get(array, index)");
        auto x = asArray(a[0]);
        if (x->ndim() == 0) return getAsValue(*x, x->offset);
        return getAsValue(*x, flatOffset(*x, indexList(a[1], *x, "nd_get")));
    });

    define("nd_set", [indexList](std::vector<Value> a) -> Value {
        needArgs(a, 3, "nd_set(array, index, value)");
        auto x = asArray(a[0]);
        requireWritable(*x, "nd_set");
        if (!a[2].isNumber() && !a[2].isBool()) {
            throw std::runtime_error("nd_set: the value must be a number or a boolean (got " +
                                     a[2].toString() + ")");
        }
        const double v = a[2].isBool() ? (a[2].boolVal ? 1.0 : 0.0) : a[2].numberVal;
        // NaN and +-inf have no integer representation, and the conversion is
        // silent: llround(NaN) is INT64_MIN and (int64_t)inf is 0 -- the second
        // being worse, because 0 looks like a real answer. NumPy raises here
        // for the same reason. bool is left alone: NaN is truthy, which is a
        // defensible answer and also NumPy's.
        if (x->dtype == DType::I64 && (std::isnan(v) || std::isinf(v))) {
            throw std::runtime_error("nd_set: cannot store " + a[2].toString() +
                " in an i64 array -- it has no integer representation. Use an f64 array, "
                "or nd_astype(a, \"f64\") first");
        }
        const size_t flat = (x->ndim() == 0) ? x->offset
                                             : flatOffset(*x, indexList(a[1], *x, "nd_set"));
        setFromDouble(*x, flat, v);
        return a[0];
    });

    define("nd_to_list", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_to_list(array)");
        auto x = asArray(a[0]);
        // Recursive so the nesting mirrors what nd() accepts, making a
        // round-trip through Bantu lossless in shape as well as value.
        std::function<Value(size_t, ptrdiff_t)> build = [&](size_t depth, ptrdiff_t off) -> Value {
            if (depth == x->ndim()) return getAsValue(*x, (size_t)off);
            std::vector<Value> out;
            out.reserve(x->shape[depth]);
            for (size_t i = 0; i < x->shape[depth]; i++) {
                out.push_back(build(depth + 1, off + (ptrdiff_t)i * x->strides[depth]));
            }
            return Value(std::move(out));
        };
        return build(0, (ptrdiff_t)x->offset);
    });

    // ── copies and casts ─────────────────────────────────────────────────────
    define("nd_copy", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_copy(array)");
        auto x = asArray(a[0]);
        return wrap(contiguousCopy(x, x->dtype));
    });
    define("nd_astype", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_astype(array, dtype)");
        auto x = asArray(a[0]);
        return wrap(contiguousCopy(x, dtypeFromName(a[1].toString())));
    });
    // Already contiguous: hand the same array back rather than copying.
    define("nd_ascontiguous", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_ascontiguous(array)");
        auto x = asArray(a[0]);
        if (x->isCContig()) return a[0];
        return wrap(contiguousCopy(x, x->dtype));
    });

    // ── raw binary file I/O ──────────────────────────────────────────────────
    //
    // nd_fromfile(path, dtype?, shape?, byteOffset?) -> array
    // nd_tofile(array, path, append?)               -> bytes written
    //
    // The reason these are native rather than Bantu: decoding one IEEE-754
    // double from eight bytes in the interpreter is a dozen float operations,
    // and a Bantu list of a million numbers is a million ~190-byte Values --
    // about 190 MB to hold what the array itself stores in 8 MB. So "load a
    // model's weights" was not slow in pure Bantu, it was impossible. NumPy
    // has fromfile/tofile for the same reason, and `lugha` is the first caller.
    //
    // Byte order is the machine's, which is little-endian on every platform
    // Bantu builds for. A file written here reads back identically here; it is
    // a cache or a model checkpoint, not an interchange format.
    define("nd_fromfile", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_fromfile(path, dtype?, shape?, byteOffset?)");
        if (!a[0].isString()) {
            throw std::runtime_error("nd_fromfile: path must be a string (got " +
                                     a[0].toString() + ")");
        }
        const std::string path = a[0].stringVal;
        const DType dt = dtypeArg(a, 1, DType::F64);
        const size_t item = itemsize(dt);

        const double offD = numArg(a, 3, 0.0, "nd_fromfile");
        if (offD < 0 || offD != std::floor(offD)) {
            throw std::runtime_error("nd_fromfile: byteOffset must be a non-negative whole number");
        }
        const size_t byteOffset = (size_t)offD;

        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) throw std::runtime_error("nd_fromfile: cannot open '" + path + "'");
        const std::streamoff total = f.tellg();
        if (total < 0) throw std::runtime_error("nd_fromfile: cannot size '" + path + "'");
        if (byteOffset > (size_t)total) {
            throw std::runtime_error("nd_fromfile: byteOffset " + std::to_string(byteOffset) +
                                     " is past the end of '" + path + "' (" +
                                     std::to_string((size_t)total) + " bytes)");
        }
        const size_t avail = (size_t)total - byteOffset;

        // No shape: the rest of the file, as one axis.
        std::vector<size_t> shape;
        if (a.size() > 2 && !a[2].isNull()) {
            shape = shapeFrom(a[2], "nd_fromfile");
        } else {
            if (avail % item != 0) {
                throw std::runtime_error("nd_fromfile: '" + path + "' has " +
                    std::to_string(avail) + " bytes to read, which is not a whole number of " +
                    std::to_string(item) + "-byte elements");
            }
            shape.push_back(avail / item);
        }

        auto out = makeArray(shape, dt, "nd_fromfile", false);
        const size_t want = checkedMul(out->size(), item, "nd_fromfile");
        if (want > avail) {
            throw std::runtime_error("nd_fromfile: that shape needs " + std::to_string(want) +
                " bytes but only " + std::to_string(avail) + " are available in '" + path + "'");
        }
        if (want) {
            f.seekg((std::streamoff)byteOffset, std::ios::beg);
            if (!f) throw std::runtime_error("nd_fromfile: cannot seek in '" + path + "'");
            f.read(static_cast<char*>(out->buf->data), (std::streamsize)want);
            if ((size_t)f.gcount() != want) {
                throw std::runtime_error("nd_fromfile: short read on '" + path + "' (" +
                    std::to_string((size_t)f.gcount()) + " of " + std::to_string(want) + " bytes)");
            }
        }
        // A bool array must hold only 0 or 1: every kernel and every read-back
        // assumes it, and a stray 2 from a hand-made file would compare unequal
        // to true while still testing as truthy.
        if (dt == DType::BOOL) {
            uint8_t* p = static_cast<uint8_t*>(out->buf->data);
            for (size_t i = 0; i < out->size(); i++) p[i] = p[i] ? 1 : 0;
        }
        return wrap(out);
    });

    define("nd_tofile", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_tofile(array, path, append?)");
        auto x = asArray(a[0]);
        if (!a[1].isString()) {
            throw std::runtime_error("nd_tofile: path must be a string (got " +
                                     a[1].toString() + ")");
        }
        const bool append = a.size() > 2 && !a[2].isNull() && a[2].isBool() && a[2].boolVal;
        // Strided or flipped data is written in logical order, not buffer
        // order, so what comes back out of nd_fromfile is what you wrote.
        ArrayPtr src = x->isCContig() ? x : contiguousCopy(x, x->dtype);
        const size_t bytes = checkedMul(src->size(), itemsize(src->dtype), "nd_tofile");

        std::ios::openmode mode = std::ios::binary |
                                  (append ? std::ios::app : std::ios::trunc);
        std::ofstream f(a[1].stringVal, mode);
        if (!f) throw std::runtime_error("nd_tofile: cannot open '" + a[1].stringVal + "' for writing");
        if (bytes) {
            const char* base = static_cast<const char*>(src->buf->data) +
                               src->offset * itemsize(src->dtype);
            f.write(base, (std::streamsize)bytes);
        }
        f.flush();
        if (!f) throw std::runtime_error("nd_tofile: write to '" + a[1].stringVal + "' failed");
        return Value((double)bytes);
    });

    // ── bytes <-> array ──────────────────────────────────────────────────────
    //
    // nd_frombytes(src, elem?, shape?) -> array
    // nd_tobytes(array, elem?)         -> byte string
    //
    // nd_fromfile above can only read 8-byte elements, because DType is
    // f64/i64/bool -- so a BYTE buffer had no way into an array at all. The
    // only route was readfile -> bytes() -> nd(list), measured at 479 ms and a
    // ~100 MB transient per megabyte: an 8 MB image would spend four seconds
    // and most of a gigabyte turning its own pixels into an array. These are
    // the natural completion of nd_fromfile, and NumPy's frombuffer/tobytes
    // exist for the same reason.
    //
    // `elem` names the WIRE element type -- how wide each value is in the byte
    // string and in what order -- which is independent of the array's dtype:
    //
    //   "u8"    1 byte, unsigned            -> i64   (the default)
    //   "i8"    1 byte, signed              -> i64
    //   "u16le" "u16be"  2 bytes, unsigned  -> i64
    //   "i16le" "i16be"  2 bytes, signed    -> i64
    //   "u32le" "u32be"  4 bytes, unsigned  -> i64
    //   "i32le" "i32be"  4 bytes, signed    -> i64
    //   "f32le" "f32be"  4 bytes, IEEE-754  -> f64
    //   "f64le" "f64be"  8 bytes, IEEE-754  -> f64
    //
    // Explicit byte order is the point: every image, audio and network format
    // specifies one, and the machine's is not it. "u16" and friends without a
    // suffix mean little-endian, which is what every platform Bantu builds for
    // uses natively.
    {
        struct Elem { int width; bool isSigned; bool isFloat; bool bigEndian; DType dt; };
        auto parseElem = [](const std::string& s, const char* who) -> Elem {
            // The u8 default is supplied by the CALL SITE when the argument is
            // absent or null. An explicitly-passed empty string is therefore a
            // caller that built the name and got it wrong, which is worth an
            // error rather than a silent u8.
            if (s.empty()) {
                throw std::runtime_error(std::string(who) + ": element type is empty. "
                    "Use u8 i8 u16 i16 u32 i32 i64 u64 f32 f64, optionally suffixed le or be, "
                    "or omit it for u8");
            }
            std::string n = s;
            bool big = false;
            if (n.size() > 2) {
                const std::string tail = n.substr(n.size() - 2);
                if (tail == "be") { big = true;  n = n.substr(0, n.size() - 2); }
                else if (tail == "le") {         n = n.substr(0, n.size() - 2); }
            }
            if (n == "u8"  || n == "byte")  return { 1, false, false, false, DType::I64 };
            if (n == "i8")                  return { 1, true,  false, false, DType::I64 };
            if (n == "u16")                 return { 2, false, false, big,   DType::I64 };
            if (n == "i16")                 return { 2, true,  false, big,   DType::I64 };
            if (n == "u32")                 return { 4, false, false, big,   DType::I64 };
            if (n == "i32")                 return { 4, true,  false, big,   DType::I64 };
            // i64/u64 exist because numba HAS an i64 dtype and could not
            // serialize it: nd_tobytes offered nothing wider than i32, so an
            // i64 array could only be written lossily. btorch's state_dict
            // format needs every dtype the array library has to survive a
            // round trip, so the gap is closed rather than worked around.
            if (n == "i64" || n == "long")  return { 8, true,  false, big,   DType::I64 };
            if (n == "u64")                 return { 8, false, false, big,   DType::I64 };
            if (n == "f32" || n == "float") return { 4, false, true,  big,   DType::F64 };
            if (n == "f64" || n == "double")return { 8, false, true,  big,   DType::F64 };
            throw std::runtime_error(std::string(who) + ": unknown element type '" + s +
                "'. Use u8 i8 u16 i16 u32 i32 i64 u64 f32 f64, optionally suffixed le or be");
        };

        define("nd_frombytes", [parseElem](std::vector<Value> a) -> Value {
            needArgs(a, 1, "nd_frombytes(src, elem?, shape?)");
            // A byte string costs one byte per byte; a byte-list is accepted
            // too, for callers that already hold one.
            std::string buf;
            if (a[0].isString()) {
                buf = a[0].stringVal;
            } else if (a[0].isList()) {
                buf.reserve(a[0].listVal.size());
                for (const auto& e : a[0].listVal) {
                    if (!e.isNumber()) {
                        throw std::runtime_error("nd_frombytes: a byte-list must hold numbers (got " +
                                                 e.toString() + ")");
                    }
                    buf.push_back((char)(unsigned char)((long long)std::llround(e.numberVal) & 0xFF));
                }
            } else {
                throw std::runtime_error("nd_frombytes: src must be a byte string or a byte-list (got " +
                                         a[0].toString() + ")");
            }

            const Elem el = parseElem(
                (a.size() > 1 && !a[1].isNull()) ? a[1].toString() : std::string("u8"),
                "nd_frombytes");

            const size_t nbytes = buf.size();
            if (nbytes % (size_t)el.width != 0) {
                throw std::runtime_error("nd_frombytes: " + std::to_string(nbytes) +
                    " bytes is not a whole number of " + std::to_string(el.width) +
                    "-byte elements");
            }
            const size_t count = nbytes / (size_t)el.width;

            std::vector<size_t> shape;
            if (a.size() > 2 && !a[2].isNull()) {
                shape = shapeFrom(a[2], "nd_frombytes");
                size_t want = 1;
                for (size_t d : shape) want = checkedMul(want, d, "nd_frombytes");
                if (want != count) {
                    throw std::runtime_error("nd_frombytes: that shape needs " +
                        std::to_string(want) + " elements but the buffer holds " +
                        std::to_string(count));
                }
            } else {
                shape.push_back(count);
            }

            auto out = makeArray(shape, el.dt, "nd_frombytes", false);
            const uint8_t* p = (const uint8_t*)buf.data();

            if (el.dt == DType::I64) {
                int64_t* d = static_cast<int64_t*>(out->buf->data);
                for (size_t i = 0; i < count; i++) {
                    const uint8_t* q = p + i * (size_t)el.width;
                    uint64_t raw = 0;
                    if (el.bigEndian) {
                        for (int k = 0; k < el.width; k++) raw = (raw << 8) | (uint64_t)q[k];
                    } else {
                        for (int k = el.width - 1; k >= 0; k--) raw = (raw << 8) | (uint64_t)q[k];
                    }
                    if (el.isSigned) {
                        // Sign-extend from `width` bytes without relying on
                        // implementation-defined narrowing.
                        const int bits = el.width * 8;
                        const uint64_t signBit = (uint64_t)1 << (bits - 1);
                        if (bits < 64 && (raw & signBit)) {
                            raw |= ~(((uint64_t)1 << bits) - 1);
                        }
                        d[i] = (int64_t)raw;
                    } else {
                        d[i] = (int64_t)raw;
                    }
                }
            } else {
                double* d = static_cast<double*>(out->buf->data);
                for (size_t i = 0; i < count; i++) {
                    const uint8_t* q = p + i * (size_t)el.width;
                    uint8_t tmp[8];
                    for (int k = 0; k < el.width; k++) {
                        tmp[k] = el.bigEndian ? q[el.width - 1 - k] : q[k];
                    }
                    if (el.width == 4) {
                        float f;
                        std::memcpy(&f, tmp, 4);
                        d[i] = (double)f;
                    } else {
                        double v;
                        std::memcpy(&v, tmp, 8);
                        d[i] = v;
                    }
                }
            }
            return wrap(out);
        });

        define("nd_tobytes", [parseElem](std::vector<Value> a) -> Value {
            needArgs(a, 1, "nd_tobytes(array, elem?)");
            auto x = asArray(a[0]);
            const Elem el = parseElem(
                (a.size() > 1 && !a[1].isNull()) ? a[1].toString() : std::string("u8"),
                "nd_tobytes");

            // Strided, flipped or transposed data is written in LOGICAL order,
            // so a view round-trips to what it looks like, not to its buffer.
            ArrayPtr src = x->isCContig() ? x : contiguousCopy(x, x->dtype);
            const size_t count = src->size();
            const size_t nbytes = checkedMul(count, (size_t)el.width, "nd_tobytes");

            std::string out;
            out.resize(nbytes);
            uint8_t* o = (uint8_t*)&out[0];

            for (size_t i = 0; i < count; i++) {
                uint8_t* q = o + i * (size_t)el.width;
                if (el.isFloat) {
                    const double v = getAsDouble(*src, src->offset + i);
                    uint8_t tmp[8];
                    if (el.width == 4) {
                        const float f = (float)v;
                        std::memcpy(tmp, &f, 4);
                    } else {
                        std::memcpy(tmp, &v, 8);
                    }
                    for (int k = 0; k < el.width; k++) {
                        q[k] = el.bigEndian ? tmp[el.width - 1 - k] : tmp[k];
                    }
                } else {
                    // Integer narrowing WRAPS, as a cast does in C and as
                    // NumPy's astype does -- it does not clamp. A caller that
                    // wants clamping calls nd_clip first, which is explicit and
                    // free; silent clamping here would hide a mode bug.
                    int64_t iv;
                    if (src->dtype == DType::I64) {
                        // Read the int64 DIRECTLY. This used to go through a
                        // double for every dtype, which is lossless only below
                        // 2^53 -- invisible while nothing wider than i32 could
                        // be written, and a silent corruption the moment an
                        // 8-byte integer element exists. Now one does.
                        iv = static_cast<const int64_t*>(src->buf->data)[src->offset + i];
                    } else {
                        const double v = getAsDouble(*src, src->offset + i);
                        if (std::isnan(v)) iv = 0;
                        else if (v >= 9.2e18) iv = INT64_MAX;
                        else if (v <= -9.2e18) iv = INT64_MIN;
                        else iv = (int64_t)std::llround(v);
                    }
                    uint64_t raw = (uint64_t)iv;
                    for (int k = 0; k < el.width; k++) {
                        const int shift = el.bigEndian ? (el.width - 1 - k) * 8 : k * 8;
                        q[k] = (uint8_t)((raw >> shift) & 0xFFu);
                    }
                }
            }
            return Value(out);
        });
    }

    // ── shape operations ─────────────────────────────────────────────────────

    // A view when the strides permit it, a copy otherwise. nd_is_view() tells
    // you which happened, and on a large array that is the difference between
    // zero bytes and tens of megabytes -- so it is worth being able to ask.
    define("nd_reshape", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_reshape(array, shape)");
        auto x = asArray(a[0]);

        // One -1 may be inferred, as in NumPy.
        std::vector<ptrdiff_t> want;
        if (a[1].isNumber()) want.push_back((ptrdiff_t)std::llround(a[1].numberVal));
        else if (a[1].isList()) {
            for (const Value& e : a[1].listVal) {
                if (!e.isNumber()) throw std::runtime_error("nd_reshape: shape entries must be numbers");
                want.push_back((ptrdiff_t)std::llround(e.numberVal));
            }
        } else throw std::runtime_error("nd_reshape: shape must be a number or a list of numbers");

        ptrdiff_t inferAt = -1;
        size_t known = 1;
        for (size_t d = 0; d < want.size(); d++) {
            if (want[d] == -1) {
                if (inferAt >= 0) throw std::runtime_error("nd_reshape: only one dimension may be -1");
                inferAt = (ptrdiff_t)d;
            } else if (want[d] < 0) {
                throw std::runtime_error("nd_reshape: a dimension cannot be negative (got " +
                                         std::to_string(want[d]) + ")");
            } else {
                known = checkedMul(known, (size_t)want[d], "nd_reshape");
            }
        }
        const size_t total = x->size();
        std::vector<size_t> shape;
        if (inferAt >= 0) {
            if (known == 0 || total % known != 0) {
                throw std::runtime_error("nd_reshape: cannot reshape " + std::to_string(total) +
                                         " elements into " + shapeStr(x->shape) + " -> the "
                                         "requested shape with -1 does not divide evenly");
            }
            for (size_t d = 0; d < want.size(); d++) {
                shape.push_back(d == (size_t)inferAt ? total / known : (size_t)want[d]);
            }
        } else {
            for (ptrdiff_t d : want) shape.push_back((size_t)d);
            if (shapeProduct(shape, "nd_reshape") != total) {
                throw std::runtime_error("nd_reshape: cannot reshape an array of shape " +
                                         shapeStr(x->shape) + " (" + std::to_string(total) +
                                         " elements) into " + shapeStr(shape));
            }
        }
        if (x->isCContig()) return wrap(makeView(x, shape, cStrides(shape), x->offset));
        // Non-contiguous: materialize, then the reshape is trivially a view of
        // the fresh buffer.
        auto c = contiguousCopy(x, x->dtype);
        c->shape   = shape;
        c->strides = cStrides(shape);
        return wrap(c);
    });

    define("nd_transpose", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_transpose(array, axes?)");
        auto x = asArray(a[0]);
        const size_t nd = x->ndim();
        std::vector<size_t> perm;
        if (a.size() > 1 && !a[1].isNull()) {
            if (!a[1].isList()) throw std::runtime_error("nd_transpose: axes must be a list");
            if (a[1].listVal.size() != nd) {
                throw std::runtime_error("nd_transpose: axes has " +
                    std::to_string(a[1].listVal.size()) + " entries for a " +
                    std::to_string(nd) + "-dimensional array");
            }
            std::vector<bool> seen(nd, false);
            for (const Value& e : a[1].listVal) {
                const size_t ax = normAxis(e.numberVal, nd);
                if (seen[ax]) throw std::runtime_error("nd_transpose: axis " +
                                                       std::to_string(ax) + " is repeated");
                seen[ax] = true;
                perm.push_back(ax);
            }
        } else {
            for (ptrdiff_t d = (ptrdiff_t)nd - 1; d >= 0; d--) perm.push_back((size_t)d);
        }
        std::vector<size_t>    shape(nd);
        std::vector<ptrdiff_t> st(nd);
        for (size_t d = 0; d < nd; d++) { shape[d] = x->shape[perm[d]]; st[d] = x->strides[perm[d]]; }
        return wrap(makeView(x, shape, st, x->offset));
    });
    define("nd_T", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_T(array)");
        auto x = asArray(a[0]);
        const size_t nd = x->ndim();
        std::vector<size_t>    shape(nd);
        std::vector<ptrdiff_t> st(nd);
        for (size_t d = 0; d < nd; d++) { shape[d] = x->shape[nd - 1 - d]; st[d] = x->strides[nd - 1 - d]; }
        return wrap(makeView(x, shape, st, x->offset));
    });

    define("nd_ravel", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_ravel(array)");
        auto x = asArray(a[0]);
        if (x->isCContig()) {
            return wrap(makeView(x, {x->size()}, {1}, x->offset));
        }
        auto c = contiguousCopy(x, x->dtype);
        c->shape = {c->size()}; c->strides = {1};
        return wrap(c);
    });
    define("nd_flatten", [](std::vector<Value> a) -> Value {   // always a copy
        needArgs(a, 1, "nd_flatten(array)");
        auto x = asArray(a[0]);
        auto c = contiguousCopy(x, x->dtype);
        c->shape = {c->size()}; c->strides = {1};
        return wrap(c);
    });

    define("nd_swapaxes", [](std::vector<Value> a) -> Value {
        needArgs(a, 3, "nd_swapaxes(array, i, j)");
        auto x = asArray(a[0]);
        const size_t i = normAxis(a[1].numberVal, x->ndim());
        const size_t j = normAxis(a[2].numberVal, x->ndim());
        auto shape = x->shape; auto st = x->strides;
        std::swap(shape[i], shape[j]); std::swap(st[i], st[j]);
        return wrap(makeView(x, shape, st, x->offset));
    });

    define("nd_moveaxis", [](std::vector<Value> a) -> Value {
        needArgs(a, 3, "nd_moveaxis(array, src, dst)");
        auto x = asArray(a[0]);
        const size_t nd = x->ndim();
        const size_t src = normAxis(a[1].numberVal, nd);
        const size_t dst = normAxis(a[2].numberVal, nd);
        std::vector<size_t> order;
        for (size_t d = 0; d < nd; d++) if (d != src) order.push_back(d);
        order.insert(order.begin() + (ptrdiff_t)dst, src);
        std::vector<size_t>    shape(nd);
        std::vector<ptrdiff_t> st(nd);
        for (size_t d = 0; d < nd; d++) { shape[d] = x->shape[order[d]]; st[d] = x->strides[order[d]]; }
        return wrap(makeView(x, shape, st, x->offset));
    });

    define("nd_expand_dims", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_expand_dims(array, axis)");
        auto x = asArray(a[0]);
        const size_t nd = x->ndim();
        ptrdiff_t ax = (ptrdiff_t)std::llround(a[1].numberVal);
        if (ax < 0) ax += (ptrdiff_t)nd + 1;
        if (ax < 0 || (size_t)ax > nd) {
            throw std::runtime_error("nd_expand_dims: axis " + a[1].toString() +
                " is out of range for a " + std::to_string(nd) + "-dimensional array");
        }
        auto shape = x->shape; auto st = x->strides;
        // Stride of the new length-1 axis is arbitrary; use the extent it would
        // have had so that a later reshape sees plausible strides.
        const ptrdiff_t newStride = ((size_t)ax < nd) ? st[(size_t)ax] * (ptrdiff_t)shape[(size_t)ax] : 1;
        shape.insert(shape.begin() + ax, 1);
        st.insert(st.begin() + ax, newStride);
        return wrap(makeView(x, shape, st, x->offset));
    });

    define("nd_squeeze", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_squeeze(array, axis?)");
        auto x = asArray(a[0]);
        std::vector<size_t>    shape;
        std::vector<ptrdiff_t> st;
        if (a.size() > 1 && !a[1].isNull()) {
            const size_t ax = normAxis(a[1].numberVal, x->ndim());
            if (x->shape[ax] != 1) {
                throw std::runtime_error("nd_squeeze: axis " + std::to_string(ax) + " has " +
                    std::to_string(x->shape[ax]) + " elements, so it cannot be squeezed");
            }
            for (size_t d = 0; d < x->ndim(); d++) {
                if (d == ax) continue;
                shape.push_back(x->shape[d]); st.push_back(x->strides[d]);
            }
        } else {
            for (size_t d = 0; d < x->ndim(); d++) {
                if (x->shape[d] == 1) continue;
                shape.push_back(x->shape[d]); st.push_back(x->strides[d]);
            }
        }
        return wrap(makeView(x, shape, st, x->offset));
    });

    // nd_flip(array, axis?) — a view with a NEGATIVE stride, which is exactly
    // why strides are signed.
    define("nd_flip", [](std::vector<Value> a) -> Value {
        needArgs(a, 1, "nd_flip(array, axis?)");
        auto x = asArray(a[0]);
        auto shape = x->shape; auto st = x->strides;
        ptrdiff_t off = (ptrdiff_t)x->offset;
        auto flipOne = [&](size_t d) {
            if (shape[d] == 0) return;
            off += st[d] * (ptrdiff_t)(shape[d] - 1);
            st[d] = -st[d];
        };
        if (a.size() > 1 && !a[1].isNull()) flipOne(normAxis(a[1].numberVal, x->ndim()));
        else for (size_t d = 0; d < x->ndim(); d++) flipOne(d);
        return wrap(makeView(x, shape, st, (size_t)off));
    });

    // nd_broadcast_to(array, shape) — a READ-ONLY view. A stretched axis gets a
    // stride of 0, so stepping along it re-reads the same element; that zero
    // stride IS broadcasting, and no data is copied. Writing through it would
    // hit one element repeatedly, so the result is not writable (N15).
    define("nd_broadcast_to", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_broadcast_to(array, shape)");
        auto x = asArray(a[0]);
        const std::vector<size_t> to = shapeFrom(a[1], "nd_broadcast_to");
        if (to.size() < x->ndim()) {
            throw std::runtime_error("nd_broadcast_to: cannot broadcast shape " +
                shapeStr(x->shape) + " to the smaller-rank " + shapeStr(to));
        }
        const size_t pad = to.size() - x->ndim();
        std::vector<ptrdiff_t> st(to.size(), 0);
        for (size_t i = 0; i < x->ndim(); i++) {
            const size_t from = x->shape[i];
            const size_t want = to[pad + i];
            if (from == want)      st[pad + i] = x->strides[i];
            else if (from == 1)    st[pad + i] = 0;          // stretched
            else {
                throw std::runtime_error("nd_broadcast_to: cannot broadcast shape " +
                    shapeStr(x->shape) + " to " + shapeStr(to) + " (axis " +
                    std::to_string(pad + i) + ": " + std::to_string(from) + " vs " +
                    std::to_string(want) + ")");
            }
        }
        auto v = makeView(x, to, st, x->offset, "nd_broadcast_to");
        v->writable = false;
        return wrap(v);
    });

    // nd_slice(array, specs) — one [start, stop, step] (or null for the whole
    // axis) per dimension. Always a view.
    define("nd_slice", [](std::vector<Value> a) -> Value {
        needArgs(a, 2, "nd_slice(array, [[start,stop,step], ...])");
        auto x = asArray(a[0]);
        if (!a[1].isList()) throw std::runtime_error("nd_slice: expected a list of specs");
        const std::vector<Value>& specs = a[1].listVal;
        if (specs.size() > x->ndim()) {
            throw std::runtime_error("nd_slice: " + std::to_string(specs.size()) +
                " specs for a " + std::to_string(x->ndim()) + "-dimensional array");
        }
        std::vector<size_t>    shape = x->shape;
        std::vector<ptrdiff_t> st    = x->strides;
        ptrdiff_t off = (ptrdiff_t)x->offset;

        for (size_t d = 0; d < specs.size(); d++) {
            if (specs[d].isNull()) continue;                 // the whole axis
            if (!specs[d].isList()) {
                throw std::runtime_error("nd_slice: spec " + std::to_string(d) +
                    " must be null or a list [start, stop, step]");
            }
            const std::vector<Value>& s = specs[d].listVal;
            const ptrdiff_t extent = (ptrdiff_t)x->shape[d];
            // Each of start/stop/step used to be read straight off .numberVal,
            // which is 0 for a list, a string or null -- so nd_slice silently
            // accepted [[1,2], null, null] as an index -- and then pushed
            // through llround, which is undefined outside long long's range.
            // sliceArg answers both: it is a number, and it is small enough that
            // the conversion and the later stride multiply are defined.
            auto sliceArg = [&](size_t i, ptrdiff_t dflt) -> ptrdiff_t {
                if (s.size() <= i || s[i].isNull()) return dflt;
                static const char* kPart[3] = {"start", "stop", "step"};
                if (!s[i].isNumber()) {
                    throw std::runtime_error(std::string("nd_slice: ") + kPart[i] + " on axis " +
                        std::to_string(d) + " must be a number (got " + s[i].toString() + ")");
                }
                const double v = s[i].numberVal;
                if (std::isnan(v) || std::isinf(v) || std::fabs(v) > 9007199254740992.0) {
                    throw std::runtime_error(std::string("nd_slice: ") + kPart[i] + " on axis " +
                        std::to_string(d) + " must be a finite whole number (got " +
                        s[i].toString() + ")");
                }
                return (ptrdiff_t)std::llround(v);
            };
            const ptrdiff_t step = sliceArg(2, 1);
            if (step == 0) throw std::runtime_error("nd_slice: step cannot be zero on axis " +
                                                    std::to_string(d));
            ptrdiff_t start, stop;
            if (step > 0) {
                start = sliceArg(0, 0);
                stop  = sliceArg(1, extent);
            } else {
                start = sliceArg(0, extent - 1);
                stop  = sliceArg(1, -1 - extent);
            }
            if (start < 0) start += extent;
            if (stop < 0 && !(step < 0 && stop == -1 - extent)) stop += extent;
            if (step < 0 && stop == -1 - extent) stop = -1;          // "all the way down"
            start = std::max<ptrdiff_t>(0, std::min(start, step > 0 ? extent : extent - 1));

            ptrdiff_t count;
            if (step > 0) {
                stop  = std::min(stop, extent);
                count = (stop > start) ? (stop - start + step - 1) / step : 0;
            } else {
                stop  = std::max<ptrdiff_t>(stop, -1);
                count = (start > stop) ? (start - stop + (-step) - 1) / (-step) : 0;
            }
            // Both of these are user-influenced products on a signed type, where
            // overflow is undefined rather than merely wrong. A step near -2^62
            // on a stride-8 axis was measured wrapping `st[d] * step` to 0,
            // producing a stride-0 axis on an array still marked writable.
            off += checkedMulSigned(start, st[d], "nd_slice");
            shape[d] = (size_t)count;
            st[d]    = checkedMulSigned(st[d], step, "nd_slice");
        }
        return wrap(makeView(x, shape, st, (size_t)off, "nd_slice"));
    });

    registerUfuncs(define);
    registerUfuncExtras(define);
    registerReductions(define);
    registerSorting(define);
    registerManip(define);
    registerLinalg(define);
    // The tree_ family. Its own file and its own prefix, but this translation
    // unit, because every kernel reads an NdArray's raw storage and this is the
    // one TU built at -O3 -- which the histogram loop is the reason for.
    tree::registerTreeBuiltins(define);
    quant::registerQuantBuiltins(define);   // qt_: quantized matmul + GGUF decoders
}

// A scalar, a nested list or an array all become an array, so `nd_add($a, 2)`
// works without the caller wrapping the 2 first. A number becomes a 0-d array,
// which broadcasts against anything.
Value toArrayValue(const Value& v, const char* what) {
    if (isArray(v)) return v;
    if (v.isNumber() || v.isBool()) {
        auto out = makeArray({}, v.isBool() ? DType::BOOL : DType::F64, what);
        setFromDouble(*out, 0, v.isBool() ? (v.boolVal ? 1.0 : 0.0) : v.numberVal);
        return wrap(out);
    }
    if (v.isList()) {
        std::vector<size_t> shape;
        inferShape(v, shape, 0);
        checkRectangular(v, shape, 0);
        bool allBool = true, allInt = true, any = false;
        inferDType(v, allBool, allInt, any);
        DType dt = DType::F64;
        if (any) dt = allBool ? DType::BOOL : (allInt ? DType::I64 : DType::F64);
        auto out = makeArray(shape, dt, what);
        size_t k = 0;
        fillNested(v, *out, k);
        return wrap(out);
    }
    throw std::runtime_error(std::string(what) +
        ": expected an array, a number or a list (got " + v.toString() + ")");
}

// ── the dispatch entry points evaluator.hpp calls ────────────────────────────
bool dispatchBinary(Op op, const Value& l, const Value& r, Value& out) {
    return dispatchBinaryImpl(op, l, r, out);
}
bool dispatchNegate(const Value& v, Value& out) { return dispatchNegateImpl(v, out); }
bool dispatchIndex(const Value& obj, const Value& idx, Value& out) {
    return dispatchIndexImpl(obj, idx, out);
}
bool dispatchIndexAssign(const Value& obj, const Value& idx, const Value& val) {
    return dispatchIndexAssignImpl(obj, idx, val);
}
bool dispatchMethod(const Value& obj, const std::string& name, Value& out) {
    return dispatchMethodImpl(obj, name, out);
}

// ── the arctic bridge ────────────────────────────────────────────────────────
Value borrowVector(void* data, size_t n, int dtype, std::shared_ptr<void> owner) {
    const DType dt = (dtype == BORROW_I64)  ? DType::I64
                   : (dtype == BORROW_BOOL) ? DType::BOOL
                                            : DType::F64;
    auto a = std::make_shared<NdArray>();
    a->dtype   = dt;
    a->shape   = { n };
    a->strides = { 1 };
    // The Buffer BORROWS: owned = false, so its destructor frees nothing, and
    // keepalive holds the real owner for as long as any view survives.
    a->buf = std::make_shared<Buffer>(data, checkedMul(n, itemsize(dt), "borrow"),
                                      std::move(owner));
    a->writable = false;
    return wrap(a);
}

bool exportVector(const Value& v, std::vector<double>& out, int& dtype) {
    if (!isArray(v)) return false;
    ArrayPtr x = asArray(v);
    if (x->ndim() != 1) return false;
    dtype = (x->dtype == DType::I64)  ? BORROW_I64
          : (x->dtype == DType::BOOL) ? BORROW_BOOL
                                      : BORROW_F64;
    out.clear();
    out.reserve(x->size());
    const NdArray& X = *x;
    forEachIndex(X, [&](size_t o, size_t) { out.push_back(getAsDouble(X, o)); });
    return true;
}

Value buildMatrix(const std::vector<std::vector<double>>& columns) {
    const size_t ncols = columns.size();
    const size_t rows  = ncols ? columns[0].size() : 0;
    ArrayPtr out = makeArray({ ncols, rows }, DType::F64, "nd_from_frame");
    double* p = static_cast<double*>(out->buf->data);
    for (size_t j = 0; j < ncols; j++) {
        if (!columns[j].empty())
            std::memcpy(p + j * rows, columns[j].data(), rows * sizeof(double));
    }
    // Transposed into (rows, columns), the orientation every linear-algebra
    // routine expects. A view, so the transpose itself costs nothing.
    return wrap(makeView(out, { rows, ncols }, { 1, (ptrdiff_t)rows }, 0, "nd_from_frame"));
}

} // namespace numba
