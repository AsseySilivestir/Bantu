#pragma once
/**
 * Bantu Language - Core Type Definitions
 * High-performance C++ interpreter with native types
 */

#include "platform_compat.hpp"
#include <string>
#include <variant>
#include <memory>
#include <vector>
#include <unordered_map>
#include <stdexcept>
#include "ordered_map.hpp"
#include <functional>
#include <iostream>
#include <sstream>
#include <cmath>
#include <exception>
#include <algorithm>

// ============================================================
// VALUE TYPE
// ============================================================

class BantuFunction;
class ClassInstance;
class ClassDefinition;

class Value;

// ObjectMap is the canonical map type used to back Value's "object" form.
// It is also used as a local-variable type throughout the codebase
// (where Value is already complete, so the instantiation is legal).
//
// IMPORTANT (Ubuntu 22.04 / GCC 11 compatibility):
//   `std::unordered_map<std::string, Value>` CANNOT be a non-static data
//   member of `Value` itself, because Value is incomplete inside its own
//   class body and unordered_map requires its value type to be complete
//   (it instantiates `std::pair<const std::string, Value>` which stores
//   Value by value). GCC 14 (libstdc++ 14) tolerates this; GCC 11
//   (libstdc++ 11, Ubuntu 22.04) does not — it fails with
//       error: 'std::pair<_T1, _T2>::second' has incomplete type
//   See https://gcc.gnu.org/bugzilla/show_bug.cgi?id=90893 for background.
//
//   Fix: store the map behind a `std::shared_ptr<ObjectMap>`. shared_ptr<T>
//   is specifically designed to allow incomplete T (used in pimpl patterns),
//   so the member declaration compiles even while Value is incomplete.
//   The map is only instantiated lazily, by which time Value is complete.
// Insertion-ordered, and therefore the SAME order on every platform. It used
// to be std::unordered_map, which iterated in hash order -- different between
// libc++ and libstdc++, so json.stringify() key order, CSV column order and
// arctic DataFrame columns all silently depended on the OS. See ordered_map.hpp.
using ObjectMap = BantuOrderedMap<Value>;
using NativeFn = std::function<Value(std::vector<Value>)>;

// ── NATIVE_HANDLE rendering ──────────────────────────────────────────────────
// A NATIVE_HANDLE used to stringify to "<column>", so print($col) told you the
// type and nothing else -- which made an opaque handle genuinely hard to work
// with, since there was no way to look at the data without materializing it to
// a list first. A native layer registers a renderer for the tag it owns and
// print() shows the value.
//
// Keyed by tag, so types.hpp needs to know nothing about what any tag means.
// A plain function pointer (not std::function) keeps this header free of
// per-tag state and makes the registry trivially constant after startup.
using HandleReprFn = std::string (*)(const std::shared_ptr<void>&);

inline std::unordered_map<std::string, HandleReprFn>& handleReprRegistry() {
    static std::unordered_map<std::string, HandleReprFn> r;
    return r;
}
inline void registerHandleRepr(const std::string& tag, HandleReprFn fn) {
    handleReprRegistry()[tag] = fn;
}

// len() of a native handle, by the same mechanism and for the same reason.
// Before this, len() answered 0 for any handle -- so `while ($i < len($a))`
// over an ndarray or a column silently never ran. The owning layer knows what
// "length" means for its type (an ndarray's first axis, a column's rows); a
// renderer returning a negative number means "this handle has no length" and
// len() raises rather than inventing one.
using HandleLenFn = long long (*)(const std::shared_ptr<void>&);

inline std::unordered_map<std::string, HandleLenFn>& handleLenRegistry() {
    static std::unordered_map<std::string, HandleLenFn> r;
    return r;
}
inline void registerHandleLen(const std::string& tag, HandleLenFn fn) {
    handleLenRegistry()[tag] = fn;
}

class Value {
public:
    enum Type { NUMBER, STRING, BOOL, NULL_VAL, FUNCTION, CLASS_INSTANCE, CLASS_DEF, OBJECT, NATIVE_FN, LIST,
                // An opaque native object (e.g. an arctic Column) owned by a
                // shared_ptr so C++ RAII frees it when the last Bantu reference
                // drops — no manual free, no leak. `stringVal` doubles as the
                // type tag (e.g. "column"); `handle` holds the object.
                NATIVE_HANDLE };

    Type type;

    double numberVal = 0;
    std::string stringVal;
    bool boolVal = false;
    BantuFunction* functionVal = nullptr;
    std::shared_ptr<BantuFunction> functionPtr;
    ClassInstance* classInstanceVal = nullptr;
    // Owning handle for CLASS_INSTANCE, exactly as functionPtr is for
    // FUNCTION. Before this existed, instantiateClass did a bare
    // `new ClassInstance(...)` that nothing ever deleted, so EVERY object a
    // Bantu program created leaked for the life of the process — measured at
    // ~300 bytes each, and ~45 KB per bplot figure. A server creating objects
    // per request grew without bound.
    //
    // shared_ptr<ClassInstance> needs ClassInstance only DECLARED here, not
    // complete: the deleter is type-erased when the shared_ptr is constructed
    // (in instantiateClass, where class.hpp is included). This is the same
    // reasoning that already applies to objectVal below.
    std::shared_ptr<ClassInstance> classInstancePtr;
    ClassDefinition* classDefVal = nullptr;
    // Object form — shared_ptr so the unordered_map instantiation is
    // deferred until Value is complete. Left null for non-OBJECT values;
    // all access sites already gate on `isObject()` before dereferencing.
    std::shared_ptr<ObjectMap> objectVal;
    std::vector<Value> listVal;
    std::function<Value(std::vector<Value>)> nativeFn;
    // Opaque native object for NATIVE_HANDLE values (the type tag lives in
    // stringVal). shared_ptr<void> gives automatic, refcounted lifetime.
    std::shared_ptr<void> handle;

    Value() : type(NULL_VAL) {}
    explicit Value(double n) : type(NUMBER), numberVal(n) {}
    explicit Value(const std::string& s) : type(STRING), stringVal(s) {}
    explicit Value(bool b) : type(BOOL), boolVal(b) {}
    explicit Value(std::nullptr_t) : type(NULL_VAL) {}
    explicit Value(BantuFunction* fn) : type(FUNCTION), functionVal(fn) {}
    explicit Value(std::shared_ptr<BantuFunction> fn) : type(FUNCTION), functionVal(fn.get()), functionPtr(std::move(fn)) {}
    // There is deliberately NO Value(ClassInstance*) constructor. One existed
    // while instances were raw pointers; it has no call sites, and keeping it
    // would leave a way to build a CLASS_INSTANCE Value that owns nothing and
    // dangles the moment the real owner drops. The cycle collector also reads
    // classInstancePtr to decide whether a Value holds a reference at all
    // (gc_collect.hpp), so a non-owning instance Value would be invisible to it.
    explicit Value(std::shared_ptr<ClassInstance> ci)
        : type(CLASS_INSTANCE), classInstanceVal(ci.get()), classInstancePtr(std::move(ci)) {}
    explicit Value(ClassDefinition* cd) : type(CLASS_DEF), classDefVal(cd) {}
    // ObjectMap is taken by const-ref (NOT by value) to avoid requiring
    // `ObjectMap` to be complete at the parameter declaration site —
    // parameter declarations are NOT complete-class contexts per
    // [class.mem]/6, so a by-value ObjectMap parameter would fail to
    // compile on GCC 11 (libstdc++ 11) for the same reason as the data
    // member above. A const reference only requires ObjectMap to be
    // declared, not complete.
    explicit Value(const ObjectMap& obj) : type(OBJECT), objectVal(std::make_shared<ObjectMap>(obj)) {}
    // Adopt an existing map instead of copying it, so several Values can refer
    // to the SAME object. The constructor above always copies, which is right
    // for ordinary dict literals but wrong wherever an object has to hand out
    // references to itself -- sua's $res, whose methods return $res so calls
    // chain, is the case that needs it. A named factory rather than another
    // constructor because a shared_ptr overload would be ambiguous against the
    // NATIVE_HANDLE pair below.
    static Value objectRef(std::shared_ptr<ObjectMap> m) {
        Value v;
        v.type = OBJECT;
        v.objectVal = std::move(m);
        return v;
    }

    explicit Value(std::vector<Value> lst) : type(LIST), listVal(std::move(lst)) {}
    explicit Value(NativeFn fn) : type(NATIVE_FN), nativeFn(std::move(fn)) {}
    // NATIVE_HANDLE: wrap an opaque native object with a type tag. The two-arg
    // signature keeps it unambiguous from the constructors above.
    Value(std::shared_ptr<void> h, const std::string& tag)
        : type(NATIVE_HANDLE), stringVal(tag), handle(std::move(h)) {}

    bool isNumber() const { return type == NUMBER; }
    bool isString() const { return type == STRING; }
    bool isBool() const { return type == BOOL; }
    bool isNull() const { return type == NULL_VAL; }
    bool isFunction() const { return type == FUNCTION || type == NATIVE_FN; }
    bool isClassInstance() const { return type == CLASS_INSTANCE; }
    bool isClassDef() const { return type == CLASS_DEF; }
    bool isObject() const { return type == OBJECT; }
    bool isList() const { return type == LIST; }
    bool isNativeFn() const { return type == NATIVE_FN; }
    bool isNativeHandle() const { return type == NATIVE_HANDLE; }
    // The type tag of a NATIVE_HANDLE (e.g. "column"); empty otherwise.
    const std::string& handleTag() const { return stringVal; }

    bool isTruthy() const {
        switch (type) {
            case NUMBER: return numberVal != 0;
            case STRING: return !stringVal.empty();
            case BOOL: return boolVal;
            case NULL_VAL: return false;
            case FUNCTION: case NATIVE_FN: return true;
            case CLASS_INSTANCE: case CLASS_DEF: return true;
            case OBJECT: return objectVal && !objectVal->empty();
            case LIST: return !listVal.empty();
            case NATIVE_HANDLE: return (bool)handle;   // a live handle is truthy
        }
        return false;
    }

    std::string toString() const {
        switch (type) {
            case NUMBER: {
                // Integral doubles print without a fractional part -- but only when
                // they actually FIT in a long long. Converting a floating-point value
                // outside the destination integer range is undefined behaviour
                // (ISO C++ [conv.fpint]), and on x86-64 and ARM64 it saturates to
                // INT64_MIN, so str(1e21) used to print "-9223372036854775808".
                // 9.2e18 is safely below 2^63 (9.223372036854775808e18); past it we
                // fall through to the stream, which prints 1e+21 correctly.
                if (numberVal == std::floor(numberVal) && !std::isinf(numberVal) &&
                    std::fabs(numberVal) < 9.2e18) {
                    return std::to_string((long long)numberVal);
                }
                std::ostringstream oss;
                oss << numberVal;
                return oss.str();
            }
            case STRING: return stringVal;
            case BOOL: return boolVal ? "true" : "false";
            case NULL_VAL: return "null";
            case FUNCTION: return "<function>";
            case NATIVE_FN: return "<native function>";
            case CLASS_INSTANCE: return "<instance>";
            case CLASS_DEF: return "<class>";
            case OBJECT: {
                std::ostringstream oss;
                oss << "{";
                bool first = true;
                if (objectVal) {
                    for (const auto& [k, v] : *objectVal) {
                        if (!first) oss << ", ";
                        first = false;
                        oss << k << ": " << v.toString();
                    }
                }
                oss << "}";
                return oss.str();
            }
            case LIST: {
                std::ostringstream oss;
                oss << "[";
                for (size_t i = 0; i < listVal.size(); i++) {
                    if (i > 0) oss << ", ";
                    oss << listVal[i].toString();
                }
                oss << "]";
                return oss.str();
            }
            case NATIVE_HANDLE: {
                // Render through the owning layer's renderer when one is
                // registered; fall back to the tag so an unregistered handle
                // still prints something honest rather than nothing.
                if (handle) {
                    const auto& reg = handleReprRegistry();
                    auto it = reg.find(stringVal);
                    if (it != reg.end() && it->second) return it->second(handle);
                }
                return "<" + stringVal + ">";   // e.g. "<column>"
            }
        }
        return "null";
    }

    // Structural equality for lists and dicts, identity for everything that
    // cannot meaningfully be compared by value.
    //
    // These used to fall through to `default: return false`, so `==` on a list
    // or a dict was ALWAYS false -- including `$a == $a`, a variable compared
    // with itself. Any program checking whether two lists matched silently got
    // the wrong answer, and `!=` was correspondingly always true. Nothing can
    // depend on that, which is why it is fixed rather than preserved.
    //
    // `depth` guards against a structure that contains itself ($a.push($a)),
    // which would otherwise recurse until the stack ran out. At the limit the
    // comparison gives up and says "not equal": arbitrary, but terminating, and
    // it cannot be reached by data of any sane shape.
    bool equals(const Value& other, int depth = 0) const {
        if (type != other.type) {
            if (type == NUMBER && other.type == BOOL) return (numberVal != 0) == other.boolVal;
            if (type == BOOL && other.type == NUMBER) return boolVal == (other.numberVal != 0);
            return false;
        }
        if (depth > 64) return false;
        switch (type) {
            case NUMBER: return numberVal == other.numberVal;
            case STRING: return stringVal == other.stringVal;
            case BOOL: return boolVal == other.boolVal;
            case NULL_VAL: return true;
            case NATIVE_HANDLE: return handle == other.handle;   // identity
            case LIST: {
                if (listVal.size() != other.listVal.size()) return false;
                for (size_t i = 0; i < listVal.size(); i++)
                    if (!listVal[i].equals(other.listVal[i], depth + 1)) return false;
                return true;
            }
            case OBJECT: {
                if (objectVal == other.objectVal) return true;      // the same map
                if (!objectVal || !other.objectVal) return false;
                if (objectVal->size() != other.objectVal->size()) return false;
                // Compared by key, not by position: two dicts with the same
                // entries are equal whatever order they were built in, even
                // though iteration order is now insertion order.
                for (const auto& kv : *objectVal) {
                    auto it = other.objectVal->find(kv.first);
                    if (it == other.objectVal->end()) return false;
                    if (!kv.second.equals(it->second, depth + 1)) return false;
                }
                return true;
            }
            // Identity: two separately-defined functions with identical bodies
            // are not the same function, and an instance is equal only to
            // itself unless the language grows a way to say otherwise.
            case FUNCTION:       return functionVal == other.functionVal;
            case CLASS_INSTANCE: return classInstanceVal == other.classInstanceVal;
            case CLASS_DEF:      return classDefVal == other.classDefVal;
            case NATIVE_FN:      return false;   // closures have no identity to compare
        }
        return false;
    }
};

// ============================================================
// TOKEN TYPE
// ============================================================

// Windows headers (pulled in via <curl/curl.h> → <winsock2.h> → <windows.h>)
// define macros named CONST, DELETE, TRUE, FALSE that clash with the
// BantuTokenType enum values below. Undefine them so the enum compiles.
#ifdef CONST
#undef CONST
#endif
#ifdef DELETE
#undef DELETE
#endif
#ifdef TRUE
#undef TRUE
#endif
#ifdef FALSE
#undef FALSE
#endif
// IN is a Windows SAL annotation macro
#ifdef IN
#undef IN
#endif

enum class BantuTokenType {
    // Literals
    NUMBER, STRING, TRUE, FALSE, NULL_T,
    // Identifiers
    IDENTIFIER, DECLARATOR,
    // Operators
    PLUS, MINUS, MULTIPLY, DIVIDE, MODULO,
    EQUALS, GREATERTHAN, LESSTHAN,
    GREATERTHANEQUAL, LESSTHANEQUAL,
    EQUALTO, NOTEQUALTO,
    AND, OR, NOT, FATARROW,
    PLUS_EQUALS, MINUS_EQUALS, MULTIPLY_EQUALS, DIVIDE_EQUALS,
    INCREMENT, DECREMENT,
    // Delimiters
    LPAREN, RPAREN, LBRACE, RBRACE, LBRACKET, RBRACKET,
    BAR, PIPE, COMMA, SEMICOLON, DOT, COLON,
    // Keywords
    IF, ELSE, WHILE, FOR, EACH, IN,
    DEF, RETURN,
    PRINT, READ, DB, FETCH, AWAIT,
    CONST, PRIVATE, PUBLIC, FROM,
    TRY, CATCH, THROW,
    BREAK, CONTINUE, SWITCH, CASE, DEFAULT,
    NEW, CREATE, DELETE, UPDATE, CALC,
    CLASS, EXTENDS, IMPLEMENTS, SUPER,
    IMPORT, EXPORT,
    // v1.2.1: module include
    INCLUDE,
    TYPE_NUMBER, TYPE_STRING, TYPE_BOOL, TYPE_LIST, TYPE_DICT, TYPE_ANY, TYPE_FUNC,
    // Real-Time (sua framework)
    CHANNEL, SIGNAL, STUN, STREAM, BROADCAST, RELAY,
    CONNECT, PEER, ICE, CANDIDATE, ROOM, OFFER, ANSWER,
    // Special
    UNRECOGNIZED,
    END_OF_FILE
};

struct Token {
    BantuTokenType type;
    std::string value;
    int line;
    int col;

    Token() : type(BantuTokenType::UNRECOGNIZED), line(0), col(0) {}
    Token(BantuTokenType t, std::string v, int l, int c) : type(t), value(std::move(v)), line(l), col(c) {}
};

// ============================================================
// EXCEPTIONS (real, catchable error propagation)
// ============================================================
//
// Bantu control flow uses two families of C++ exceptions:
//   * BantuError  — a runtime/syntax/type error. Derives from std::exception
//                   so `try { } catch ($e) { }` (evalTryCatch) can catch it and
//                   the top-level/parser can recover instead of looping.
//   * BantuThrow  — a value thrown by a Bantu `throw <expr>;` statement. Carries
//                   the thrown Value so the catch block receives it verbatim.
// (return, break and continue are not exceptions at all -- they are a pending
//  signal in the Evaluator; see docs/control-flow-architecture.md. The legacy
//  BreakSignal/ContinueSignal are deliberately NOT std::exception, so they pass
//  through try/catch untouched.)

// A structured, position-carrying error. `what()` returns a formatted message.
struct BantuError : std::exception {
    std::string message;   // human-readable text
    std::string typeName;  // e.g. "RUNTIME ERROR", "SYNTAX ERROR"
    int line = 0;
    int col = 0;
    std::string full;      // cached "[TYPE] message (line L, col C)"

    BantuError(std::string msg, std::string type, int l = 0, int c = 0)
        : message(std::move(msg)), typeName(std::move(type)), line(l), col(c) {
        full = "[" + typeName + "] " + message;
        if (line && col) full += " (line " + std::to_string(line) + ", col " + std::to_string(col) + ")";
    }
    const char* what() const noexcept override { return full.c_str(); }
};

// A value thrown by a Bantu `throw` statement.
struct BantuThrow : std::exception {
    Value value;
    std::string rendered;
    explicit BantuThrow(Value v) : value(std::move(v)) { rendered = value.toString(); }
    const char* what() const noexcept override { return rendered.c_str(); }
};

// ============================================================
// ERROR HANDLER
// ============================================================

class ErrorHandler {
public:
    enum ErrorType {
        SYNTAX_ERROR, RUNTIME_ERROR, TYPE_ERROR,
        REFERENCE_ERROR, FILE_ERROR, NETWORK_ERROR
    };

    static std::string errorTypeName(ErrorType t) {
        switch (t) {
            case SYNTAX_ERROR:    return "SYNTAX ERROR";
            case RUNTIME_ERROR:   return "RUNTIME ERROR";
            case TYPE_ERROR:      return "TYPE ERROR";
            case REFERENCE_ERROR: return "REFERENCE ERROR";
            case FILE_ERROR:      return "FILE ERROR";
            case NETWORK_ERROR:   return "NETWORK ERROR";
        }
        return "ERROR";
    }

    // Raise a Bantu error. As of v1.3.0 this THROWS a catchable BantuError
    // instead of merely printing — the linchpin that makes try/catch work and
    // stops the parser from looping on a stuck token. Uncaught errors are
    // reported by the top-level handler in evaluator.hpp / main.cpp.
    [[noreturn]] static void throwError(const std::string& msg, int line = 0, int col = 0, ErrorType etype = RUNTIME_ERROR) {
        throw BantuError(msg, errorTypeName(etype), line, col);
    }

    static void throwSyntaxError(const std::string& msg, int line = 0, int col = 0) {
        throwError(msg, line, col, SYNTAX_ERROR);
    }

    static void throwRuntimeError(const std::string& msg, int line = 0, int col = 0) {
        throwError(msg, line, col, RUNTIME_ERROR);
    }

    static void throwTypeError(const std::string& msg, int line = 0, int col = 0) {
        throwError(msg, line, col, TYPE_ERROR);
    }

    static void throwReferenceError(const std::string& msg, int line = 0, int col = 0) {
        throwError(msg, line, col, REFERENCE_ERROR);
    }

    // The message for an unbound name, with one piece of added diagnosis.
    //
    // A name that LOOKS like a native builtin but is not bound is almost never
    // a typo. It is a `bantu` binary OLDER than the code it is running: the
    // library was written against a kernel this interpreter does not have. That
    // mistake has been made repeatedly -- a missing `nd_*` is the single most
    // common confusing failure in this tree -- and the bare text "Undefined
    // variable: nd_index_add" gives the reader nothing to go on.
    //
    // So the prefix is recognised and the error says where to look. The list is
    // of PREFIXES, not names, on purpose: a new kernel in an existing family is
    // covered the day it is written, with nothing to keep in sync.
    static std::string undefinedName(const std::string& name) {
        static const char* kNativeFamilies[][2] = {
            { "nd_",       "numba (arrays)"         },
            { "col_",      "arctic (columns)"       },
            { "bp_",       "bplot / raster"         },
            { "aead_",     "crypto (AEAD)"          },
            { "sodium_",   "crypto (libsodium)"     },
            { "pwhash_",   "crypto (argon2id)"      },
            { "b64url_",   "crypto (base64url)"     },
            { "ct_",       "crypto (constant time)" },
            { "webpush_",  "Web Push"               },
            { "gc_",       "the collector"          },
            { "tree_",     "bkit (decision trees)"  },
            { "qt_",       "btext (quantized weights)" },
        };
        std::string msg = "Undefined variable: " + name;
        for (const auto& fam : kNativeFamilies) {
            if (name.rfind(fam[0], 0) != 0) continue;
            msg += "\n         '" + name + "' is in the " + fam[1] + " native family ('"
                 + fam[0] + "*'), so an unbound one usually means this bantu binary is "
                 "OLDER than the code it is running -- not that the name is wrong.";
            msg += "\n         Run 'bantu doctor': it compares this binary with the one "
                   "on your PATH and says which is stale.";
            break;
        }
        return msg;
    }
};

class Log {
public:
    std::vector<Value> values;
    void add(const Value& v) { values.push_back(v); }
    void clear() { values.clear(); }
};

extern Log globalLog;
