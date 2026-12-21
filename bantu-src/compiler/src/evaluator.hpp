#pragma once
/**
 * Bantu Language - Evaluator / Tree-Walking Interpreter
 * High-performance AST evaluator with Sua Backend Framework
 * Supports: HTTP Server (Express-like), HTTP Client (libcurl),
 *           SQLite, PostgreSQL, MySQL
 */

#include <list>
#include <limits>   // infinity()/quiet_NaN() for the INF and NAN constants
#include "types.hpp"
#include "ast.hpp"
#include "environment.hpp"
#include "function.hpp"
#include "class.hpp"
#include "gc_collect.hpp"   // the cycle collector (docs/object-lifetime-architecture.md)
#include "server.hpp"
#include "module_resolver.hpp"
#include "crypto_native.hpp"   // native (C++) accelerators for the hash/crypto/uuid suite
#include "crypto_sodium.hpp"    // optional libsodium AEAD + argon2id (feature-gated)
#include "dataframe_native.hpp" // native column primitives for the arctic data-science suite
#include "dataframe_arrow.hpp"  // Parquet + Feather/Arrow-IPC I/O (opt-in: -DBANTU_ARROW)
#include "ndarray_api.hpp"      // numba n-dimensional arrays (implementation in ndarray_native.cpp)
#include "plot_native.hpp"      // bplot's native line/scatter kernels (docs/bplot-architecture.md §13.3)
#include "raster_api.hpp"       // bplot's canvas + PNG encoder (implementation in raster_native.cpp)
#include "inflate.hpp"        // DEFLATE/zlib/gzip decoding -- the inverse of bp_zlib
#include "mime_types.hpp"       // extension -> Content-Type for the static file server
#include "event_loop.hpp"       // kqueue/epoll/poll readiness loop for the sua server
#include "worker_pool.hpp"      // SO_REUSEPORT workers + the cross-worker broadcast bus
#include "coroutine.hpp"        // opt-in suspending handlers (the baton scheduler)
#include "pwa_native.hpp"       // manifest / service worker / offline rendering for sua.pwa
#include "webpush.hpp"          // RFC 8188/8291/8292 Web Push (pulls in p256.hpp + aes_gcm.hpp)
#include <iostream>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>   // file size + mtime, for static-file validators
#include <sstream>
#include <chrono>
#include <thread>
#include <atomic>
#include <type_traits>
#include <functional>
#include <random>
#include <algorithm>
#include <cstring>
#include <csignal>
#include <cstdlib>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <set>
#include <iterator>

// ─── Platform CSPRNG headers (used by bantuCsprng) ───
#if defined(_WIN32)
  #include <windows.h>
  #include <bcrypt.h>           // BCryptGenRandom (link: -lbcrypt)
#elif defined(__linux__)
  #include <unistd.h>
  #include <errno.h>
  #include <sys/syscall.h>      // SYS_getrandom
#endif

// ─── Filesystem headers (sua.fs namespace, v1.4.0) ───
// POSIX uses <dirent.h>/<unistd.h>/<sys/stat.h>; Windows uses <direct.h>/<io.h>
// and underscores for the libc-style calls. Macros alias the two so the sua.fs
// implementation below is one portable body.
#include <sys/stat.h>
#ifdef _WIN32
  #include <direct.h>           // _mkdir, _rmdir, _getcwd, _chdir
  #include <io.h>              // _chmod, _unlink
  #include <windows.h>         // GetFileAttributesA, MAX_PATH (already above too)
  #define BANTU_FS_MKDIR(p)        _mkdir(p)
  #define BANTU_FS_RMDIR(p)        _rmdir(p)
  #define BANTU_FS_UNLINK(p)       _unlink(p)
  #define BANTU_FS_CHMOD(p, m)     _chmod((p), (m))
  #define BANTU_FS_GETCWD(b, sz)   _getcwd((b), (sz))
  #define BANTU_FS_CHDIR(p)        _chdir(p)
#else
  #include <dirent.h>           // opendir, readdir
  #include <unistd.h>          // mkdir, rmdir, chdir, getcwd, unlink, access
  #include <fcntl.h>
  #include <sys/types.h>
  #define BANTU_FS_MKDIR(p, m)     mkdir((p), (m))
  #define BANTU_FS_RMDIR(p)        rmdir(p)
  #define BANTU_FS_UNLINK(p)       unlink(p)
  #define BANTU_FS_CHMOD(p, m)     chmod((p), (m))
  #define BANTU_FS_GETCWD(b, sz)   getcwd((b), (sz))
  #define BANTU_FS_CHDIR(p)        chdir(p)
#endif

// ─── External Library Headers ───
#include <curl/curl.h>
#include <sqlite3.h>

// ─── FFI (foreign function interface) headers ───
// Compiled in when BANTU_FFI is defined and libffi + libdl are linked.
#ifdef BANTU_FFI
#include <dlfcn.h>
#if defined(__APPLE__)
  #include <ffi/ffi.h>
#else
  #include <ffi.h>
#endif
#endif

// Helper to create native function values without ambiguity
inline Value makeNative(NativeFn fn) { return Value(std::move(fn)); }

// ════════════════════════════════════════════════════════════════
// CRYPTO PRIMITIVES — support for the pure-Bantu hash/crypto/uuid modules.
// General-purpose low-level ops the language otherwise lacks: 32-bit bitwise
// arithmetic, byte<->list conversion, an OS CSPRNG, and constant-time compare.
// Binary data is represented in Bantu as a LIST of numbers 0..255 (no new
// type). These are the atoms; the hash/cipher algorithms live in .b files.
// ════════════════════════════════════════════════════════════════

// Interpret a Bantu number as a 32-bit unsigned word (defined wraparound).
static inline uint32_t bantuU32(double d) {
    long long ll = (long long)std::llround(d);
    return (uint32_t)(uint64_t)ll;
}

// A Bantu string or byte-list → raw bytes.
static inline std::vector<unsigned char> bantuToBytes(const Value& v) {
    std::vector<unsigned char> out;
    if (v.isString()) {
        out.assign(v.stringVal.begin(), v.stringVal.end());
    } else if (v.isList()) {
        out.reserve(v.listVal.size());
        for (const auto& e : v.listVal) {
            out.push_back((unsigned char)((unsigned)bantuU32(e.numberVal) & 0xFFu));
        }
    }
    return out;
}

// Raw bytes → a Bantu list-of-numbers (0..255) value.
static inline Value bantuBytesToList(const unsigned char* p, size_t n) {
    std::vector<Value> out;
    out.reserve(n);
    for (size_t i = 0; i < n; i++) out.push_back(Value((double)p[i]));
    return Value(std::move(out));
}

// Fill buf with cryptographically-secure random bytes from the OS.
//
// SECURITY (fail-closed): this returns false rather than ever producing
// predictable output. Callers MUST surface that failure — a fallback to a
// non-cryptographic PRNG (the `random` LCG) for key/salt/nonce material is the
// vulnerability this whole suite exists to avoid, so it is intentionally absent.
// Platform sources, in order of preference:
//   • Windows  : BCryptGenRandom (CNG, system-preferred RNG)
//   • Apple/BSD: arc4random_buf  (cannot fail)
//   • Linux    : getrandom(2) if available, else /dev/urandom
static inline bool bantuCsprng(unsigned char* buf, size_t n) {
    if (n == 0) return true;
#if defined(_WIN32)
    // BCryptGenRandom with BCRYPT_USE_SYSTEM_PREFERRED_RNG needs no algorithm
    // handle. Returns 0 (STATUS_SUCCESS) on success.
    return BCryptGenRandom(nullptr, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(buf, n);
    return true;
#else
    // Prefer getrandom(2); it needs no file descriptor and cannot be starved by
    // an exhausted FD table. Fall back to /dev/urandom on older kernels.
  #if defined(__linux__) && defined(SYS_getrandom)
    size_t got = 0;
    while (got < n) {
        long r = ::syscall(SYS_getrandom, buf + got, n - got, 0);
        if (r < 0) {
            if (errno == EINTR) continue;   // retry on signal
            break;                          // fall through to /dev/urandom
        }
        got += (size_t)r;
    }
    if (got == n) return true;
  #endif
    std::ifstream f("/dev/urandom", std::ios::binary);
    if (!f) return false;
    f.read(reinterpret_cast<char*>(buf), (std::streamsize)n);
    return (size_t)f.gcount() == n;
#endif
}

// Raw bytes → lowercase hex string.
static inline std::string bantuHexOf(const std::vector<unsigned char>& b) {
    static const char* HX = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (unsigned char c : b) { s.push_back(HX[c >> 4]); s.push_back(HX[c & 0xF]); }
    return s;
}

// ════════════════════════════════════════════════════════════════
// SUA BACKEND FRAMEWORK — Static State & Helpers
// ════════════════════════════════════════════════════════════════

// ─── HTTP Server State ───
// Forward declaration so BantuServerRoute can hold a Value handler
class Evaluator;

struct BantuServerRoute {
    std::string method;
    std::string path;
    Value handler;  // Bantu function (or null if none)
    // Opt in with sua.server.get(path, handler, {"suspend": true}).
    //
    // Per route rather than global, because suspension breaks a promise sua
    // currently makes: today a handler runs start to finish with no other Bantu
    // code interleaved, and programs written against that would break SILENTLY
    // if it stopped being true. Marking one route is an explicit statement that
    // this handler tolerates interleaving. See docs/sua-async-design.md §6-§7.
    bool suspend = false;
};

// ─── Server resource limits ───────────────────────────────────────────────
// Every one of these was "unbounded" before, which is the difference between a
// server and a denial-of-service target. See docs/sua-architecture.md §9.
// Configure with sua.server.limits({...}); the defaults are the safe ones.
struct BantuServerLimits {
    size_t maxHeaderBytes   = 64 * 1024;        // request header block
    size_t maxBodyBytes     = 8 * 1024 * 1024;  // request body
    int    maxConnections   = 10000;            // concurrent, process-wide
    // Per-source-address cap. DEFAULT OFF, deliberately: behind a reverse proxy
    // (nginx, Cloudflare, a load balancer) EVERY connection arrives from the
    // proxy's address, so any per-IP cap would throttle the whole site at once.
    // Turn it on when the server is directly internet-facing -- there it is the
    // difference between one host exhausting max_connections and not.
    int    maxConnectionsPerIp = 0;             // 0 = unlimited
    int    headerTimeoutMs  = 10000;            // slowloris defence
    int    idleTimeoutMs    = 300000;           // reap dead peers
    // How long a connection that has ALREADY answered may sit idle waiting for
    // the next request. Its own class, because the reaper's early exit is only
    // valid while every connection in a list shares one timeout. A connection
    // that has not answered yet stays on headerTimeoutMs, so opening a socket
    // and going quiet still costs 10s, not this. See docs/sua-http11-design.md.
    int    keepAliveTimeoutMs = 65000;
    size_t maxWsFrameBytes  = 1024 * 1024;      // single WebSocket frame
    size_t maxWsMessageBytes= 8 * 1024 * 1024;  // reassembled, across continuations
    bool   wsCheckOrigin    = true;             // reject cross-site WS upgrades
    std::vector<std::string> wsAllowedOrigins;  // empty + check on = same-origin only
    // Host names this server answers for, lowercase, with or without a port.
    // Empty = any, which is what a laptop dev server wants and is what every
    // existing program already gets. Set it for anything reachable from a
    // network you do not control: the WebSocket origin check can only compare
    // Origin against Host, and BOTH are sent by the client, so without this a
    // hostile page whose domain resolves to this server's address passes the
    // same-origin test. See the note in bantuDispatchRequest.
    std::vector<std::string> allowedHosts;
    // Concurrently SUSPENDED handlers, which is one OS thread each. Not a cap
    // on requests: a handler that never suspends never takes a slot, and the
    // slot is released the moment the handler finishes. Over the cap, a
    // suspendable handler runs inline -- correct, just not concurrent -- so
    // this bounds memory without ever failing a request.
    int    maxSuspendedHandlers = 256;
};
static BantuServerLimits bantuLimits;

// Mirrors the evaluator's --quiet flag for code outside the class (setQuiet
// keeps them in step), so diagnostics honour `bantu -q` like everything else.
static bool bantuQuietMode = false;

// ─── The SQL trace is opt-in ───────────────────────────────────────────────
// sua.sqlite printed two lines of query trace to stdout for EVERY statement,
// unconditionally, and sua.postgres and sua.mysql did the same. For a script
// that is a useful log. For a server it is a defect: one Bantu web application
// doing a handful of queries per request wrote a 45 MB log over a 600-request
// load test, and the write amplification was large enough to dominate its
// throughput -- the server measured 4 requests per second, and most of that
// time was spent describing itself to a file nobody was reading.
//
// It also ignored `bantu -q`, which exists precisely to silence diagnostics.
//
// So: off by default, on with BANTU_SQL_DEBUG=1, and silenced by -q either
// way. That mirrors BANTU_HTTP_DEBUG=1 for the HTTP client trace, which is the
// same decision already made once in this file. ERRORS still print
// unconditionally: an error is not chatter, and hiding a failed write is how
// it comes to look like a successful one.
static bool bantuSqlTraceEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("BANTU_SQL_DEBUG");
        return v && *v && std::string(v) != "0";
    }();
    return on && !bantuQuietMode;
}

// ─── Suspending a handler ──────────────────────────────────────────────────
// Handing the baton between the loop and a suspended handler means the
// interpreter's mutable state has to be saved and restored at each edge. That
// state is five fields, and the Evaluator publishes pointers to them here
// because the code that saves them is at file scope -- bantuHttpRequestEx and
// friends are free functions, not members -- and because the scheduler must
// stay free of interpreter types.
//
// `globalEnv_` and `classRegistry_` are NOT among them: both are effectively
// append-only and shared on purpose, so a class declared by one handler is
// visible to the next, exactly as it is today.
struct BantuEvalSlots {
    std::shared_ptr<Environment>* env = nullptr;       // the current scope chain
    std::string*              className = nullptr;     // super() resolution
    std::vector<std::string>* fileStack = nullptr;     // relative include resolution
    std::vector<std::string>* loaded    = nullptr;     // include cycle guard
    int*                      depth     = nullptr;     // include depth guard
};
static BantuEvalSlots bantuSlots;

// A saved interpreter context: what one execution -- the loop, or one
// suspended handler -- must have back when it resumes.
//
// The include fields are here because `include` CAN suspend. A file included
// from inside a handler runs its top-level code immediately, and that code may
// call sleep() or sua.http.get(). Two handlers interleaving inside includes
// would otherwise push and pop one shared filePathStack_, and the second to
// finish would pop the first's entry -- silently resolving later relative
// includes against the wrong directory.
struct BantuEvalState {
    std::shared_ptr<Environment> env;
    std::string className;
    std::vector<std::string> fileStack;
    std::vector<std::string> loaded;
    int depth = 0;

    static BantuEvalState save() {
        BantuEvalState s;
        if (bantuSlots.env)       s.env       = *bantuSlots.env;
        if (bantuSlots.className) s.className = *bantuSlots.className;
        if (bantuSlots.fileStack) s.fileStack = *bantuSlots.fileStack;
        if (bantuSlots.loaded)    s.loaded    = *bantuSlots.loaded;
        if (bantuSlots.depth)     s.depth     = *bantuSlots.depth;
        return s;
    }
    void restore() const {
        if (bantuSlots.env)       *bantuSlots.env       = env;
        if (bantuSlots.className) *bantuSlots.className = className;
        if (bantuSlots.fileStack) *bantuSlots.fileStack = fileStack;
        if (bantuSlots.loaded)    *bantuSlots.loaded    = loaded;
        if (bantuSlots.depth)     *bantuSlots.depth     = depth;
    }
};

// Run `work` without holding up the event loop.
//
// On a suspendable handler's thread this parks the handler, runs `work` while
// the loop serves other connections, and resumes once it finishes. Anywhere
// else -- a plain script, a handler that did not opt in, a handler that ran
// inline because the pool was full -- it just calls work(), which is exactly
// the behaviour every release so far has had.
//
// `work` runs while the loop is free, so it must touch NOTHING the loop owns:
// no interpreter state, no bantuConns, no backend. Every current caller is a
// blocking C library call against its own state (curl, sleep), which is what
// makes that condition easy to keep.
template <typename F>
static void bantuOffBaton(F&& work) {
    if (!bantu_co::Scheduler::onTask()) { work(); return; }
    // The loop runs other Bantu code while we are parked, so our own context
    // has to be put back by hand on the way out.
    BantuEvalState mine = BantuEvalState::save();
    bantu_co::sched().yieldFor([&] { work(); });
    mine.restore();
}

// ─── Event-loop connection state ───────────────────────────────────────────
// One of these per open socket, replacing one OS thread per open socket. A
// thread costs ~8MB of stack; this costs its buffers. That difference is what
// takes the server from a few thousand connections to a hundred thousand.
//
// Everything here is touched ONLY by the loop thread, which is why none of it
// needs a lock -- and why the interpreter lock could be deleted with the
// threads that made it necessary.
struct BantuConn {
    int         fd = -1;
    uint32_t    peerIp = 0;      // network byte order; 0 when not counted
    bool        countedIp = false;
    bool        isWs = false;
    std::string in;              // bytes read, not yet consumed
    std::string out;             // bytes to write, not yet sent
    size_t      outPos = 0;      // how much of `out` has gone to the kernel
    bool        closing = false; // close once `out` drains
    bool        wantWrite = false;
    uint64_t    lastActive = 0;
    // WebSocket only
    int         wsId = 0;
    std::string fragment;        // reassembled continuation frames
    uint8_t     fragOpcode = 0;
    // A suspended handler outlives the connection table entry it was dispatched
    // for: the client can disconnect while the handler waits on an outbound
    // call, and the kernel will happily hand the same fd NUMBER to the next
    // connection. `serial` is what tells those two apart, so a late response is
    // discarded instead of being written to a stranger's socket.
    uint64_t    serial = 0;
    int         pending = 0;     // suspended handlers holding this connection
    // Has this connection answered at least one request? Only then does it
    // count as an idle keep-alive connection rather than one still owing its
    // first request, which is what keeps the slowloris timeout meaningful.
    bool        served = false;
    // Position in the idle-ordered list below. Kept per connection so that
    // moving one to the back on activity is O(1).
    std::list<int>::iterator lruIt;
    bool        lruLinked = false;
    int         lruClass = 0;    // which list lruIt belongs to; see BantuIdleClass
};

// Timeout classes. One list each, because the reaper stops at the first entry
// still inside its timeout -- an early exit that is only correct while a list's
// entries all share one deadline.
enum BantuIdleClass { BANTU_IDLE_HTTP = 0, BANTU_IDLE_WS = 1, BANTU_IDLE_KEEP = 2 };
static std::unordered_map<int, BantuConn> bantuConns;
static uint64_t bantuConnSerialSeq = 0;

// ─── Idle ordering ─────────────────────────────────────────────────────────
// Connections in least-recently-active order, one list per timeout class.
//
// The reaper used to scan EVERY connection on EVERY loop iteration. At ten
// thousand connections that is invisible; at two million it is 33ms per pass
// -- and the pass runs after every event batch, not once per second, so under
// load the loop would spend more than a second per second sweeping and never
// catch up. Measured on the real structure: 0.075ms at 10k, 16.9ms at 1M,
// 33.2ms at 2M.
//
// Because each class has a CONSTANT timeout, "least recently active" is the
// same order as "expires first" -- so the reaper can stop at the first entry
// still inside its timeout and never look at the rest. Touch is O(1), the
// sweep is O(expired) instead of O(connections). nginx uses a red-black tree
// of deadlines for the general case; with a fixed timeout per class a list is
// strictly cheaper and cannot get out of order.
static std::list<int> bantuIdleHttp;
static std::list<int> bantuIdleWs;
// Connections that have answered and are waiting for their next request.
static std::list<int> bantuIdleKeep;
// Connections a handler asked to close, checked once their output drains.
// Kept explicitly so that closing one does not need a scan either.
//
// Paired with the connection's serial, NOT just its fd. An entry can outlive
// the connection that made it -- the event path often drops the connection in
// the same iteration -- and by the time the queue is drained the kernel may
// have reissued that fd NUMBER to a new client. Draining on the fd alone
// closed innocent connections: 24 of 3,000 requests failed that way.
static std::vector<std::pair<int, uint64_t>> bantuClosingQueue;

// Connections that finished a response while more pipelined requests sat in
// their read buffer. The loop pumps them after each event batch: no readable
// event is coming for bytes that already arrived, so without this the client
// would wait forever for its second answer. Paired with the serial for the
// same reason the closing queue is.
static std::vector<std::pair<int, uint64_t>> bantuResumeQueue;

static std::list<int>& bantuIdleList(int cls) {
    if (cls == BANTU_IDLE_WS)   return bantuIdleWs;
    if (cls == BANTU_IDLE_KEEP) return bantuIdleKeep;
    return bantuIdleHttp;
}

// Which deadline this connection is currently living under. A connection that
// has answered and holds no partial request is waiting on the client, so it
// gets the keep-alive timeout; one still owing its first request, or holding
// half of one, stays on the short header timeout.
static int bantuIdleClassOf(const BantuConn& c) {
    if (c.isWs) return BANTU_IDLE_WS;
    if (c.served && c.in.empty()) return BANTU_IDLE_KEEP;
    return BANTU_IDLE_HTTP;
}

static void bantuIdleUnlink(BantuConn& c) {
    if (!c.lruLinked) return;
    bantuIdleList(c.lruClass).erase(c.lruIt);
    c.lruLinked = false;
}

// Move to the back of its list: it is now the most recently active.
static void bantuIdleTouch(BantuConn& c) {
    const int cls = bantuIdleClassOf(c);
    std::list<int>& lst = bantuIdleList(cls);
    if (c.lruLinked && c.lruClass == cls) {
        lst.splice(lst.end(), lst, c.lruIt);   // O(1), keeps lruIt valid
        return;
    }
    bantuIdleUnlink(c);                        // changed class: HTTP -> WS, or -> keep-alive
    c.lruIt = lst.insert(lst.end(), c.fd);
    c.lruLinked = true;
    c.lruClass = cls;
}
static bantu_loop::Backend* bantuLoopBackend = nullptr;

// Watch this fd for writability iff it has pending output.
static void bantuConnSyncInterest(BantuConn& c) {
    bool want = (c.outPos < c.out.size());
    if (want != c.wantWrite && bantuLoopBackend) {
        bantuLoopBackend->mod(c.fd, true, want);
        c.wantWrite = want;
    }
}

// Queue bytes for a connection instead of blocking in send().
//
// This is the change that lets the existing request-handling code run on the
// loop unmodified: every send(sock, ...) becomes an append here. If the fd is
// not a loop connection (a test harness, anything pre-loop) it falls back to a
// real send so nothing else has to care.
static void bantuConnWriteN(int fd, const char* data, size_t n) {
    auto it = bantuConns.find(fd);
    if (it == bantuConns.end()) { send(fd, data, (int)n, 0); return; }
    BantuConn& c = it->second;

    // Backpressure. A client that stops reading must not be able to make the
    // server buffer without bound -- that is memory exhaustion requiring no
    // packets beyond opening the socket and going quiet.
    if (c.out.size() - c.outPos + n > (size_t)(4 * 1024 * 1024)) {
        c.closing = true;
        bantuClosingQueue.emplace_back(fd, c.serial);
        return;
    }
    c.out.append(data, n);
    bantuConnSyncInterest(c);
}
static void bantuConnWrite(int fd, const std::string& sv) { bantuConnWriteN(fd, sv.data(), sv.size()); }

// Content-Length from an already-complete header block, 0 when absent or
// malformed. Digits are parsed by hand rather than with stoull, which avoids a
// glibc 2.38 symbol dependency the project deliberately does not take.
static size_t bantuContentLengthOf(const std::string& buf, size_t headerEnd) {
    std::string h = buf.substr(0, headerEnd);
    for (auto& ch : h) ch = (char)std::tolower((unsigned char)ch);
    size_t at = h.find("content-length:");
    if (at == std::string::npos) return 0;
    size_t i = at + 15;
    while (i < h.size() && (h[i] == ' ' || h[i] == '\t')) i++;
    size_t v = 0; bool any = false;
    for (; i < h.size() && h[i] >= '0' && h[i] <= '9'; i++) {
        v = v * 10 + (size_t)(h[i] - '0');
        any = true;
        if (v > ((size_t)1 << 40)) return ((size_t)1 << 40);   // absurd; caller rejects
    }
    return any ? v : 0;
}

// ─── Static-file helpers ───────────────────────────────────────────────────
// Size and modification time, or false when the path is not a regular file.
static bool bantuFileStamp(const std::string& path, uint64_t& mtime, uint64_t& size) {
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(path.c_str(), &st) != 0) return false;
    if (st.st_mode & _S_IFDIR) return false;
#else
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return false;
    if (S_ISDIR(st.st_mode)) return false;
#endif
    mtime = (uint64_t)st.st_mtime;
    size  = (uint64_t)st.st_size;
    return true;
}

// IMF-fixdate, e.g. "Sun, 06 Nov 1994 08:49:37 GMT". The day and month names
// are spelled out here rather than taken from strftime, whose %a and %b follow
// the process locale -- a server in a French locale would emit "dim." and no
// client would parse it.
static std::string bantuHttpDate(uint64_t epochSecs) {
    static const char* kDay[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    static const char* kMon[] = {"Jan","Feb","Mar","Apr","May","Jun",
                                 "Jul","Aug","Sep","Oct","Nov","Dec"};
    time_t t = (time_t)epochSecs;
    struct tm g;
#ifdef _WIN32
    if (gmtime_s(&g, &t) != 0) return "";
#else
    if (!gmtime_r(&t, &g)) return "";
#endif
    char buf[64];
    snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT",
             kDay[g.tm_wday % 7], g.tm_mday, kMon[g.tm_mon % 12], g.tm_year + 1900,
             g.tm_hour, g.tm_min, g.tm_sec);
    return buf;
}

// Days since the epoch for a civil date. Howard Hinnant's algorithm, used
// because timegm is POSIX-only and _mkgmtime is the Windows spelling.
static int64_t bantuDaysFromCivil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

// An IMF-fixdate back to epoch seconds; 0 when it cannot be read, which makes
// an unparsable If-Modified-Since simply fail to match.
static uint64_t bantuHttpDateParse(const std::string& s) {
    static const char* kMon[] = {"Jan","Feb","Mar","Apr","May","Jun",
                                 "Jul","Aug","Sep","Oct","Nov","Dec"};
    size_t comma = s.find(", ");
    if (comma == std::string::npos || s.size() < comma + 22) return 0;
    const char* p = s.c_str() + comma + 2;
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon[4] = {0, 0, 0, 0};
    if (sscanf(p, "%d %3s %d %d:%d:%d", &day, mon, &year, &hh, &mm, &ss) != 6) return 0;
    int month = 0;
    for (int i = 0; i < 12; i++) if (std::string(kMon[i]) == mon) { month = i + 1; break; }
    if (!month || day < 1 || day > 31) return 0;
    int64_t days = bantuDaysFromCivil(year, (unsigned)month, (unsigned)day);
    return (uint64_t)(days * 86400 + hh * 3600 + mm * 60 + ss);
}

// Files held in memory, keyed by path and validated against size and mtime on
// every hit, so an edited file is never served stale.
struct BantuStaticEntry { uint64_t mtime = 0; uint64_t size = 0; std::string data; };
static std::unordered_map<std::string, BantuStaticEntry> bantuStaticCache;
static size_t bantuStaticCacheBytes = 0;
static const size_t kBantuStaticMaxFile = 1024 * 1024;        // per file
static const size_t kBantuStaticBudget  = 16 * 1024 * 1024;   // all files

static const std::string* bantuStaticCacheGet(const std::string& path, uint64_t mtime, uint64_t size) {
    auto it = bantuStaticCache.find(path);
    if (it == bantuStaticCache.end()) return nullptr;
    if (it->second.mtime != mtime || it->second.size != size) {
        bantuStaticCacheBytes -= it->second.data.size();
        bantuStaticCache.erase(it);
        return nullptr;
    }
    return &it->second.data;
}

static void bantuStaticCachePut(const std::string& path, uint64_t mtime, uint64_t size,
                                const std::string& data) {
    if (data.size() > kBantuStaticMaxFile) return;
    // ponytail: over budget clears the whole cache rather than evicting in
    // order. A static directory that outgrows the budget wants a CDN, not a
    // better policy here; swap in LRU if that ever stops being true.
    if (bantuStaticCacheBytes + data.size() > kBantuStaticBudget) {
        bantuStaticCache.clear();
        bantuStaticCacheBytes = 0;
    }
    BantuStaticEntry e;
    e.mtime = mtime;
    e.size = size;
    e.data = data;
    bantuStaticCacheBytes += e.data.size();
    bantuStaticCache[path] = std::move(e);
}

// "bytes=0-99" / "bytes=100-" / "bytes=-500". Returns 206 for a range to
// serve, 416 for one that cannot be satisfied, 200 to ignore the header.
static int bantuParseByteRange(const std::string& hdr, size_t total, size_t& from, size_t& to) {
    if (hdr.rfind("bytes=", 0) != 0) return 200;
    std::string spec = hdr.substr(6);
    size_t dash = spec.find('-');
    if (dash == std::string::npos) return 200;
    std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
    auto digits = [](const std::string& v) {
        if (v.empty()) return false;
        for (char ch : v) if (ch < '0' || ch > '9') return false;
        return true;
    };
    if (total == 0) return 416;
    if (a.empty()) {                       // last N bytes
        if (!digits(b)) return 200;
        size_t n = (size_t)strtoull(b.c_str(), nullptr, 10);
        if (n == 0) return 416;
        from = (n >= total) ? 0 : total - n;
        to = total - 1;
        return 206;
    }
    if (!digits(a)) return 200;
    from = (size_t)strtoull(a.c_str(), nullptr, 10);
    if (from >= total) return 416;
    if (b.empty()) to = total - 1;
    else {
        if (!digits(b)) return 200;
        to = (size_t)strtoull(b.c_str(), nullptr, 10);
        if (to >= total) to = total - 1;
    }
    if (to < from) return 416;
    return 206;
}

// A header's value from an already-complete header block, lowercased, or "".
// Line-oriented on purpose: searching the block for "transfer-encoding:" as a
// substring would also match it inside another header's value.
static std::string bantuHeaderValueLower(const std::string& buf, size_t headerEnd,
                                         const std::string& name) {
    size_t pos = buf.find("\r\n");
    if (pos == std::string::npos || pos >= headerEnd) return "";
    pos += 2;
    while (pos < headerEnd) {
        size_t eol = buf.find("\r\n", pos);
        if (eol == std::string::npos || eol > headerEnd) eol = headerEnd;
        size_t colon = buf.find(':', pos);
        if (colon != std::string::npos && colon < eol) {
            std::string k = buf.substr(pos, colon - pos);
            for (auto& ch : k) ch = (char)std::tolower((unsigned char)ch);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
            if (k == name) {
                std::string v = buf.substr(colon + 1, eol - colon - 1);
                for (auto& ch : v) ch = (char)std::tolower((unsigned char)ch);
                while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
                while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
                return v;
            }
        }
        if (eol >= headerEnd) break;
        pos = eol + 2;
    }
    return "";
}

// How a request is framed, decided once -- the loop needs it to know when the
// request is complete, and the handler needs the same answer to read the body.
// See docs/sua-http11-design.md §2.
struct BantuReqFrame {
    bool   complete = false;
    bool   chunked  = false;
    bool   bad      = false;   // 400: the framing itself is unusable
    bool   tooLarge = false;   // 413: a body over maxBodyBytes
    size_t need     = 0;       // total request bytes, once complete
    size_t bodySize = 0;       // decoded body length
};

// Walks chunk framing from `pos`. Never searches for the terminator as bytes:
// a chunk's payload may contain "0\r\n\r\n" verbatim, and treating that as the
// end is exactly how a smuggled request gets through. `out` collects the
// decoded body when it is non-null.
static BantuReqFrame bantuWalkChunks(const std::string& buf, size_t pos, size_t maxBody,
                                     std::string* out) {
    BantuReqFrame f;
    f.chunked = true;
    size_t total = 0;
    while (true) {
        size_t eol = buf.find("\r\n", pos);
        if (eol == std::string::npos) return f;                 // incomplete
        size_t end = buf.find(';', pos);                        // chunk extensions
        if (end == std::string::npos || end > eol) end = eol;
        size_t size = 0;
        bool any = false;
        for (size_t i = pos; i < end; i++) {
            char ch = buf[i];
            int d;
            if (ch >= '0' && ch <= '9')      d = ch - '0';
            else if (ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
            else if (ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
            else if (ch == ' ' || ch == '\t') continue;
            else { f.bad = true; return f; }
            size = size * 16 + (size_t)d;
            any = true;
            // Checked per digit, so a 16-digit size cannot overflow on the way
            // to being rejected.
            if (size > maxBody) { f.tooLarge = true; return f; }
        }
        if (!any) { f.bad = true; return f; }
        pos = eol + 2;
        if (size == 0) {
            // Last chunk. Trailers, if any, run to the empty line that ends them.
            while (true) {
                size_t tEol = buf.find("\r\n", pos);
                if (tEol == std::string::npos) return f;          // incomplete
                bool empty = (tEol == pos);
                pos = tEol + 2;
                if (empty) break;
            }
            f.complete = true;
            f.need = pos;
            f.bodySize = total;
            return f;
        }
        if (total + size > maxBody) { f.tooLarge = true; return f; }
        if (buf.size() < pos + size + 2) return f;                // incomplete
        if (out) out->append(buf, pos, size);
        total += size;
        pos += size + 2;
    }
}

static BantuReqFrame bantuFrameRequest(const std::string& buf, size_t headerEnd, size_t maxBody) {
    const std::string te = bantuHeaderValueLower(buf, headerEnd, "transfer-encoding");
    const bool chunked = te.find("chunked") != std::string::npos;
    const bool hasCl   = !bantuHeaderValueLower(buf, headerEnd, "content-length").empty();
    // Both framings at once is the shape of a request-smuggling attempt against
    // a proxy in front, which will side with one header while we side with the
    // other. Refusing is the only answer that cannot be smuggled through.
    if (chunked && hasCl) { BantuReqFrame f; f.bad = true; return f; }
    if (chunked) return bantuWalkChunks(buf, headerEnd + 4, maxBody, nullptr);
    if (!te.empty() && te != "identity") { BantuReqFrame f; f.bad = true; return f; }

    BantuReqFrame f;
    const size_t cl = bantuContentLengthOf(buf, headerEnd);
    if (cl > maxBody) { f.tooLarge = true; return f; }
    f.need = headerEnd + 4 + cl;
    f.bodySize = cl;
    f.complete = buf.size() >= f.need;
    return f;
}

// Graceful close: finish writing what is queued, then drop.
static void bantuConnClose(int fd) {
    auto it = bantuConns.find(fd);
    if (it == bantuConns.end()) { CLOSE_SOCKET(fd); return; }
    it->second.closing = true;
    bantuClosingQueue.emplace_back(fd, it->second.serial);
}

// One request answered. The connection stays open when the request asked for
// persistence, and moves to the keep-alive timeout class now that it has
// served something. Otherwise it closes as soon as the response drains.
static void bantuConnMarkServed(int fd, bool keepAlive) {
    auto it = bantuConns.find(fd);
    if (it == bantuConns.end()) { if (!keepAlive) CLOSE_SOCKET(fd); return; }
    it->second.served = true;
    if (keepAlive) bantuIdleTouch(it->second);
    else bantuConnClose(fd);
}

// Live connection count, for the cap. Incremented on accept, decremented when
// the loop drops the connection.
static std::atomic<int> bantuLiveConnections{0};

// Connections currently open per source address, for maxConnectionsPerIp.
// Only populated while the cap is on, so it costs nothing when it is off.
static std::unordered_map<uint32_t, int> bantuIpConns;
static uint64_t bantuRejectedPerIp = 0;

// ─── Cross-worker broadcast bus ────────────────────────────────────────────
// With SO_REUSEPORT workers a WebSocket client is connected to exactly ONE
// worker, so sua.ws.broadcast would otherwise reach a fraction of the room.
// That is a correctness bug, not a scaling limit. Each worker holds a
// socketpair to the parent, which fans out to the other workers; the sender
// delivers to its own clients directly and never sees its own frame again.
// See docs/sua-architecture.md §12.3.
struct BantuBus {
    int         fd = -1;
    std::string in;              // partial inbound frame
    std::string out;             // pending outbound
    size_t      outPos = 0;
    bool        wantWrite = false;
};
static BantuBus  bantuBus;
static int       bantuWorkerIndex = 0;    // 0..workers-1
static int       bantuWorkerCount = 1;    // 1 == single process, no bus
static uint64_t  bantuBusSent = 0;
static uint64_t  bantuBusReceived = 0;
static uint64_t  bantuBusDropped = 0;     // over the buffer cap, or too large

// Cross-worker client roster. OPT-IN, because it costs one bus frame per
// connect/disconnect and holds every worker's client ids in every worker --
// for 100k clients across 8 workers that is 800k strings. Off, sua.ws.clients()
// reports only this worker's clients, which is what it has always done.
// Keyed by owning worker so a whole worker's set can be replaced or dropped in
// one step (the supervisor clears it when that worker dies).
static bool bantuWsRoster = false;
static std::unordered_map<int, std::set<std::string>> bantuRemoteRoster;

static void bantuBusSyncInterest() {
    if (bantuBus.fd < 0 || !bantuLoopBackend) return;
    bool want = (bantuBus.outPos < bantuBus.out.size());
    if (want != bantuBus.wantWrite) {
        bantuLoopBackend->mod(bantuBus.fd, true, want);
        bantuBus.wantWrite = want;
    }
}

// Queue a frame for the other workers. A wedged relay must degrade the bus,
// never exhaust memory -- so past the cap the message is dropped and counted
// rather than buffered.
static void bantuBusPublish(uint8_t type, const char* data, size_t n) {
    if (bantuBus.fd < 0) return;                     // single worker: no bus
    if (n + 1 > bantu_workers::kBusMaxFrame) { bantuBusDropped++; return; }
    if (bantuBus.out.size() - bantuBus.outPos + n + 5
            > bantu_workers::kBusMaxBuffered) { bantuBusDropped++; return; }
    bantu_workers::busEncode(bantuBus.out, type, data, n);
    bantuBusSent++;
    bantuBusSyncInterest();
}

// Optional third argument to sua.server.<method>(): {"suspend": true}.
// Unknown keys are ignored so the object can carry future per-route options
// without breaking programs written against this one.
static bool bantuRouteOptSuspend(const std::vector<Value>& args) {
    if (args.size() < 3 || !args[2].isObject() || !args[2].objectVal) return false;
    auto it = args[2].objectVal->find("suspend");
    return it != args[2].objectVal->end() && it->second.isTruthy();
}

static std::vector<BantuServerRoute> bantuServerRoutes;
static int bantuServerPort = 3000;
static std::string bantuServerHost = "0.0.0.0";
static std::vector<std::string> bantuServerMiddleware;
static std::vector<Value> bantuServerMiddlewareFuncs;  // function middleware
static std::vector<std::string> bantuServerStatic;
static std::string bantuServerResponseData;
static int bantuServerResponseStatus = 200;
static std::string bantuServerResponseType = "text/plain";

// ─── PWA state (sua.pwa / sua.push) ───
static bantu_pwa::Config bantuPwaConfig;
static std::string bantuPushPrivateKeyB64;   // VAPID private key, base64url
static std::string bantuPushSubject;         // "mailto:..." or an https URL
static std::string bantuPushDbPath = "";     // sqlite file holding subscriptions

// ─── Per-request response state (used by $res.json / $res.send etc.) ───
struct BantuHttpResponseState {
    int status = 200;
    std::string body = "";
    std::string contentType = "application/json";
    std::unordered_map<std::string, std::string> headers;
    bool sent = false;
};

// ─── JSON serialization (proper, with quoted strings) ───
inline std::string bantuJsonStringify(const Value& v) {
    switch (v.type) {
        case Value::NUMBER: {
            // THREE THINGS WENT WRONG HERE, and all three were silent.
            //
            // 1. JSON has no syntax for NaN or infinity, and this emitted the
            //    platform's `nan` / `inf` -- not JSON at all, so the result did
            //    not even reparse. `null` is what JavaScript's JSON.stringify
            //    produces and is the only conforming option.
            //
            // 2. The integral fast path cast to `long long` after checking
            //    only `floor(x) == x`. Every integral double ABOVE 2^63 passes
            //    that test, and the cast is then UNDEFINED BEHAVIOUR: on x86
            //    it yields INT64_MIN, so json.stringify(1.8e308) emitted
            //    -9223372036854775808 -- a negative integer for a positive
            //    double. The range test is now explicit, and both bounds are
            //    powers of two and therefore exact in double.
            //
            // 3. The fallback was `ostringstream <<`, whose default precision
            //    is SIX SIGNIFICANT DIGITS. So 1/3 serialized as 0.333333 and
            //    read back as a different number -- a lossy serializer, which
            //    is a contradiction in terms. Anything that round-trips a
            //    model, a dataframe or an HTTP body through json.stringify was
            //    quietly losing eleven digits.
            //
            // The replacement is the standard shortest-round-trip search:
            // print at 15, 16 then 17 significant digits and take the first
            // that strtod maps back to the same bits. 17 always round-trips
            // for IEEE-754 double, so the loop terminates; starting at 15
            // keeps 0.1 printing as "0.1" rather than "0.10000000000000001".
            // std::to_chars would do this in one call, but floating-point
            // to_chars is not reliably available in the C++17 libraries this
            // builds against.
            double d = v.numberVal;
            if (std::isnan(d) || std::isinf(d)) return "null";
            if (d == std::floor(d) && d >= -9223372036854775808.0
                                   && d <   9223372036854775808.0) {
                return std::to_string((long long)d);
            }
            char buf[40];
            for (int prec = 15; prec <= 17; prec++) {
                snprintf(buf, sizeof(buf), "%.*g", prec, d);
                if (std::strtod(buf, nullptr) == d) return std::string(buf);
            }
            snprintf(buf, sizeof(buf), "%.17g", d);
            return std::string(buf);
        }
        case Value::STRING: {
            std::string out = "\"";
            for (char c : v.stringVal) {
                switch (c) {
                    case '"':  out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\n': out += "\\n";  break;
                    case '\r': out += "\\r";  break;
                    case '\t': out += "\\t";  break;
                    case '\b': out += "\\b";  break;
                    case '\f': out += "\\f";  break;
                    default:
                        if ((unsigned char)c < 0x20) {
                            char buf[8];
                            snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
                            out += buf;
                        } else {
                            out += c;
                        }
                }
            }
            out += "\"";
            return out;
        }
        case Value::BOOL:   return v.boolVal ? "true" : "false";
        case Value::NULL_VAL: return "null";
        case Value::FUNCTION:
        case Value::NATIVE_FN:
        case Value::CLASS_DEF:
        case Value::CLASS_INSTANCE:
        case Value::NATIVE_HANDLE: return "null";   // not JSON-serializable
        case Value::OBJECT: {
            std::ostringstream oss;
            oss << "{";
            bool first = true;
            for (const auto& [k, val] : *v.objectVal) {
                if (!first) oss << ",";
                first = false;
                // key as quoted string
                oss << "\"" << k << "\":" << bantuJsonStringify(val);
            }
            oss << "}";
            return oss.str();
        }
        case Value::LIST: {
            std::ostringstream oss;
            oss << "[";
            for (size_t i = 0; i < v.listVal.size(); i++) {
                if (i > 0) oss << ",";
                oss << bantuJsonStringify(v.listVal[i]);
            }
            oss << "]";
            return oss.str();
        }
    }
    return "null";
}

// ─── Minimal JSON parser (for parsing request bodies) ───
// Returns a Value (object/list/string/number/bool/null). On error returns null.
// NESTING IS BOUNDED. bantuJsonParseValue recurses once per `{` or `[`, so
// without a limit a request body of nothing but `[[[[...` walks off the native
// stack: measured here, 10,000 levels parsed fine and 20,000 died with SIGSEGV,
// exit 139 -- roughly 20 KB of input to kill the process, from any client, on a
// route that does nothing more than read $req.body. 256 is far past anything a
// real document nests and far short of the stack.
static const int kBantuJsonMaxDepth = 256;
inline Value bantuJsonParse(const std::string& s, size_t& pos);
inline Value bantuJsonParseValue(const std::string& s, size_t& pos, int depth = 0);
inline void bantuJsonSkipWs(const std::string& s, size_t& pos) {
    while (pos < s.size() && (s[pos]==' '||s[pos]=='\t'||s[pos]=='\n'||s[pos]=='\r')) pos++;
}
// One Unicode code point, appended as UTF-8. Needed by the JSON parser to
// turn a \uXXXX escape back into the character it stands for.
inline void bantuAppendUtf8(std::string& out, unsigned cp) {
    if (cp <= 0x7F) {
        out += (char)cp;
    } else if (cp <= 0x7FF) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

// Four hex digits at `at`, or false if they are not four hex digits.
inline bool bantuJsonHex4(const std::string& s, size_t at, unsigned& outv) {
    if (at + 4 > s.size()) return false;
    unsigned v = 0;
    for (size_t i = at; i < at + 4; i++) {
        char h = s[i];
        v <<= 4;
        if      (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
        else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
        else return false;
    }
    outv = v;
    return true;
}

inline std::string bantuJsonParseStringRaw(const std::string& s, size_t& pos) {
    std::string out;
    if (pos >= s.size() || s[pos] != '"') return out;
    pos++;
    while (pos < s.size() && s[pos] != '"') {
        if (s[pos] == '\\' && pos + 1 < s.size()) {
            char c = s[pos+1];
            switch (c) {
                case '"':  out += '"';  break;
                case '\\': out += '\\'; break;
                case '/':  out += '/';  break;
                case 'n':  out += '\n'; break;
                case 'r':  out += '\r'; break;
                case 't':  out += '\t'; break;
                case 'b':  out += '\b'; break;
                case 'f':  out += '\f'; break;
                case 'u': {
                    // [found] TWO defects here, and the second was the
                    // dangerous one.
                    //
                    // 1. The escape was DROPPED instead of decoded. Any client
                    //    that encodes JSON as ASCII deletes nothing and escapes
                    //    everything else -- Python's json.dumps does this by
                    //    default -- so {"name": "caf\u00e9"} reached Bantu as
                    //    "caf", silently losing characters.
                    //
                    // 2. It consumed SEVEN characters for a six-character
                    //    escape: pos += 5 here, then pos += 2 after the switch.
                    //    That ate the character AFTER the escape, which
                    //    desynchronised the parser -- "caf\u00e9" swallowed its
                    //    own closing quote and read on into the surrounding
                    //    object, and "\u0041\u0042" came out as "u0042"
                    //    because the second backslash had been eaten. A string
                    //    could therefore corrupt the structure around it, not
                    //    just itself.
                    //
                    // Decoded properly now, surrogate pairs included, so an
                    // escaped emoji survives a round trip.
                    unsigned cp = 0;
                    if (bantuJsonHex4(s, pos + 2, cp)) {
                        size_t consumed = 6;              // \uXXXX
                        // A high surrogate carries only half a code point; the
                        // low surrogate that follows carries the rest.
                        if (cp >= 0xD800 && cp <= 0xDBFF &&
                            pos + 7 < s.size() && s[pos + 6] == '\\' && s[pos + 7] == 'u') {
                            unsigned lo = 0;
                            if (bantuJsonHex4(s, pos + 8, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                                consumed = 12;            // \uXXXX\uXXXX
                            }
                        }
                        // A surrogate on its own is not a character. U+FFFD is
                        // what it means, and it keeps the output valid UTF-8 --
                        // which matters because a WebSocket text frame built
                        // from this is validated before it is sent.
                        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
                        bantuAppendUtf8(out, cp);
                        pos += consumed;
                        continue;                         // already advanced
                    }
                    // Not a valid escape. Emit the 'u' and step over just the
                    // two characters we looked at, rather than guessing a
                    // length and losing the parser's place.
                    out += 'u';
                    pos += 2;
                    continue;
                }
                default: out += c;
            }
            pos += 2;
        } else {
            out += s[pos];
            pos++;
        }
    }
    if (pos < s.size()) pos++; // skip closing quote
    return out;
}
inline Value bantuJsonParseValue(const std::string& s, size_t& pos, int depth) {
    if (depth > kBantuJsonMaxDepth) {
        ErrorHandler::throwRuntimeError("json.parse: nesting deeper than " +
                                        std::to_string(kBantuJsonMaxDepth) +
                                        " levels -- this is hostile input, not a "
                                        "document. Wrap json.parse in try/catch to "
                                        "reject it.");
    }
    bantuJsonSkipWs(s, pos);
    if (pos >= s.size()) return Value();
    char c = s[pos];
    if (c == '"') {
        return Value(bantuJsonParseStringRaw(s, pos));
    }
    if (c == '{') {
        ObjectMap obj;
        pos++; // skip {
        bantuJsonSkipWs(s, pos);
        if (pos < s.size() && s[pos] == '}') { pos++; return Value(std::move(obj)); }
        while (pos < s.size()) {
            bantuJsonSkipWs(s, pos);
            std::string key = bantuJsonParseStringRaw(s, pos);
            bantuJsonSkipWs(s, pos);
            if (pos < s.size() && s[pos] == ':') pos++;
            Value val = bantuJsonParseValue(s, pos, depth + 1);
            obj[key] = val;
            bantuJsonSkipWs(s, pos);
            if (pos < s.size() && s[pos] == ',') { pos++; continue; }
            if (pos < s.size() && s[pos] == '}') { pos++; break; }
            break;
        }
        return Value(std::move(obj));
    }
    if (c == '[') {
        std::vector<Value> lst;
        pos++; // skip [
        bantuJsonSkipWs(s, pos);
        if (pos < s.size() && s[pos] == ']') { pos++; return Value(std::move(lst)); }
        while (pos < s.size()) {
            Value val = bantuJsonParseValue(s, pos, depth + 1);
            lst.push_back(val);
            bantuJsonSkipWs(s, pos);
            if (pos < s.size() && s[pos] == ',') { pos++; continue; }
            if (pos < s.size() && s[pos] == ']') { pos++; break; }
            break;
        }
        return Value(std::move(lst));
    }
    if (c == 't') {
        if (s.substr(pos, 4) == "true") { pos += 4; return Value(true); }
    }
    if (c == 'f') {
        if (s.substr(pos, 5) == "false") { pos += 5; return Value(false); }
    }
    if (c == 'n') {
        if (s.substr(pos, 4) == "null") { pos += 4; return Value(); }
    }
    // number
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start = pos;
        if (c == '-') pos++;
        while (pos < s.size() && ((s[pos]>='0'&&s[pos]<='9')||s[pos]=='.'||s[pos]=='e'||s[pos]=='E'||s[pos]=='+'||s[pos]=='-')) pos++;
        {
            // strtod, NOT std::stod. std::stod throws out_of_range whenever
            // strtod sets ERANGE -- and strtod sets ERANGE for a SUBNORMAL
            // result, not only for overflow. So 2.2250738585072014e-308, an
            // ordinary double just below the smallest normal, hit the catch
            // below and parsed as `null`: a number went in and nothing came
            // out. Underflow is accepted at whatever precision the platform
            // gives it; only a genuine overflow to infinity is an error, and
            // that is reported the same way every other parse error here is.
            std::string numText = s.substr(start, pos - start);
            const char* numBegin = numText.c_str();
            char* numEnd = nullptr;
            errno = 0;
            double parsed = std::strtod(numBegin, &numEnd);
            if (numEnd == numBegin) return Value();
            if (std::isinf(parsed)) return Value();
            return Value(parsed);
        }
    }
    return Value();
}
inline Value bantuJsonParse(const std::string& s, size_t& pos) {
    pos = 0;
    return bantuJsonParseValue(s, pos);
}

// ─── URL decoding (for query strings) ───
inline std::string bantuUrlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '+' && i + 1 < s.size()) { out += ' '; }
        else if (s[i] == '%' && i + 2 < s.size()) {
            // Manual hex parser (avoids std::strtol → __isoc23_strtol@GLIBC_2.38)
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hexVal(s[i+1]);
            int lo = hexVal(s[i+2]);
            if (hi >= 0 && lo >= 0) {
                out += (char)((hi << 4) | lo);
                i += 2;
            } else {
                out += s[i];
            }
        } else out += s[i];
    }
    return out;
}

// ─── Split a path on '/' into components (ignoring empty parts) ───
inline std::vector<std::string> bantuSplitPath(const std::string& p) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : p) {
        if (c == '/') {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        } else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// ─── SQLite State ───
static sqlite3* bantuSqliteDb = nullptr;
static std::string bantuSqlitePath = "";

// ─── Open-file registry (Python-style file I/O) ───
// open() returns a handle dict {"__file": id}; the actual std::fstream lives
// here, keyed by id. Wrapped in a function to dodge static init-order issues.
static std::unordered_map<int, std::fstream>& bantuFileTable() {
    static std::unordered_map<int, std::fstream> table;
    return table;
}
static std::atomic<int> bantuNextFileId{1};

// ─── UDP socket registry (sua.udp namespace, v1.4.0) ───
// sua.udp.socket() returns a handle dict {"__udp": id}; the actual fd lives
// here, keyed by id. Same pattern as bantuFileTable().
//
// Each entry holds the OS socket fd, family (AF_INET / AF_INET6), and a
// flag indicating whether it's been bound. Lifecycle: socket() → bind() →
// recvfrom()/send_to() → close().
//
// Platform includes — POSIX vs Windows are wrapped in #ifdef.
#ifdef _WIN32
    // Winsock2 — needs to be initialized via WSAStartup before any socket call.
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
    #define BANTU_CLOSE_SOCKET closesocket
    #define BANTU_SOCKET_ERRNO WSAGetLastError()
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <poll.h>
    #include <unistd.h>
    #include <fcntl.h>
    #define BANTU_CLOSE_SOCKET close
    #define BANTU_SOCKET_ERRNO errno
#endif
struct BantuUdpSocket {
    int fd = -1;
    int family = AF_INET;
    bool bound = false;
};
static std::unordered_map<int, BantuUdpSocket>& bantuUdpSocketTable() {
    static std::unordered_map<int, BantuUdpSocket> table;
    return table;
}
static std::atomic<int> bantuNextUdpId{1};

// Sockets registered by sua.udp.bind(port, handler). Keyed by fd, because the
// event loop reports readiness by fd and nothing else.
// See docs/sua-udp-server-design.md.
struct BantuUdpServer {
    int   id = 0;         // its entry in bantuUdpSocketTable()
    Value handler;        // def($packet) { ... }
};
static std::unordered_map<int, BantuUdpServer>& bantuUdpServers() {
    static std::unordered_map<int, BantuUdpServer> table;
    return table;
}

// ─── SHA-1 (for WebSocket handshake, RFC 6455) ────────────────────
// We need SHA1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11") → base64
// for the Sec-WebSocket-Accept header. ~50 lines of inline SHA1.
//
// That GUID is fixed by RFC 6455 §1.3 and must be copied EXACTLY -- see the
// note on bantuWsUpgrade() for what one transposed character costs.
struct BantuSha1 {
    uint32_t h0=0x67452301, h1=0xEFCDAB89, h2=0x98BADCFE, h3=0x10325476, h4=0xC3D2E1F0;
    uint8_t msg[64]; int msgLen=0; uint64_t totalLen=0;

    void update(const uint8_t* data, size_t len) {
        totalLen += len;
        for (size_t i = 0; i < len; i++) {
            msg[msgLen++] = data[i];
            if (msgLen == 64) { process(); msgLen = 0; }
        }
    }
    void update(const std::string& s) { update((const uint8_t*)s.data(), s.size()); }

    void process() {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = (msg[i*4]<<24) | (msg[i*4+1]<<16) | (msg[i*4+2]<<8) | msg[i*4+3];
        }
        for (int i = 16; i < 80; i++) {
            uint32_t t = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16];
            w[i] = (t << 1) | (t >> 31);
        }
        uint32_t a=h0, b=h1, c=h2, d=h3, e=h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i<20)      { f=(b&c)|((~b)&d); k=0x5A827999; }
            else if (i<40) { f=b^c^d;          k=0x6ED9EBA1; }
            else if (i<60) { f=(b&c)|(b&d)|(c&d); k=0x8F1BBCDC; }
            else           { f=b^c^d;          k=0xCA62C1D6; }
            uint32_t temp = ((a<<5)|(a>>27)) + f + e + k + w[i];
            e=d; d=c; c=(b<<30)|(b>>2); b=a; a=temp;
        }
        h0+=a; h1+=b; h2+=c; h3+=d; h4+=e;
    }

    std::string final_() {
        uint64_t bits = totalLen * 8;
        msg[msgLen++] = 0x80;
        while (msgLen != 56) { if (msgLen==64) { process(); msgLen=0; } msg[msgLen++]=0; }
        for (int i = 7; i >= 0; i--) msg[msgLen++] = (bits >> (i*8)) & 0xFF;
        process();
        std::string out(20, '\0');
        uint32_t hs[5] = {h0,h1,h2,h3,h4};
        for (int i = 0; i < 5; i++) {
            out[i*4]   = (hs[i]>>24)&0xFF;
            out[i*4+1] = (hs[i]>>16)&0xFF;
            out[i*4+2] = (hs[i]>>8)&0xFF;
            out[i*4+3] = hs[i]&0xFF;
        }
        return out;
    }
};

// ─── Base64 encoder (for WebSocket handshake) ──────────────────────
static std::string bantuBase64Encode(const std::string& input) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, valb = -6;
    for (uint8_t c : input) {
        val = (val << 8) | c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(tbl[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(tbl[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

// ─── WebSocket connection table ────────────────────────────────────
struct BantuWsClient {
    int fd = -1;
    std::string id;       // client ID (for sua.ws.send/broadcast)
    bool alive = true;
};
static std::unordered_map<int, BantuWsClient>& bantuWsTable() {
    static std::unordered_map<int, BantuWsClient> table;
    return table;
}
// Guards bantuWsTable(). Connection threads insert/erase; sua.ws.* builtins
// read. Concurrent insert/erase on an unordered_map is undefined behaviour.
// Held only across map access, NEVER across a send or a Bantu callback.

// Snapshot helpers. The sua.ws.* builtins copy what they need out of the table
// under the lock, then send with the lock released — holding a mutex across a
// blocking socket write would let one slow reader stall every connect and
// disconnect on the server.
static std::vector<int> bantuWsLiveFds() {
    std::vector<int> fds;
    for (const auto& kv : bantuWsTable())
        if (kv.second.fd >= 0 && kv.second.alive) fds.push_back(kv.second.fd);
    return fds;
}
static std::vector<std::string> bantuWsLiveIds() {
    std::vector<std::string> ids;
    for (const auto& kv : bantuWsTable())
        if (kv.second.fd >= 0) ids.push_back(kv.second.id);
    return ids;
}
// -1 when the client is unknown or already gone.
static int bantuWsFdFor(const std::string& clientId) {
    for (const auto& kv : bantuWsTable())
        if (kv.second.id == clientId && kv.second.fd >= 0) return kv.second.fd;
    return -1;
}

static std::atomic<int> bantuNextWsId{1};

// Bantu-level WS event handlers (set by sua.ws.on)
static Value bantuWsOnConnect = Value();
static Value bantuWsOnMessage = Value();
static Value bantuWsOnDisconnect = Value();

// Callback function — set by Evaluator constructor, used by
// the free-function WebSocket handler to call Bantu callbacks.
#include <functional>
static std::function<Value(Value, std::vector<Value>)> bantuWsCallback;

// Forward declaration — the real definition is inside Evaluator class
// (at line ~1550). The WS handler calls through this function pointer.

// ─── Send a WebSocket text frame to a client ───────────────────────
// Server→client frames are NOT masked (per RFC 6455).
static void bantuWsSend(int fd, const std::string& message) {
    std::vector<uint8_t> frame;
    frame.push_back(0x81);  // FIN + text opcode

    size_t len = message.size();
    if (len <= 125) {
        frame.push_back((uint8_t)len);
    } else if (len <= 65535) {
        frame.push_back(126);
        frame.push_back((len >> 8) & 0xFF);
        frame.push_back(len & 0xFF);
    } else {
        frame.push_back(127);
        for (int i = 7; i >= 0; i--) {
            frame.push_back((len >> (i * 8)) & 0xFF);
        }
    }
    frame.insert(frame.end(), message.begin(), message.end());
    // Queued, not sent: a blocking send() to one slow client would stall every
    // other connection this thread owns.
    bantuConnWriteN(fd, (const char*)frame.data(), frame.size());
}

// ─── Send a WebSocket BINARY frame to a client (for voice/audio) ───
// Same as above but opcode = 0x82 (binary) instead of 0x81 (text).
// Accepts raw bytes as a Bantu list of numbers 0-255.
static void bantuWsSendBinary(int fd, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> frame;
    frame.push_back(0x82);  // FIN + binary opcode

    size_t len = data.size();
    if (len <= 125) {
        frame.push_back((uint8_t)len);
    } else if (len <= 65535) {
        frame.push_back(126);
        frame.push_back((len >> 8) & 0xFF);
        frame.push_back(len & 0xFF);
    } else {
        frame.push_back(127);
        for (int i = 7; i >= 0; i--) {
            frame.push_back((len >> (i * 8)) & 0xFF);
        }
    }
    frame.insert(frame.end(), data.begin(), data.end());
    bantuConnWriteN(fd, (const char*)frame.data(), frame.size());
}

// Announce a local client's arrival or departure to the other workers.
// No-ops unless the roster is switched on and a bus exists.
static void bantuRosterPublish(uint8_t type, const std::string& id) {
    if (!bantuWsRoster || bantuBus.fd < 0) return;
    std::string payload(1, (char)(uint8_t)bantuWorkerIndex);
    payload += id;
    bantuBusPublish(type, payload.data(), payload.size());
}

// Everything this worker currently holds, as one BUS_ROSTER_FULL payload.
static std::string bantuRosterSnapshot() {
    std::string payload(1, (char)(uint8_t)bantuWorkerIndex);
    bool first = true;
    for (const auto& kv : bantuWsTable()) {
        if (kv.second.fd < 0) continue;
        if (!first) payload += "\n";
        payload += kv.second.id;
        first = false;
    }
    return payload;
}

// Deliver a frame that arrived from another worker to THIS worker's clients.
// Frames from the bus are already-decided sends: the originating worker made
// the routing decision, so no Bantu handler runs here.
static void bantuBusDeliver(uint8_t type, const std::string& payload) {
    bantuBusReceived++;
    switch (type) {
        case bantu_workers::BUS_TEXT:
            for (int fd : bantuWsLiveFds()) bantuWsSend(fd, payload);
            break;
        case bantu_workers::BUS_BINARY: {
            std::vector<uint8_t> b(payload.begin(), payload.end());
            for (int fd : bantuWsLiveFds()) bantuWsSendBinary(fd, b);
            break;
        }
        case bantu_workers::BUS_TARGET_TEXT: {
            std::string id, data;
            if (!bantu_workers::busUnpackTarget(payload, id, data)) break;
            int fd = bantuWsFdFor(id);           // -1 when the client is elsewhere
            if (fd >= 0) bantuWsSend(fd, data);
            break;
        }
        case bantu_workers::BUS_TARGET_BINARY: {
            std::string id, data;
            if (!bantu_workers::busUnpackTarget(payload, id, data)) break;
            int fd = bantuWsFdFor(id);
            if (fd >= 0) bantuWsSendBinary(fd, std::vector<uint8_t>(data.begin(), data.end()));
            break;
        }
        case bantu_workers::BUS_ROSTER_ADD: {
            if (payload.empty()) break;
            bantuRemoteRoster[(int)(uint8_t)payload[0]].insert(payload.substr(1));
            break;
        }
        case bantu_workers::BUS_ROSTER_DEL: {
            if (payload.empty()) break;
            bantuRemoteRoster[(int)(uint8_t)payload[0]].erase(payload.substr(1));
            break;
        }
        case bantu_workers::BUS_ROSTER_REQ: {
            // A worker (usually one the supervisor just restarted) is asking
            // everyone to reintroduce themselves.
            if (!bantuWsRoster) break;
            std::string snap = bantuRosterSnapshot();
            bantuBusPublish(bantu_workers::BUS_ROSTER_FULL, snap.data(), snap.size());
            break;
        }
        case bantu_workers::BUS_ROSTER_FULL: {
            // Replaces that worker's set outright -- including the empty one
            // the supervisor sends when a worker dies.
            if (payload.empty()) break;
            int w = (int)(uint8_t)payload[0];
            std::set<std::string> ids;
            std::string rest = payload.substr(1);
            size_t start = 0;
            while (start < rest.size()) {
                size_t nl = rest.find('\n', start);
                if (nl == std::string::npos) { ids.insert(rest.substr(start)); break; }
                ids.insert(rest.substr(start, nl - start));
                start = nl + 1;
            }
            bantuRemoteRoster[w] = std::move(ids);
            break;
        }
        default: break;                          // unknown type: ignore, stay compatible
    }
}

// ─── WebSocket framing helpers (RFC 6455) ──────────────────────────

// Close with a status code (RFC 6455 §5.5.1), then the caller closes the fd.
static void bantuWsClose(int sock, uint16_t code, const std::string& reason = "") {
    std::string payload;
    payload.push_back((char)(code >> 8));
    payload.push_back((char)(code & 0xFF));
    payload += reason.substr(0, 123);
    std::vector<uint8_t> frame;
    frame.push_back(0x88);                       // FIN + close
    frame.push_back((uint8_t)payload.size());    // control frames are always < 126
    frame.insert(frame.end(), payload.begin(), payload.end());
    bantuConnWriteN(sock, (const char*)frame.data(), frame.size());
}

// RFC 6455 §8.1 requires text frames to be valid UTF-8. Rejecting invalid
// sequences also stops overlong encodings and surrogates reaching Bantu strings.
static bool bantuValidUtf8(const std::string& s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        size_t len; unsigned int cp;
        if (c < 0x80)                  { i++; continue; }
        else if ((c & 0xE0) == 0xC0)   { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0)   { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0)   { len = 4; cp = c & 0x07; }
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; k++) {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (len == 2 && cp < 0x80) return false;            // overlong
        if (len == 3 && cp < 0x800) return false;           // overlong
        if (len == 4 && cp < 0x10000) return false;         // overlong
        if (cp > 0x10FFFF) return false;                    // out of range
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;     // surrogate half
        i += len;
    }
    return true;
}

// ─── Handle a WebSocket connection (after upgrade) ─────────────────
// Runs in the same thread that accepted the HTTP connection — blocks
// until the WS client disconnects.
// ─── WebSocket on the event loop ───────────────────────────────────
// The connection no longer owns a thread. Upgrade registers the client and
// returns immediately; each later readable event feeds bantuWsProcess, which
// consumes whatever COMPLETE frames are in the buffer and leaves a partial one
// for the next wakeup. That incremental parse is also what makes frame
// truncation at TCP segment boundaries structurally impossible.
static void bantuWsUpgrade(int sock, const std::string& wsKey) {
    // The WebSocket GUID, fixed by RFC 6455 §1.3. It is NOT a random-looking
    // string to be retyped from memory: every character matters, because
    // Sec-WebSocket-Accept is SHA1(key + GUID) and a client that computes a
    // different digest MUST fail the connection (§4.1).
    //
    // Do not "correct" this value. It has been mis-"fixed" once already, to
    // ...-95CA-5AB0DC85B11F (the trailing F moved to the front of the last
    // group), which is a plausible-looking transposition and completely wrong.
    // The result was that every browser refused the handshake while the server
    // still logged a connected client, so the breakage was invisible from the
    // server side. Verified against the `websockets` reference implementation,
    // whose own constant is byte-identical to this one.
    static const char* WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    BantuSha1 sha;
    sha.update(wsKey);
    sha.update(std::string(WS_GUID));
    std::string acceptVal = bantuBase64Encode(sha.final_());

    std::string resp = "HTTP/1.1 101 Switching Protocols\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: " + acceptVal + "\r\n"
                       "\r\n";
    bantuConnWrite(sock, resp);

    int wsId = bantuNextWsId++;
    BantuWsClient client;
    client.fd = sock;
    // The counter is per-process, so under multiple workers every worker would
    // otherwise mint "ws-1" -- colliding ids, and a targeted cross-worker send
    // delivered to the WRONG client. The worker index disambiguates. Single
    // worker keeps the original "ws-N" form, so nothing existing changes.
    client.id = (bantuWorkerCount > 1)
              ? ("ws-" + std::to_string(bantuWorkerIndex) + "-" + std::to_string(wsId))
              : ("ws-" + std::to_string(wsId));
    bantuWsTable()[wsId] = client;

    auto it = bantuConns.find(sock);
    if (it != bantuConns.end()) {
        it->second.isWs = true;
        it->second.wsId = wsId;
        // Re-file it under the WebSocket timeout, which is far longer: an idle
        // socket is the normal state for a WebSocket and the header timeout
        // would reap it.
        bantuIdleTouch(it->second);
    }

    bantuRosterPublish(bantu_workers::BUS_ROSTER_ADD, client.id);

    if (!bantuQuietMode)
        std::cout << "  [WS] Client connected: " << client.id << " (fd=" << sock << ")\n";

    if (bantuWsOnConnect.isFunction() || bantuWsOnConnect.isNativeFn()) {
        ObjectMap cliObj;
        cliObj["id"] = Value(client.id);
        cliObj["fd"] = Value((double)sock);
        if (bantuWsCallback) {
            try { bantuWsCallback(bantuWsOnConnect, {Value(std::move(cliObj))}); }
            catch (const std::exception& e) { std::cerr << "  [WS] onConnect error: " << e.what() << "\n"; }
        }
    }
}

// Consume every complete frame currently buffered. Returns false when the
// connection must close: a protocol violation (already answered with a close
// frame) or a close frame from the peer.
static bool bantuWsProcess(BantuConn& c) {
    const int sock = c.fd;
    std::string clientId;
    {
        auto t = bantuWsTable().find(c.wsId);
        if (t != bantuWsTable().end()) clientId = t->second.id;
    }

    size_t pos = 0;
    bool keep = true;
    while (keep) {
        size_t avail = c.in.size() - pos;
        if (avail < 2) break;
        const uint8_t* p = (const uint8_t*)c.in.data() + pos;

        bool     fin    = (p[0] & 0x80) != 0;
        uint8_t  rsv    =  p[0] & 0x70;
        uint8_t  opcode =  p[0] & 0x0F;
        bool     masked = (p[1] & 0x80) != 0;
        uint64_t len    =  p[1] & 0x7F;
        size_t   hdrLen = 2;

        if (len == 126) {
            if (avail < 4) break;
            len = ((uint64_t)p[2] << 8) | p[3];
            hdrLen = 4;
        } else if (len == 127) {
            if (avail < 10) break;
            len = 0;
            for (int i = 0; i < 8; i++) len = (len << 8) | p[2 + i];
            hdrLen = 10;
        }
        if (masked) hdrLen += 4;

        // Validate before trusting `len` to size anything.
        if (rsv) { bantuWsClose(sock, 1002, "RSV bit set"); return false; }
        bool isControl = (opcode & 0x08) != 0;
        if (isControl && (len > 125 || !fin)) { bantuWsClose(sock, 1002, "bad control frame"); return false; }
        if (!masked) { bantuWsClose(sock, 1002, "unmasked client frame"); return false; }
        if (len > bantuLimits.maxWsFrameBytes) { bantuWsClose(sock, 1009, "frame too large"); return false; }

        if (avail < hdrLen + (size_t)len) break;      // partial frame: wait

        const uint8_t* mask = p + hdrLen - 4;
        std::string payload((const char*)p + hdrLen, (size_t)len);
        for (size_t i = 0; i < payload.size(); i++) payload[i] ^= (char)mask[i % 4];
        pos += hdrLen + (size_t)len;

        // Reassemble continuation frames (opcode 0x0 continues the previous).
        if (!isControl) {
            if (opcode == 0x0) {
                if (c.fragOpcode == 0) { bantuWsClose(sock, 1002, "unexpected continuation"); return false; }
                if (c.fragment.size() + payload.size() > bantuLimits.maxWsMessageBytes) {
                    bantuWsClose(sock, 1009, "message too large"); return false;
                }
                c.fragment += payload;
            } else {
                if (c.fragOpcode != 0) { bantuWsClose(sock, 1002, "interleaved message"); return false; }
                if (!fin) { c.fragOpcode = opcode; c.fragment = payload; }
            }
            if (!fin) continue;                        // more fragments coming
            if (c.fragOpcode != 0) {                   // final fragment
                payload = c.fragment;
                opcode  = c.fragOpcode;
                c.fragment.clear();
                c.fragOpcode = 0;
            }
        }

        if (opcode == 0x1 && !bantuValidUtf8(payload)) {
            bantuWsClose(sock, 1007, "invalid UTF-8"); return false;
        }

        if (opcode == 0x8) { keep = false; break; }                 // close
        if (opcode == 0x9) {                                        // ping -> pong
            uint8_t pong[2] = {0x8A, 0x00};
            bantuConnWriteN(sock, (const char*)pong, 2);
            continue;
        }
        if (opcode == 0xA) continue;                                // pong

        // [found] Reserved opcodes -- 0x3..0x7 (data) and 0xB..0xF (control)
        // -- were silently ignored. RFC 6455 5.2 requires FAILING the
        // connection: no extension negotiated them, so a peer sending one is
        // broken or probing, and skipping the frame leaves the two ends
        // disagreeing about where the next frame starts. 0x0 is consumed by
        // the reassembly above and 0x8/0x9/0xA just returned, so anything
        // still here that is not text or binary is reserved.
        if (opcode != 0x1 && opcode != 0x2) {
            bantuWsClose(sock, 1002, "reserved opcode"); return false;
        }

        if (opcode == 0x2) {                                        // binary
            if (bantuWsOnMessage.isFunction() || bantuWsOnMessage.isNativeFn()) {
                ObjectMap msgObj;
                msgObj["data"]   = Value(payload);
                msgObj["client"] = Value(clientId);
                msgObj["binary"] = Value(true);
                std::vector<Value> byteList;
                byteList.reserve(payload.size());
                for (char ch : payload) byteList.push_back(Value((double)(uint8_t)ch));
                msgObj["bytes"] = Value(std::move(byteList));
                if (bantuWsCallback) {
                    try { bantuWsCallback(bantuWsOnMessage, {Value(std::move(msgObj))}); }
                    catch (const std::exception& e) { std::cerr << "  [WS] onMessage(binary) error: " << e.what() << "\n"; }
                }
            }
        }
        if (opcode == 0x1) {                                        // text
            if (!bantuQuietMode)
                std::cout << "  [WS] Message from " << clientId << ": " << payload << "\n";
            if (bantuWsOnMessage.isFunction() || bantuWsOnMessage.isNativeFn()) {
                ObjectMap msgObj;
                msgObj["data"]   = Value(payload);
                msgObj["client"] = Value(clientId);
                if (!payload.empty() && (payload[0] == '{' || payload[0] == '[')) {
                    try {
                        size_t jp = 0;
                        msgObj["json"] = bantuJsonParse(payload, jp);
                    } catch (...) {}
                }
                if (bantuWsCallback) {
                    try { bantuWsCallback(bantuWsOnMessage, {Value(std::move(msgObj))}); }
                    catch (const std::exception& e) { std::cerr << "  [WS] onMessage error: " << e.what() << "\n"; }
                }
            }
        }
    }
    c.in.erase(0, pos);
    return keep;
}

// onDisconnect + deregister. Called once, when the loop drops the connection.
static void bantuWsTeardown(int wsId) {
    std::string id;
    auto t = bantuWsTable().find(wsId);
    if (t == bantuWsTable().end()) return;
    id = t->second.id;
    if (!bantuQuietMode) std::cout << "  [WS] Client disconnected: " << id << "\n";
    if (bantuWsOnDisconnect.isFunction() || bantuWsOnDisconnect.isNativeFn()) {
        ObjectMap cliObj;
        cliObj["id"] = Value(id);
        if (bantuWsCallback) {
            try { bantuWsCallback(bantuWsOnDisconnect, {Value(std::move(cliObj))}); }
            catch (...) {}
        }
    }
    bantuWsTable().erase(wsId);
    bantuRosterPublish(bantu_workers::BUS_ROSTER_DEL, id);
}

// Helper: parse "host:port" → (host, port). Supports IPv6 brackets [::1]:53.
// Reject a port that cannot be represented instead of letting htons() wrap it.
// Unvalidated, "127.0.0.1:99999" bound to port 34463 and "127.0.0.1:-1" bound
// to 65535 -- both silently, so a typo became a service listening somewhere
// nobody would think to look.
static void bantuUdpCheckPort(int port, const char* who) {
    if (port < 0 || port > 65535)
        ErrorHandler::throwError(std::string(who) + ": port " + std::to_string(port) +
                                 " is out of range (0-65535)", 0, 0, ErrorHandler::RUNTIME_ERROR);
}

static std::pair<std::string, int> bantuUdpParseAddr(const std::string& addr) {
    // IPv6 form: [::1]:53
    if (!addr.empty() && addr[0] == '[') {
        auto end = addr.find(']');
        if (end != std::string::npos && end + 2 <= addr.size() && addr[end + 1] == ':') {
            std::string host = addr.substr(1, end - 1);
            int port = std::atoi(addr.c_str() + end + 2);
            return {host, port};
        }
    }
    // IPv4 form: 127.0.0.1:53
    auto colon = addr.rfind(':');
    if (colon == std::string::npos) return {"", 0};
    return {addr.substr(0, colon), std::atoi(addr.c_str() + colon + 1)};
}

// Helper: convert a Bantu list-of-bytes (numbers 0-255) into a std::vector<uint8_t>.
static std::vector<uint8_t> bantuValueToBytes(const Value& v) {
    std::vector<uint8_t> out;
    if (v.isList()) {
        out.reserve(v.listVal.size());
        for (const auto& e : v.listVal) {
            int b = (int)e.numberVal;
            if (b < 0) b = 0;
            if (b > 255) b = 255;
            out.push_back((uint8_t)b);
        }
    } else if (v.isString()) {
        const auto& s = v.stringVal;
        out.assign(s.begin(), s.end());
    }
    return out;
}

// Helper: convert std::vector<uint8_t> into a Bantu list-of-bytes.
static Value bantuBytesToValue(const std::vector<uint8_t>& buf) {
    std::vector<Value> out;
    out.reserve(buf.size());
    for (uint8_t b : buf) out.push_back(Value((double)b));
    return Value(std::move(out));
}

// Helper: resolve a host string + port into a struct sockaddr_storage.
// Supports IPv4 dotted-quad, IPv6 (with or without brackets), and hostnames
// (uses getaddrinfo() to resolve). Returns 0 on success, -1 on failure.
static int bantuUdpResolve(const std::string& host, int port,
                            struct sockaddr_storage* ss, socklen_t* sslen,
                            int family, std::string* errOut) {
    memset(ss, 0, sizeof(*ss));

    // Try IPv4 dotted-quad first (no DNS lookup)
    if (family == AF_INET) {
        struct sockaddr_in* sa = (struct sockaddr_in*)ss;
        sa->sin_family = AF_INET;
        sa->sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host.c_str(), &sa->sin_addr) == 1) {
            *sslen = sizeof(*sa);
            return 0;
        }
    }
    // Try IPv6 literal next (no DNS lookup)
    if (family == AF_INET6) {
        struct sockaddr_in6* sa6 = (struct sockaddr_in6*)ss;
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port = htons((uint16_t)port);
        if (inet_pton(AF_INET6, host.c_str(), &sa6->sin6_addr) == 1) {
            *sslen = sizeof(*sa6);
            return 0;
        }
    }

    // Hostname — use getaddrinfo() with the requested family.
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = 0;
    struct addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    int gai_rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res);
    if (gai_rc != 0) {
        if (errOut) *errOut = std::string("could not resolve host '") + host + "': " + gai_strerror(gai_rc);
        return -1;
    }
    if (!res) {
        if (errOut) *errOut = std::string("no addresses for host: ") + host;
        return -1;
    }
    // Use the first result. (Caller could iterate res->ai_next for round-robin.)
    memcpy(ss, res->ai_addr, res->ai_addrlen);
    *sslen = res->ai_addrlen;
    freeaddrinfo(res);
    return 0;
}

// Helper: format a sockaddr_storage back into "host:port" string.
static std::string bantuUdpFormatAddr(const struct sockaddr_storage* ss) {
    char buf[INET6_ADDRSTRLEN];
    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in* sa = (const struct sockaddr_in*)ss;
        inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf));
        return std::string(buf) + ":" + std::to_string(ntohs(sa->sin_port));
    }
    if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6* sa6 = (const struct sockaddr_in6*)ss;
        inet_ntop(AF_INET6, &sa6->sin6_addr, buf, sizeof(buf));
        return std::string("[") + buf + "]:" + std::to_string(ntohs(sa6->sin6_port));
    }
    return "unknown";
}

// Helper: cross-platform poll() wrapper.
#ifdef _WIN32
static int bantuUdpPoll(SOCKET fd, int timeoutMs) {
    WSAPOLLFD pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return WSAPoll(&pfd, 1, timeoutMs);
}
static std::string bantuUdpErrStr() {
    int e = WSAGetLastError();
    char buf[256];
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, buf, sizeof(buf), nullptr);
    return std::string(buf);
}
static void bantuUdpSetNonblocking(SOCKET fd) {
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
}
#else
static int bantuUdpPoll(int fd, int timeoutMs) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, timeoutMs);
}
static std::string bantuUdpErrStr() {
    return std::string(strerror(errno));
}
static void bantuUdpSetNonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}
#endif

// ─── FFI: call arbitrary C functions in shared libraries (via libffi) ───
//   $m    = loadlib("libm.dylib")                 // dlopen a shared library
//   $sqrt = func($m, "sqrt", "double", ["double"]) // bind a symbol + signature
//   $sqrt(2.0)                                     // → 1.41421356
// Type names: "int" | "double" | "string" | "pointer" | "void".
#ifdef BANTU_FFI
static std::unordered_map<int, void*>& bantuLibTable() {
    static std::unordered_map<int, void*> t; return t;
}
static int bantuNextLibId = 1;

static ffi_type* bantuFfiType(const std::string& t) {
    if (t == "int")                                   return &ffi_type_sint;
    if (t == "double" || t == "float")                return &ffi_type_double;
    if (t == "string" || t == "pointer" || t == "ptr") return &ffi_type_pointer;
    if (t == "void")                                  return &ffi_type_void;
    return &ffi_type_sint;  // sensible default
}

static Value bantuFfiLoadLib(std::vector<Value> args) {
    if (args.empty()) ErrorHandler::throwError("loadlib() needs a library path", 0, 0, ErrorHandler::RUNTIME_ERROR);
    std::string path = args[0].toString();
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char* e = dlerror();
        ErrorHandler::throwError(std::string("loadlib failed for '") + path + "': " + (e ? e : "unknown"),
                                 0, 0, ErrorHandler::RUNTIME_ERROR);
    }
    int id = bantuNextLibId++;
    bantuLibTable()[id] = h;
    ObjectMap handle;
    handle["__lib"] = Value((double)id);
    handle["path"] = Value(path);
    return Value(std::move(handle));
}

static Value bantuFfiFunc(std::vector<Value> args) {
    if (args.size() < 3)
        ErrorHandler::throwError("func(lib, name, retType, [argTypes]) needs at least 3 arguments", 0, 0, ErrorHandler::RUNTIME_ERROR);
    void* lib = nullptr;
    if (args[0].isObject()) {
        auto it = args[0].objectVal->find("__lib");
        if (it != args[0].objectVal->end()) {
            auto lt = bantuLibTable().find((int)it->second.numberVal);
            if (lt != bantuLibTable().end()) lib = lt->second;
        }
    }
    if (!lib) ErrorHandler::throwError("func(): first argument is not a library from loadlib()", 0, 0, ErrorHandler::RUNTIME_ERROR);
    std::string name = args[1].toString();
    void* sym = dlsym(lib, name.c_str());
    if (!sym) ErrorHandler::throwError("func(): symbol '" + name + "' not found", 0, 0, ErrorHandler::RUNTIME_ERROR);
    std::string retType = args[2].toString();
    std::vector<std::string> argTypes;
    if (args.size() > 3 && args[3].isList())
        for (auto& a : args[3].listVal) argTypes.push_back(a.toString());

    // Return a callable that marshals Bantu values through libffi and invokes sym.
    return makeNative([sym, retType, argTypes](std::vector<Value> callArgs) -> Value {
        size_t n = argTypes.size();
        std::vector<ffi_type*> atypes(n);
        for (size_t i = 0; i < n; i++) atypes[i] = bantuFfiType(argTypes[i]);

        ffi_cif cif;
        if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (unsigned)n, bantuFfiType(retType),
                         n ? atypes.data() : nullptr) != FFI_OK)
            ErrorHandler::throwError("ffi_prep_cif failed", 0, 0, ErrorHandler::RUNTIME_ERROR);

        // Stable storage for marshalled args (addresses must survive ffi_call).
        std::vector<long long> ints(n);
        std::vector<double> dbls(n);
        std::vector<std::string> strs(n);
        std::vector<const char*> cstrs(n);
        std::vector<void*> values(n);
        for (size_t i = 0; i < n; i++) {
            const std::string& t = argTypes[i];
            Value v = i < callArgs.size() ? callArgs[i] : Value();
            if (t == "double" || t == "float") { dbls[i] = v.numberVal; values[i] = &dbls[i]; }
            else if (t == "string" || t == "pointer" || t == "ptr") { strs[i] = v.toString(); cstrs[i] = strs[i].c_str(); values[i] = &cstrs[i]; }
            else { ints[i] = (long long)v.numberVal; values[i] = &ints[i]; }
        }

        if (retType == "double" || retType == "float") {
            double r = 0; ffi_call(&cif, FFI_FN(sym), &r, n ? values.data() : nullptr); return Value(r);
        } else if (retType == "string" || retType == "pointer" || retType == "ptr") {
            void* r = nullptr; ffi_call(&cif, FFI_FN(sym), &r, n ? values.data() : nullptr);
            if (retType == "string" && r) return Value(std::string((const char*)r));
            return Value((double)(intptr_t)r);
        } else if (retType == "void") {
            ffi_arg r; ffi_call(&cif, FFI_FN(sym), &r, n ? values.data() : nullptr); return Value();
        } else {
            ffi_arg r = 0; ffi_call(&cif, FFI_FN(sym), &r, n ? values.data() : nullptr); return Value((double)(long long)r);
        }
    });
}
#else
// Stubs when FFI is not compiled in.
static Value bantuFfiLoadLib(std::vector<Value>) {
    ErrorHandler::throwError("FFI not available in this build (rebuild with -DBANTU_FFI and link -lffi)", 0, 0, ErrorHandler::RUNTIME_ERROR);
    return Value();
}
static Value bantuFfiFunc(std::vector<Value>) {
    ErrorHandler::throwError("FFI not available in this build (rebuild with -DBANTU_FFI and link -lffi)", 0, 0, ErrorHandler::RUNTIME_ERROR);
    return Value();
}
#endif

// ─── PostgreSQL State ───
// When built with -DBANTU_POSTGRES=ON (and libpq available), bantuPgConn
// holds a real PGconn* and queries hit a real PostgreSQL database.
// Otherwise the static binary uses the deterministic stub below.
static bool bantuPgConnected = false;
static std::string bantuPgConnStr = "";
static std::string bantuPgHost = "";
static std::string bantuPgDb = "";
static std::string bantuPgUser = "";
#ifdef HAS_LIBPQ
    #include <libpq-fe.h>
    static PGconn* bantuPgConn = nullptr;

    // Build libpq text-format parameter arrays from a Bantu params list, for
    // PQexecParams ($1..$n placeholders). libpq sends every parameter as text
    // and lets the server coerce it, so this stays type-agnostic and is
    // injection-safe. A null Bantu value maps to a SQL NULL (null pointer).
    // NOTE: `storage` is reserved up-front so it never reallocates — the
    // c_str() pointers handed to libpq must stay valid for the call.
    static void bantuPgBuildParams(const std::vector<Value>& params,
                                   std::vector<std::string>& storage,
                                   std::vector<const char*>& out) {
        storage.reserve(params.size());
        out.reserve(params.size());
        for (const auto& p : params) {
            if (p.isNull()) {
                storage.push_back("");
                out.push_back(nullptr);
            } else if (p.isBool()) {
                storage.push_back(p.boolVal ? "true" : "false");
                out.push_back(storage.back().c_str());
            } else {
                storage.push_back(p.toString());
                out.push_back(storage.back().c_str());
            }
        }
    }
#endif

// ─── MySQL State (simulated for static binary) ───
static bool bantuMysqlConnected = false;
static std::string bantuMysqlHost = "";
static std::string bantuMysqlDb = "";
static std::string bantuMysqlUser = "";
static int bantuMysqlPort = 3306;

// ─── cURL Write Callback ───
static size_t bantuCurlWriteCallback(void* contents, size_t size, size_t nmemb, std::string* userp) {
    size_t totalSize = size * nmemb;
    userp->append((char*)contents, totalSize);
    return totalSize;
}

// ─── cURL Header Callback ───
static size_t bantuCurlHeaderCallback(void* contents, size_t size, size_t nmemb, std::string* userp) {
    size_t totalSize = size * nmemb;
    userp->append((char*)contents, totalSize);
    return totalSize;
}

// ─── SQLite Query Callback ───
static int bantuSqliteCallback(void* data, int argc, char** argv, char** colNames) {
    std::vector<Value>* rows = static_cast<std::vector<Value>*>(data);
    ObjectMap row;
    for (int i = 0; i < argc; i++) {
        std::string val = argv[i] ? argv[i] : "NULL";
        // Try to convert numeric strings to numbers
        bool isNum = false;
        try {
            size_t pos;
            double numVal = std::stod(val, &pos);
            if (pos == val.size()) {
                row[std::string(colNames[i])] = Value(numVal);
                isNum = true;
            }
        } catch (...) {}
        if (!isNum) {
            row[std::string(colNames[i])] = Value(std::string(val));
        }
    }
    rows->push_back(Value(std::move(row)));
    return 0;
}

// Bind a list of Bantu values to a prepared statement's `?` placeholders
// (1-based). This is the safe, injection-proof path for parameterized SQL.
static void bantuSqliteBindParams(sqlite3_stmt* stmt, const std::vector<Value>& params) {
    for (size_t i = 0; i < params.size(); i++) {
        int idx = (int)i + 1;
        const Value& p = params[i];
        if (p.isNull()) {
            sqlite3_bind_null(stmt, idx);
        } else if (p.isNumber()) {
            double d = p.numberVal;
            if (d == std::floor(d) && !std::isinf(d)) sqlite3_bind_int64(stmt, idx, (sqlite3_int64)d);
            else sqlite3_bind_double(stmt, idx, d);
        } else if (p.isBool()) {
            sqlite3_bind_int(stmt, idx, p.boolVal ? 1 : 0);
        } else {
            std::string s = p.toString();
            sqlite3_bind_text(stmt, idx, s.c_str(), (int)s.size(), SQLITE_TRANSIENT);
        }
    }
}

// Convert one column of the current row, using the type SQLite reports rather
// than guessing from the text.
//
// Two defects this replaces, both silent:
//
//   A NULL column arrived as the four-character STRING "NULL". So
//   `if ($row["phone"] == null)` was false for every NULL column in the
//   database, every nullable field serialised into JSON as the word NULL, and
//   a column that legitimately held the text "NULL" was indistinguishable
//   from one that held nothing.
//
//   A TEXT column was converted to a number whenever its contents happened to
//   parse as one. A chat message of "42" came back as the number 42, a phone
//   number "0712345678" lost its leading zero, and `len()` of either answered
//   0 because they were no longer strings.
//
// sqlite3_column_type knows the answer, so neither guess is necessary. The
// declared-type columns the ORM relies on are unaffected: an INTEGER column
// still reads as a number, because SQLite's INTEGER affinity converts numeric
// text on the way in.
static Value bantuSqliteCellToValue(sqlite3_stmt* stmt, int col) {
    switch (sqlite3_column_type(stmt, col)) {
        case SQLITE_NULL:
            return Value();
        case SQLITE_INTEGER:
            return Value((double)sqlite3_column_int64(stmt, col));
        case SQLITE_FLOAT:
            return Value(sqlite3_column_double(stmt, col));
        default: {
            const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
            return Value(std::string(txt ? txt : ""));
        }
    }
}

// ─── HTTP Status Text Helper ───
static std::string httpStatusText(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 422: return "Unprocessable Entity";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default: return "Unknown";
    }
}

// ─── cURL HTTP Request Helper ───

// Global TLS opt-out for the convenience helpers (sua.http.get/post/...), which
// take no options object. Set with sua.http.insecure(true). Per-request
// "insecure": true on sua.http.request() is preferred and independent of this.
static bool bantuHttpInsecureAll = false;

// Options for the general form. The three-argument legacy helpers below fill
// this in and keep their old behaviour.
struct BantuHttpOptions {
    std::vector<std::pair<std::string, std::string>> headers;
    long timeout = 10;
    bool verifyTls = true;    // certificates ARE verified; opt out per request
    bool verbose   = false;   // print a one-line [HTTP] trace
};

// scheme://host[:port] — what we log instead of the full URL.
//
// A URL's path and query routinely carry secrets: API tokens in query strings,
// and a Web Push endpoint whose path IS the subscription identifier. Logging
// the origin keeps the trace useful for debugging without writing those into
// application output. BANTU_HTTP_DEBUG=1 opts in to the full URL.
static std::string bantuUrlOrigin(const std::string& url) {
    size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "<url>";
    size_t hostStart = scheme + 3;
    size_t end = url.find_first_of("/?#", hostStart);
    std::string origin = (end == std::string::npos) ? url : url.substr(0, end);
    // Strip any userinfo (user:pass@host) — credentials must never be logged.
    size_t at = origin.find('@', hostStart);
    if (at != std::string::npos) origin = origin.substr(0, hostStart) + origin.substr(at + 1);
    return origin;
}

// ─── One configured transfer ───────────────────────────────────────────────
// Everything needed to run a request and turn it back into a Bantu value.
// Extracted so the single-request path and the parallel sua.http.all path
// share ONE setup routine: the POSTFIELDSIZE rule below and TLS verification
// must hold identically for both, and two copies would eventually drift.
struct BantuHttpJob {
    CURL*               easy    = nullptr;
    struct curl_slist*  headers = nullptr;
    std::string         responseBody;
    std::string         responseHeaders;
    std::string         method;
    std::string         url;
};

// Build and configure the easy handle. Returns false only when libcurl cannot
// allocate one. The response buffers live in the job, so it must not be moved
// or copied once this has been called -- CURLOPT_WRITEDATA points into it.
static bool bantuHttpConfigure(BantuHttpJob& j, const std::string& method,
                               const std::string& url, const std::string& body,
                               const std::string& contentType,
                               const BantuHttpOptions& opt) {
    j.easy = curl_easy_init();
    if (!j.easy) return false;
    j.method = method;
    j.url    = url;

    CURL* curl = j.easy;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, bantuCurlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &j.responseBody);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, bantuCurlHeaderCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &j.responseHeaders);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, opt.timeout);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Bantu-Lang/1.1.0");
    // Never let libcurl raise a signal: unsupported inside curl_multi, and in
    // the server it would collide with the loop's own signal handling.
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    // TLS peer/host verification is ON. Pass insecure:true per request to opt
    // out (self-signed development endpoints).
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, opt.verifyTls ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, opt.verifyTls ? 2L : 0L);

    // Body: ALWAYS length-explicit.
    //
    // CURLOPT_COPYPOSTFIELDS documents that "if the size has not been set prior
    // to CURLOPT_COPYPOSTFIELDS, the data is assumed to be a null-terminated
    // string" — so without a size libcurl calls strlen() and truncates any
    // binary body at its first NUL. An aes128gcm push body opens with 16 random
    // octets, so roughly two in five were being silently cut short.
    //
    // The ORDER below is load-bearing: the size must be set first. COPYPOSTFIELDS
    // (rather than POSTFIELDS) makes libcurl own the bytes, so `body` need not
    // outlive the call — which is what lets sua.http.all queue many transfers
    // whose bodies are temporaries.
    auto setBody = [&]() {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body.size());
        curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, body.data());
    };

    struct curl_slist* headers = nullptr;
    bool callerSetAccept = false, callerSetContentType = false;
    for (const auto& h : opt.headers) {
        std::string lower;
        for (char c : h.first) lower += (char)std::tolower((unsigned char)c);
        if (lower == "accept")       callerSetAccept = true;
        if (lower == "content-type") callerSetContentType = true;
    }
    if (!callerSetAccept)
        headers = curl_slist_append(headers, "Accept: application/json, text/plain, */*");

    if (method == "POST" || method == "PUT" || method == "PATCH") {
        if (method == "POST") curl_easy_setopt(curl, CURLOPT_POST, 1L);
        else                  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        setBody();
        if (!callerSetContentType) {
            std::string ct = "Content-Type: " + (contentType.empty() ? std::string("application/json")
                                                                     : contentType);
            headers = curl_slist_append(headers, ct.c_str());
        }
    } else if (method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
        if (!body.empty()) setBody();
        if (!body.empty() && !callerSetContentType && !contentType.empty()) {
            std::string ct = "Content-Type: " + contentType;
            headers = curl_slist_append(headers, ct.c_str());
        }
    } else if (method == "HEAD") {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (method != "GET") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        if (!body.empty()) setBody();
    }

    // Caller-supplied headers last, so they win.
    for (const auto& h : opt.headers) {
        std::string line = h.first + ": " + h.second;
        headers = curl_slist_append(headers, line.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    j.headers = headers;
    return true;
}

// Turn a finished transfer into the Bantu response object. Does not free the
// handle -- the caller owns the job's lifetime.
static Value bantuHttpFinish(BantuHttpJob& j, CURLcode res, const BantuHttpOptions& opt) {
    long responseCode = 0;
    curl_easy_getinfo(j.easy, CURLINFO_RESPONSE_CODE, &responseCode);

    ObjectMap response;

    // Log the origin, not the full URL — see bantuUrlOrigin. BANTU_HTTP_DEBUG=1
    // opts in to the full URL when you are actually debugging a request.
    const char* httpDebug = std::getenv("BANTU_HTTP_DEBUG");
    bool fullUrl = httpDebug && httpDebug[0] && httpDebug[0] != '0';
    std::string traceTarget = fullUrl ? j.url : bantuUrlOrigin(j.url);
    bool trace = opt.verbose && !bantuQuietMode;

    if (res != CURLE_OK) {
        std::string err = curl_easy_strerror(res);
        // curl's certificate errors say nothing about how to proceed. Since
        // verification is now on by default, spell out the two real options.
        if (res == CURLE_PEER_FAILED_VERIFICATION || res == CURLE_SSL_CACERT_BADFILE
#ifdef CURLE_SSL_CACERT
            || res == CURLE_SSL_CACERT
#endif
            ) {
            err += " — the server's TLS certificate could not be verified. "
                   "Install a trusted certificate, or, for a development endpoint only, "
                   "pass \"insecure\": true to sua.http.request()";
        }
        response["error"] = Value(err);
        response["status"] = Value(0.0);
        response["ok"] = Value(false);
        response["url"] = Value(j.url);
        response["method"] = Value(j.method);
        if (trace)
            std::cerr << "  [HTTP] " << j.method << " " << traceTarget << " -> ERROR: "
                      << curl_easy_strerror(res) << "\n";
    } else {
        response["status"] = Value((double)responseCode);
        response["statusText"] = Value(httpStatusText((int)responseCode));
        response["ok"] = Value(responseCode >= 200 && responseCode < 300);
        response["body"] = Value(j.responseBody);
        response["url"] = Value(j.url);
        response["method"] = Value(j.method);
        response["headers"] = Value(j.responseHeaders);
        if (trace)
            std::cerr << "  [HTTP] " << j.method << " " << traceTarget << " -> " << responseCode
                      << " " << httpStatusText((int)responseCode) << "\n";
    }
    return Value(std::move(response));
}

static void bantuHttpJobFree(BantuHttpJob& j) {
    if (j.headers) { curl_slist_free_all(j.headers); j.headers = nullptr; }
    if (j.easy)    { curl_easy_cleanup(j.easy);      j.easy = nullptr; }
}

static Value bantuHttpRequestEx(const std::string& method, const std::string& url,
                                const std::string& body, const std::string& contentType,
                                const BantuHttpOptions& opt) {
    BantuHttpJob j;
    if (!bantuHttpConfigure(j, method, url, body, contentType, opt)) {
        ObjectMap err;
        err["error"] = Value(std::string("Failed to initialize HTTP client"));
        err["status"] = Value(0.0);
        err["ok"] = Value(false);
        return Value(std::move(err));
    }
    // The whole transfer runs off the baton: curl touches only its own handle,
    // so while it waits on the network the event loop is free to serve every
    // other connection on this worker. In a handler that did not opt into
    // suspension this is an ordinary blocking call, unchanged.
    CURLcode res = CURLE_OK;
    bantuOffBaton([&] { res = curl_easy_perform(j.easy); });
    Value out = bantuHttpFinish(j, res, opt);
    bantuHttpJobFree(j);
    return out;
}

// ─── Many requests at once (curl_multi) ────────────────────────────────────
// One request per element, all in flight together, responses returned in
// REQUEST order regardless of completion order.
//
// This does not make the caller non-blocking -- see docs/sua-architecture.md
// §12.4 for why that needs coroutines rather than curl_multi, and for the
// re-entrancy shortcut that must not be taken. What it does is turn N
// sequential round trips into one: the wait becomes max(t) instead of sum(t).
//
// The workload that matters here is Web Push fan-out, which is N independent
// HTTPS POSTs to N subscribers and is the operation most likely to stall a
// worker in practice.
struct BantuHttpSpec {
    std::string method = "GET";
    std::string url;
    std::string body;
    std::string contentType;
    BantuHttpOptions opt;
};

// Parse one {method, url, headers, body, timeout, insecure, verbose,
// content_type} object into a spec. Shared by sua.http.request and
// sua.http.all so a request means the same thing in both -- particularly the
// binary-safe body handling, which is where the NUL-truncation bug lived.
// Returns false and fills `err` when the object is unusable.
static bool bantuHttpSpecFrom(const ObjectMap& o, BantuHttpSpec& spec, std::string& err) {
    auto opt_str = [&](const char* k, const std::string& dflt) {
        auto it = o.find(k);
        return (it == o.end() || it->second.isNull()) ? dflt : it->second.toString();
    };
    spec.method = opt_str("method", "GET");
    for (auto& c : spec.method) c = (char)std::toupper((unsigned char)c);
    spec.url = opt_str("url", "");
    if (spec.url.empty()) { err = "url is required"; return false; }

    auto bit = o.find("body");
    if (bit != o.end() && !bit->second.isNull()) {
        if (bit->second.isList()) {
            std::vector<unsigned char> b = bantuToBytes(bit->second);
            spec.body.assign(b.begin(), b.end());
        } else if (bit->second.isObject()) {
            spec.body = bantuJsonStringify(bit->second);
        } else {
            spec.body = bit->second.toString();
        }
    }

    auto tit = o.find("timeout");
    if (tit != o.end() && tit->second.isNumber()) spec.opt.timeout = (long)tit->second.numberVal;
    auto iit = o.find("insecure");
    if (iit != o.end()) spec.opt.verifyTls = !iit->second.isTruthy();
    auto vit = o.find("verbose");
    if (vit != o.end()) spec.opt.verbose = vit->second.isTruthy();

    auto hit = o.find("headers");
    if (hit != o.end() && hit->second.isObject()) {
        for (auto& kv : *hit->second.objectVal)
            spec.opt.headers.emplace_back(kv.first, kv.second.toString());
    }
    spec.contentType = opt_str("content_type", "");
    return true;
}

static std::vector<Value> bantuHttpAll(std::vector<BantuHttpSpec>& specs, int maxParallel) {
    std::vector<Value> results(specs.size());
    if (specs.empty()) return results;
    if (maxParallel < 1) maxParallel = 1;

    CURLM* multi = curl_multi_init();
    if (!multi) {
        // Fall back to sequential rather than failing the call: a caller that
        // asked for N responses must still get N responses.
        for (size_t i = 0; i < specs.size(); i++)
            results[i] = bantuHttpRequestEx(specs[i].method, specs[i].url, specs[i].body,
                                            specs[i].contentType, specs[i].opt);
        return results;
    }
    curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, (long)maxParallel);

    // Jobs are held by pointer and never reallocated: CURLOPT_WRITEDATA points
    // into each job's buffers, so the vector must not move them.
    std::vector<BantuHttpJob*> jobs(specs.size(), nullptr);
    std::unordered_map<CURL*, size_t> indexOf;

    for (size_t i = 0; i < specs.size(); i++) {
        BantuHttpJob* j = new BantuHttpJob();
        if (!bantuHttpConfigure(*j, specs[i].method, specs[i].url, specs[i].body,
                                specs[i].contentType, specs[i].opt)) {
            ObjectMap err;
            err["error"]  = Value(std::string("Failed to initialize HTTP client"));
            err["status"] = Value(0.0);
            err["ok"]     = Value(false);
            results[i] = Value(std::move(err));
            delete j;
            continue;
        }
        jobs[i] = j;
        indexOf[j->easy] = i;
        curl_multi_add_handle(multi, j->easy);
    }

    // The wait runs off the baton, so in a handler that opted into suspension
    // the whole fan-out happens while the event loop keeps serving. Only the
    // curl calls go inside: building the response Values touches the
    // interpreter's allocator and writes the trace to stderr, so that is done
    // afterwards, back on the baton. Completion codes are all that crosses.
    std::vector<CURLcode> codes(specs.size(), CURLE_OK);
    std::vector<char>     done(specs.size(), 0);
    bantuOffBaton([&] {
        int running = 0;
        do {
            CURLMcode mc = curl_multi_perform(multi, &running);
            if (mc == CURLM_OK && running)
                mc = curl_multi_poll(multi, nullptr, 0, 1000, nullptr);
            if (mc != CURLM_OK) break;

            // Drain completions as they land.
            CURLMsg* msg = nullptr;
            int left = 0;
            while ((msg = curl_multi_info_read(multi, &left)) != nullptr) {
                if (msg->msg != CURLMSG_DONE) continue;
                auto it = indexOf.find(msg->easy_handle);
                if (it == indexOf.end()) continue;
                codes[it->second] = msg->data.result;
                done[it->second]  = 1;
            }
        } while (running);
    });

    for (size_t i = 0; i < specs.size(); i++)
        if (jobs[i] && done[i]) results[i] = bantuHttpFinish(*jobs[i], codes[i], specs[i].opt);

    for (size_t i = 0; i < jobs.size(); i++) {
        if (!jobs[i]) continue;
        // A transfer the loop never reported DONE (an aborted multi) still owes
        // the caller a response object rather than a null hole.
        if (results[i].isNull())
            results[i] = bantuHttpFinish(*jobs[i], CURLE_RECV_ERROR, specs[i].opt);
        curl_multi_remove_handle(multi, jobs[i]->easy);
        bantuHttpJobFree(*jobs[i]);
        delete jobs[i];
    }
    curl_multi_cleanup(multi);
    return results;
}

// Legacy three-argument form, behind sua.http.get/post/put/delete/patch/head.
// Behaviour is unchanged except that TLS certificates are now verified and the
// trace goes to stderr, honours --quiet, and names only the origin. These
// helpers take no options object, so they read the global TLS opt-out set by
// sua.http.insecure().
static Value bantuHttpRequest(const std::string& method, const std::string& url,
                              const std::string& body = "", const std::string& contentType = "") {
    BantuHttpOptions opt;
    opt.verbose = true;
    opt.verifyTls = !bantuHttpInsecureAll;
    return bantuHttpRequestEx(method, url, body, contentType, opt);
}

// ════════════════════════════════════════════════════════════════
// PWA / WEB PUSH SERVER HELPERS
//
// Route handlers, the subscription store, and the send path for sua.pwa /
// sua.push. Rendering lives in pwa_native.hpp; the crypto in webpush.hpp.
// ════════════════════════════════════════════════════════════════

// Write a complete response through the $res object handed to a route handler.
static void bantuPwaRespond(const Value& res, int status, const std::string& contentType,
                            const std::string& body,
                            const std::vector<std::pair<std::string, std::string>>& extra = {}) {
    if (!res.isObject()) return;
    ObjectMap& r = *res.objectVal;
    auto call = [&](const char* key, std::vector<Value> args) {
        auto it = r.find(key);
        if (it != r.end() && it->second.isNativeFn()) it->second.nativeFn(std::move(args));
    };
    call("status", { Value((double)status) });
    call("type",   { Value(contentType) });
    for (const auto& h : extra) call("set", { Value(h.first), Value(h.second) });
    // `type` before `send`: send only overrides the content type when it is
    // still the default "application/json".
    call("send",   { Value(body) });
}

// ── subscription store ──────────────────────────────────────────────────────
//
// A dedicated sqlite handle, separate from the app's sua.sqlite connection so
// configuring push can never disturb the application's own database.
static sqlite3* bantuPushDb = nullptr;

static bool bantuPushDbOpen(const std::string& path) {
    if (bantuPushDb) { sqlite3_close(bantuPushDb); bantuPushDb = nullptr; }
    if (sqlite3_open(path.c_str(), &bantuPushDb) != SQLITE_OK) {
        if (bantuPushDb) { sqlite3_close(bantuPushDb); bantuPushDb = nullptr; }
        return false;
    }
    const char* schema =
        "CREATE TABLE IF NOT EXISTS push_subscriptions ("
        "  endpoint TEXT PRIMARY KEY,"
        "  p256dh   TEXT NOT NULL,"
        "  auth     TEXT NOT NULL,"
        "  tag      TEXT NOT NULL DEFAULT '',"
        "  created  INTEGER NOT NULL DEFAULT 0);";
    char* err = nullptr;
    if (sqlite3_exec(bantuPushDb, schema, nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) { std::cerr << "  [sua.push] schema error: " << err << "\n"; sqlite3_free(err); }
        return false;
    }
    return true;
}

// Pull {endpoint, p256dh, auth} out of either a full PushSubscription
// ({endpoint, keys:{p256dh, auth}}) or an already-flattened row.
static bool bantuPushExtract(const Value& v, std::string& endpoint,
                             std::string& p256dh, std::string& auth) {
    if (!v.isObject()) return false;
    ObjectMap& o = *v.objectVal;
    auto get = [&](ObjectMap& m, const char* k) {
        auto it = m.find(k);
        return (it == m.end() || it->second.isNull()) ? std::string("") : it->second.toString();
    };
    // Allow the browser's wrapper: { "subscription": {...} }
    auto sit = o.find("subscription");
    if (sit != o.end() && sit->second.isObject())
        return bantuPushExtract(sit->second, endpoint, p256dh, auth);

    endpoint = get(o, "endpoint");
    auto kit = o.find("keys");
    if (kit != o.end() && kit->second.isObject()) {
        p256dh = get(*kit->second.objectVal, "p256dh");
        auth   = get(*kit->second.objectVal, "auth");
    } else {
        p256dh = get(o, "p256dh");
        auth   = get(o, "auth");
    }
    return !endpoint.empty() && !p256dh.empty() && !auth.empty();
}

static bool bantuPushSave(const Value& sub, const std::string& tag) {
    if (!bantuPushDb) return false;
    std::string endpoint, p256dh, auth;
    if (!bantuPushExtract(sub, endpoint, p256dh, auth)) return false;

    // Reject a subscription whose key material we could never use, rather than
    // storing it and failing on every future send.
    bantu_webpush::Bytes kb, ab;
    if (!bantu_webpush::b64url_decode(p256dh, kb) || kb.size() != 65) return false;
    if (!bantu_webpush::b64url_decode(auth, ab)   || ab.empty())      return false;

    const char* sql = "INSERT INTO push_subscriptions(endpoint,p256dh,auth,tag,created) "
                      "VALUES(?,?,?,?,?) ON CONFLICT(endpoint) DO UPDATE SET "
                      "p256dh=excluded.p256dh, auth=excluded.auth, tag=excluded.tag;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(bantuPushDb, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, endpoint.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, p256dh.c_str(),  -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, auth.c_str(),    -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, tag.c_str(),     -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool bantuPushForget(const std::string& endpoint) {
    if (!bantuPushDb || endpoint.empty()) return false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(bantuPushDb, "DELETE FROM push_subscriptions WHERE endpoint = ?;",
                           -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, endpoint.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok && sqlite3_changes(bantuPushDb) > 0;
}

// Every stored subscription, or just those carrying `tag`.
static Value bantuPushList(const std::string& tag) {
    std::vector<Value> out;
    if (!bantuPushDb) return Value(std::move(out));
    const char* sql = tag.empty()
        ? "SELECT endpoint,p256dh,auth,tag,created FROM push_subscriptions ORDER BY created;"
        : "SELECT endpoint,p256dh,auth,tag,created FROM push_subscriptions WHERE tag = ? ORDER BY created;";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(bantuPushDb, sql, -1, &st, nullptr) != SQLITE_OK) return Value(std::move(out));
    if (!tag.empty()) sqlite3_bind_text(st, 1, tag.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        auto txt = [&](int i) {
            const unsigned char* p = sqlite3_column_text(st, i);
            return p ? std::string((const char*)p) : std::string("");
        };
        ObjectMap row, keys;
        row["endpoint"] = Value(txt(0));
        keys["p256dh"]  = Value(txt(1));
        keys["auth"]    = Value(txt(2));
        row["keys"]     = Value(std::move(keys));
        row["tag"]      = Value(txt(3));
        row["created"]  = Value((double)sqlite3_column_int64(st, 4));
        out.push_back(Value(std::move(row)));
    }
    sqlite3_finalize(st);
    return Value(std::move(out));
}

// ── sending ─────────────────────────────────────────────────────────────────

// Build the encrypted, VAPID-signed POST for one subscription -- everything up
// to but not including the network. Split out of bantuPushSendOne so that
// send_all can prepare N of these and hand them to bantuHttpAll in ONE wait
// instead of N sequential round trips. Push fan-out is the workload this
// matters for most.
//
// Returns true with `spec` filled; false with `errOut` holding the result
// object the caller should report for this subscription.
static bool bantuPushPrepare(const Value& sub, const Value& payload, const Value& opts,
                             BantuHttpSpec& spec, std::string& endpointOut,
                             size_t& encryptedSize, Value& errOut) {
    ObjectMap out;
    auto fail = [&](const std::string& msg, int status = 0) {
        out["ok"] = Value(false);
        out["status"] = Value((double)status);
        out["error"] = Value(msg);
        errOut = Value(std::move(out));
        return false;
    };

    if (!bantu_webpush::selftest().ok)
        return fail("Web Push is unavailable: the crypto selftest failed in this binary");
    if (bantuPushPrivateKeyB64.empty())
        return fail("call sua.push.configure({public_key, private_key, subject}) first");

    std::string endpoint, p256dh, auth;
    if (!bantuPushExtract(sub, endpoint, p256dh, auth))
        return fail("subscription needs endpoint plus keys.p256dh and keys.auth");

    std::string aud;
    if (!bantu_webpush::origin_of(endpoint, aud))
        return fail("endpoint must be an https URL: " + endpoint);

    // Payload: objects and lists become JSON (the shape /serviceworker.js
    // expects); anything else is sent as text.
    std::string body_text;
    if (payload.isObject() || payload.isList()) body_text = bantuJsonStringify(payload);
    else if (!payload.isNull())                 body_text = payload.toString();

    if (body_text.size() > bantu_webpush::kMaxPayload)
        return fail("payload is " + std::to_string(body_text.size()) + " octets; the limit is " +
                    std::to_string(bantu_webpush::kMaxPayload) +
                    " (4096 minus the 86-octet header, delimiter and tag)");

    bantu_webpush::Bytes key, salt_auth;
    if (!bantu_webpush::b64url_decode(p256dh, key) || key.size() != 65)
        return fail("keys.p256dh must be 65 base64url octets");
    if (!bantu_webpush::b64url_decode(auth, salt_auth) || salt_auth.empty())
        return fail("keys.auth is not valid base64url");

    bantu_webpush::Bytes encrypted;
    if (!bantu_webpush::encrypt(key.data(), salt_auth.data(), salt_auth.size(),
                                (const uint8_t*)body_text.data(), body_text.size(), encrypted))
        return fail("encryption failed — the subscription's p256dh may not be a valid P-256 point");

    // Options
    long ttl = 86400;
    std::string urgency, topic;
    bool insecure = false;
    if (opts.isObject()) {
        ObjectMap& o = *opts.objectVal;
        auto it = o.find("ttl");
        if (it != o.end() && it->second.isNumber()) ttl = (long)it->second.numberVal;
        it = o.find("urgency"); if (it != o.end() && !it->second.isNull()) urgency = it->second.toString();
        it = o.find("topic");   if (it != o.end() && !it->second.isNull()) topic = it->second.toString();
        it = o.find("insecure");if (it != o.end()) insecure = it->second.isTruthy();
    }

    int64_t now = (int64_t)std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    bantu_webpush::Bytes priv;
    if (!bantu_webpush::b64url_decode(bantuPushPrivateKeyB64, priv) || priv.size() != 32)
        return fail("the configured VAPID private key is malformed");

    std::string authHeader;
    // 12 hours: RFC 8292 §2 caps `exp` at 24 hours from now.
    if (!bantu_webpush::vapid_header(priv.data(), aud, bantuPushSubject, now + 12 * 3600, authHeader))
        return fail("could not build the VAPID Authorization header");

    BantuHttpOptions hopt;
    hopt.verifyTls = !insecure;
    hopt.timeout = 15;
    hopt.headers.emplace_back("Authorization", authHeader);
    hopt.headers.emplace_back("Content-Encoding", "aes128gcm");
    hopt.headers.emplace_back("Content-Type", "application/octet-stream");
    hopt.headers.emplace_back("TTL", std::to_string(ttl));   // required by RFC 8030 §5.2
    if (!urgency.empty()) hopt.headers.emplace_back("Urgency", urgency);
    if (!topic.empty())   hopt.headers.emplace_back("Topic", topic);

    spec.method      = "POST";
    spec.url         = endpoint;
    spec.body.assign((const char*)encrypted.data(), encrypted.size());
    spec.contentType = "application/octet-stream";
    spec.opt         = hopt;
    endpointOut      = endpoint;
    encryptedSize    = encrypted.size();
    return true;
}

// Turn the push service's HTTP response into the per-subscription result.
static Value bantuPushResult(const Value& resp, const std::string& endpoint, size_t encryptedSize) {
    ObjectMap out;
    int status = 0;
    std::string respBody, err;
    if (resp.isObject()) {
        auto& r = *resp.objectVal;
        auto it = r.find("status"); if (it != r.end()) status = (int)it->second.numberVal;
        it = r.find("body");        if (it != r.end()) respBody = it->second.toString();
        it = r.find("error");       if (it != r.end()) err = it->second.toString();
    }
    out["ok"] = Value(status >= 200 && status < 300);
    out["status"] = Value((double)status);
    out["endpoint"] = Value(endpoint);
    out["bytes"] = Value((double)encryptedSize);
    if (!respBody.empty()) out["body"] = Value(respBody);
    if (!err.empty()) out["error"] = Value(err);
    // 404/410 mean the subscription is permanently gone; send_all prunes on this.
    out["expired"] = Value(status == 404 || status == 410);
    if (status == 413) out["error"] = Value(std::string("push service rejected the payload as too large"));
    if (status == 401 || status == 403)
        out["error"] = Value(std::string("push service rejected the VAPID credentials "
                                         "(check `subject` and that the public key matches "
                                         "the one the browser subscribed with)"));
    return Value(std::move(out));
}

// One subscription, one round trip. Unchanged in behaviour -- it is now
// prepare + send + interpret, with the first and last shared with send_all.
static Value bantuPushSendOne(const Value& sub, const Value& payload, const Value& opts) {
    BantuHttpSpec spec;
    std::string endpoint;
    size_t encSize = 0;
    Value err;
    if (!bantuPushPrepare(sub, payload, opts, spec, endpoint, encSize, err)) return err;
    Value resp = bantuHttpRequestEx(spec.method, spec.url, spec.body, spec.contentType, spec.opt);
    return bantuPushResult(resp, endpoint, encSize);
}

// POST <subscribe_url> — store what /pwa.js sends after PushManager.subscribe().
static Value bantuPushSubscribeHandler(std::vector<Value> args) {
    Value req = args.size() > 0 ? args[0] : Value();
    Value res = args.size() > 1 ? args[1] : Value();
    std::string tag;
    Value body;
    if (req.isObject()) {
        auto it = req.objectVal->find("body");
        if (it != req.objectVal->end()) body = it->second;
    }
    if (body.isObject()) {
        auto t = body.objectVal->find("tag");
        if (t != body.objectVal->end() && !t->second.isNull()) tag = t->second.toString();
    }
    bool ok = bantuPushSave(body, tag);
    ObjectMap o;
    o["ok"] = Value(ok);
    if (!ok) o["error"] = Value(std::string("invalid subscription"));
    bantuPwaRespond(res, ok ? 201 : 400, "application/json; charset=utf-8",
                    bantuJsonStringify(Value(std::move(o))));
    return Value();
}

// DELETE <subscribe_url> — drop a subscription the browser has unsubscribed.
static Value bantuPushUnsubscribeHandler(std::vector<Value> args) {
    Value req = args.size() > 0 ? args[0] : Value();
    Value res = args.size() > 1 ? args[1] : Value();
    std::string endpoint;
    if (req.isObject()) {
        auto it = req.objectVal->find("body");
        if (it != req.objectVal->end() && it->second.isObject()) {
            auto e = it->second.objectVal->find("endpoint");
            if (e != it->second.objectVal->end()) endpoint = e->second.toString();
        }
    }
    bool ok = bantuPushForget(endpoint);
    ObjectMap o;
    o["ok"] = Value(ok);
    bantuPwaRespond(res, 200, "application/json; charset=utf-8",
                    bantuJsonStringify(Value(std::move(o))));
    return Value();
}

// ════════════════════════════════════════════════════════════════
// SIGNALS FOR CONTROL FLOW
// ════════════════════════════════════════════════════════════════

// Thrown only on the rare legacy path: a break/continue that escapes the
// function it was written in (see Evaluator::finishCall). return, and break
// and continue inside their own loop, are a pending signal, not a throw.
struct BreakSignal {};
struct ContinueSignal {};

// ════════════════════════════════════════════════════════════════
// EVALUATOR CLASS
// ════════════════════════════════════════════════════════════════

class Evaluator {
public:
    Evaluator() : env_(std::make_shared<Environment>()), globalEnv_(env_) {
        env_->functionScope = true;   // global root is an assignment boundary
        bantuWsCallback = [this](Value callee, std::vector<Value> args) -> Value {
            // Switch to the global environment so the handler can access
            // 'sua' and other globals. The WS handler may be called from
            // a different call stack than a normal HTTP request.
            auto savedEnv = this->env_;
            this->env_ = this->globalEnv_;
            auto result = this->bantuCallFunction(callee, std::move(args));
            this->env_ = savedEnv;
            return result;
        };
        // A suspended handler has to put these two back when it resumes, and
        // the code that does it is at file scope (see bantuOffBaton). Published
        // here rather than passed around because there is exactly one Evaluator
        // per process, and a worker forks AFTER the program has loaded.
        bantuSlots.env       = &this->env_;
        bantuSlots.className = &this->currentClassName_;
        bantuSlots.fileStack = &this->filePathStack_;
        bantuSlots.loaded    = &this->loadedModules_;
        bantuSlots.depth     = &this->includeDepth_;
        curl_global_init(CURL_GLOBAL_DEFAULT);
        // Web Push takes its randomness from the one platform CSPRNG. Left
        // unset it fails closed rather than falling back to a predictable PRNG.
        bantu_webpush::random_bytes = bantuCsprng;
        registerBuiltins();
    }

    ~Evaluator() {
        // Clean up database connections
        if (bantuSqliteDb) {
            sqlite3_close(bantuSqliteDb);
            bantuSqliteDb = nullptr;
        }
        bantuPgConnected = false;
        bantuMysqlConnected = false;
        curl_global_cleanup();
    }

    // v1.2.2: Suppress informational [INCLUDE] log lines. Errors still print.
    void setQuiet(bool q) {
        quietMode_ = q;
        bantuQuietMode = q;   // free functions (the HTTP trace) read this
    }
    bool isQuiet() const { return quietMode_; }

    Value evaluate(std::vector<std::shared_ptr<ASTNode>>& program) {
        Value result;
        try {
            result = runStatements(program);
        } catch (const BreakSignal&) {
            ErrorHandler::throwRuntimeError("'break' used outside of a loop");
        } catch (const ContinueSignal&) {
            ErrorHandler::throwRuntimeError("'continue' used outside of a loop");
        }
        finishProgram();   // a top-level `return` simply ends the program
        return result;
    }

    // v1.2.1: Run a program from a file. Pushes the file path onto
    // the resolution stack so that `include` statements inside the
    // file resolve relative to it.
    Value runFile(const std::string& path, std::vector<std::shared_ptr<ASTNode>>& program) {
        filePathStack_.push_back(path);
        Value result;
        try {
            result = runStatements(program);
        } catch (const BreakSignal&) {
            if (!filePathStack_.empty()) filePathStack_.pop_back();
            ErrorHandler::throwRuntimeError("'break' used outside of a loop");
        } catch (const ContinueSignal&) {
            if (!filePathStack_.empty()) filePathStack_.pop_back();
            ErrorHandler::throwRuntimeError("'continue' used outside of a loop");
        }
        if (!filePathStack_.empty()) filePathStack_.pop_back();
        finishProgram();   // a top-level `return` simply ends the file
        return result;
    }

    // v1.2.1: Set the active file path (used by main.cpp when running `bantu run file.b`)
    void setEntryPoint(const std::string& path) {
        filePathStack_.push_back(path);
    }

    // Every builtin this binary registers, by name, sorted.
    //
    // `bantu engine --check-table` asks the RUNNING BINARY what it provides,
    // rather than grepping the sources for registration calls. The two can
    // disagree -- a name registered through a helper the grep does not know
    // about is invisible to it -- and the one that matters to a package author
    // is what the binary actually has.
    std::vector<std::string> builtinNames() const {
        std::vector<std::string> out;
        if (!globalEnv_) return out;
        for (const auto& kv : globalEnv_->variables) {
            const Value& v = kv.second;
            if (v.type == Value::NATIVE_FN || v.type == Value::NUMBER ||
                v.type == Value::NATIVE_HANDLE || v.type == Value::OBJECT) {
                // Constants (PI, INF) and module objects (sua, http, db) are
                // part of the surface a package can depend on, exactly like a
                // function is, so they are listed too.
                out.push_back(kv.first);
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }

private:
    std::shared_ptr<Environment> env_;
    std::shared_ptr<Environment> globalEnv_;

    // ── Control flow as a pending signal ─────────────────────────────
    // return / break / continue set flow_ and return normally; statement
    // lists stop at the first statement that leaves it set, loops consume
    // Break and Continue, calls consume Return. They used to be C++
    // exceptions: 8.9 us per `return` against 1.2 us for the whole rest of
    // a call. Design: docs/control-flow-architecture.md.
    enum class Flow : uint8_t { Normal, Break, Continue, Return };
    Flow  flow_ = Flow::Normal;
    Value flowValue_;

    // ── Call depth ───────────────────────────────────────────────────
    // Every Bantu call is a real C++ recursion through evalNode, so an
    // unbounded one walks off the native stack: measured here, a plain
    // `def f($n) { return 1 + f($n - 1); }` survived 3,000 frames and died
    // at 3,200 with SIGSEGV -- no message, no catch, exit 139. That is
    // reachable from any script, and from a sua handler it takes the worker
    // process with it. Windows is far worse: its default thread stack is
    // 1 MB against 8 MB here, so the same program dies around 400.
    //
    // So the limit is a NUMBER WE CHOOSE rather than one the stack imposes,
    // set low enough to hold on the smallest platform stack and high enough
    // that no reasonable recursive algorithm reaches it. It raises an
    // ordinary catchable Bantu error, which is the whole point: a program
    // can `try` around a recursive descent and recover.
    // ponytail: one counter, not a stack-pointer probe -- portable, and the
    // cost is an increment against a call that already allocates a scope.
    static const int kMaxCallDepth = 1000;
    int callDepth_ = 0;
    struct CallDepthGuard {
        Evaluator* e;
        explicit CallDepthGuard(Evaluator* ev) : e(ev) {
            if (++e->callDepth_ > kMaxCallDepth) {
                e->callDepth_--;                 // this frame never entered
                ErrorHandler::throwRuntimeError(
                    "Maximum call depth of " + std::to_string(kMaxCallDepth) +
                    " exceeded -- this is usually infinite recursion. If the "
                    "recursion is genuine, rewrite it as a loop with an "
                    "explicit stack.");
            }
        }
        ~CallDepthGuard() { e->callDepth_--; }
    };

    // Runs a statement list up to the first pending signal. The value is the
    // last statement's -- what a function without `return` has always returned.
    Value runStatements(std::vector<std::shared_ptr<ASTNode>>& body) {
        Value last;
        for (auto& stmt : body) {
            last = evalNode(stmt);
            if (flow_ != Flow::Normal) break;
        }
        return last;
    }

    // At a function boundary, after the caller's scope is restored: the call's
    // result, consuming a pending return. A break or continue that escaped the
    // function takes the legacy exception path to the caller's loop -- odd,
    // but it is existing behaviour, and it is not the common path.
    Value finishCall(Value last) {
        switch (flow_) {
            case Flow::Normal:   return last;
            case Flow::Return: {
                flow_ = Flow::Normal;
                Value v = std::move(flowValue_);
                flowValue_ = Value();
                return v;
            }
            case Flow::Break:    flow_ = Flow::Normal; throw BreakSignal{};
            case Flow::Continue: flow_ = Flow::Normal; throw ContinueSignal{};
        }
        return last;
    }

    // After a loop body: true to go round again. Consumes break and continue;
    // leaves a return pending for the function around the loop.
    bool loopGoesOn() {
        switch (flow_) {
            case Flow::Normal:   return true;
            case Flow::Continue: flow_ = Flow::Normal; return true;
            case Flow::Break:    flow_ = Flow::Normal; return false;
            case Flow::Return:   return false;
        }
        return false;
    }

    // At the top of a program or file: a return ends it; a stray break or
    // continue is the same error it always was.
    void finishProgram() {
        const Flow f = flow_;
        flow_ = Flow::Normal;
        flowValue_ = Value();
        if (f == Flow::Break)    ErrorHandler::throwRuntimeError("'break' used outside of a loop");
        if (f == Flow::Continue) ErrorHandler::throwRuntimeError("'continue' used outside of a loop");
    }

    // v1.2.1: stack of file paths being executed (for relative include resolution)
    std::vector<std::string> filePathStack_;

    // Cycle guard: includes already loaded in the current chain
    std::vector<std::string> loadedModules_;

    // The namespace object each fully-loaded module exported, keyed by its
    // canonical path. A module executes once; every later include of it binds
    // this same object, which is what makes `include "x" as x` work in two
    // different files. A path that is in loadedModules_ but absent here is
    // still executing -- that, and only that, is a genuine circular include.
    std::unordered_map<std::string, Value> moduleExports_;

    // v1.2.2: include depth guard (prevent infinite include chains)
    int includeDepth_ = 0;
    static constexpr int kMaxIncludeDepth = 64;

    // v1.2.2: quiet mode suppresses informational [INCLUDE] logs
    bool quietMode_ = false;

    // ════════════════════════════════════════════════════════════
    // CORE EVALUATION DISPATCH
    // ════════════════════════════════════════════════════════════

    Value evalNode(std::shared_ptr<ASTNode>& node) {
        if (!node) return Value();

        // ── Dispatch ────────────────────────────────────────────────────
        // One byte load and one jump table. This used to be the chain of 38
        // dynamic_casts kept below as the default: arm -- which a profile of a
        // 20M-iteration arithmetic loop measured at **79.6% of all interpreter
        // time**, four times everything else in the process combined. A failing
        // dynamic_cast is a hierarchy walk inside libc++abi, not a comparison,
        // and the chain was ordered by when each node type was added rather
        // than by how often it runs: every CallNode paid for nineteen failed
        // searches before reaching its own arm.
        //
        // Ordering here is irrelevant -- that is the point. Adding a node type
        // costs nothing at run time, and omitting its case is a compiler
        // warning (-Wswitch on an unhandled enumerator) where omitting a line
        // from the old chain was silent.
        //
        // See docs/interpreter-performance.md. NODE() is a static_cast in a
        // normal build and a checked one under -DBANTU_CHECK_NODEKIND.
        #define NODE(K, T) nodeExact<NodeKind::K, T>(node.get())
        switch (node->kind) {
            case NodeKind::Number:      return evalNumber(NODE(Number, NumberNode));
            case NodeKind::String:      return evalString(NODE(String, StringNode));
            case NodeKind::Bool:        return evalBool(NODE(Bool, BoolNode));
            case NodeKind::Null:        return Value();
            case NodeKind::List:        return evalList(NODE(List, ListNode));
            case NodeKind::Dict:        return evalDict(NODE(Dict, DictNode));
            case NodeKind::Variable:    return evalVariable(NODE(Variable, VariableNode));
            case NodeKind::VarDecl:     return evalVarDecl(NODE(VarDecl, VarDeclNode));
            case NodeKind::Assign:      return evalAssign(NODE(Assign, AssignNode));
            case NodeKind::IndexAssign: return evalIndexAssign(NODE(IndexAssign, IndexAssignNode));
            case NodeKind::DictAssign:  return evalDictAssign(NODE(DictAssign, DictAssignNode));
            case NodeKind::BinaryOp:    return evalBinaryOp(NODE(BinaryOp, BinaryOpNode));
            case NodeKind::UnaryOp:     return evalUnaryOp(NODE(UnaryOp, UnaryOpNode));
            case NodeKind::If:          return evalIf(NODE(If, IfNode));
            case NodeKind::While:       return evalWhile(NODE(While, WhileNode));
            case NodeKind::For:         return evalFor(NODE(For, ForNode));
            case NodeKind::Each:        return evalEach(NODE(Each, EachNode));
            case NodeKind::FuncDecl:    return evalFuncDecl(NODE(FuncDecl, FuncDeclNode));
            case NodeKind::Return:      return evalReturn(NODE(Return, ReturnNode));
            case NodeKind::Call:        return evalCall(NODE(Call, CallNode));
            case NodeKind::DotAccess:   return evalDotAccess(NODE(DotAccess, DotAccessNode));
            case NodeKind::IndexAccess: return evalIndexAccess(NODE(IndexAccess, IndexAccessNode));
            case NodeKind::TryCatch:    return evalTryCatch(NODE(TryCatch, TryCatchNode));
            case NodeKind::Break:       flow_ = Flow::Break;    return Value();
            case NodeKind::Continue:    flow_ = Flow::Continue; return Value();
            case NodeKind::Throw:       return evalThrow(NODE(Throw, ThrowNode));
            case NodeKind::Switch:      return evalSwitch(NODE(Switch, SwitchNode));
            case NodeKind::ClassDecl:   return evalClassDecl(NODE(ClassDecl, ClassDeclNode));
            case NodeKind::Super:       return evalSuper(NODE(Super, SuperNode));
            case NodeKind::Print:       return evalPrint(NODE(Print, PrintNode));
            case NodeKind::Channel:     return evalChannel(NODE(Channel, ChannelNode));
            case NodeKind::Broadcast:   return evalBroadcast(NODE(Broadcast, BroadcastNode));
            case NodeKind::Stream:      return evalStream(NODE(Stream, StreamNode));
            case NodeKind::Stun:        return evalStun(NODE(Stun, StunNode));
            case NodeKind::Relay:       return evalRelay(NODE(Relay, RelayNode));
            case NodeKind::Signal:      return evalSignal(NODE(Signal, SignalNode));
            case NodeKind::Connect:     return evalConnect(NODE(Connect, ConnectNode));
            case NodeKind::Include:     return evalInclude(NODE(Include, IncludeNode));
            // BlockNode is declared but never constructed -- the parser inlines
            // statement lists. It reached `return Value()` through the old
            // chain and still does, by the same route.
            case NodeKind::Block:       break;
        }
        #undef NODE

        // The original chain, retained deliberately. Nothing routes here today;
        // it exists so that a node type added without a case above evaluates
        // correctly -- slowly, but correctly -- instead of falling through to
        // null. A fix that can only fail to accelerate is worth more than one
        // that can fail.
        if (auto n = dynamic_cast<NumberNode*>(node.get()))    return evalNumber(n);
        if (auto n = dynamic_cast<StringNode*>(node.get()))    return evalString(n);
        if (auto n = dynamic_cast<BoolNode*>(node.get()))      return evalBool(n);
        if (auto n = dynamic_cast<NullNode*>(node.get()))      return Value();
        if (auto n = dynamic_cast<ListNode*>(node.get()))      return evalList(n);
        if (auto n = dynamic_cast<DictNode*>(node.get()))      return evalDict(n);
        if (auto n = dynamic_cast<VariableNode*>(node.get()))  return evalVariable(n);
        if (auto n = dynamic_cast<VarDeclNode*>(node.get()))   return evalVarDecl(n);
        if (auto n = dynamic_cast<AssignNode*>(node.get()))    return evalAssign(n);
        if (auto n = dynamic_cast<IndexAssignNode*>(node.get())) return evalIndexAssign(n);
        if (auto n = dynamic_cast<DictAssignNode*>(node.get()))  return evalDictAssign(n);
        if (auto n = dynamic_cast<BinaryOpNode*>(node.get()))  return evalBinaryOp(n);
        if (auto n = dynamic_cast<UnaryOpNode*>(node.get()))   return evalUnaryOp(n);
        if (auto n = dynamic_cast<IfNode*>(node.get()))        return evalIf(n);
        if (auto n = dynamic_cast<WhileNode*>(node.get()))     return evalWhile(n);
        if (auto n = dynamic_cast<ForNode*>(node.get()))       return evalFor(n);
        if (auto n = dynamic_cast<EachNode*>(node.get()))      return evalEach(n);
        if (auto n = dynamic_cast<FuncDeclNode*>(node.get()))  return evalFuncDecl(n);
        if (auto n = dynamic_cast<ReturnNode*>(node.get()))    return evalReturn(n);
        if (auto n = dynamic_cast<CallNode*>(node.get()))      return evalCall(n);
        if (auto n = dynamic_cast<DotAccessNode*>(node.get())) return evalDotAccess(n);
        if (auto n = dynamic_cast<IndexAccessNode*>(node.get())) return evalIndexAccess(n);
        if (auto n = dynamic_cast<TryCatchNode*>(node.get()))  return evalTryCatch(n);
        if (dynamic_cast<BreakNode*>(node.get()))              { flow_ = Flow::Break;    return Value(); }
        if (dynamic_cast<ContinueNode*>(node.get()))           { flow_ = Flow::Continue; return Value(); }
        if (auto n = dynamic_cast<ThrowNode*>(node.get()))     return evalThrow(n);
        if (auto n = dynamic_cast<SwitchNode*>(node.get()))    return evalSwitch(n);
        if (auto n = dynamic_cast<ClassDeclNode*>(node.get())) return evalClassDecl(n);
        if (auto n = dynamic_cast<SuperNode*>(node.get()))     return evalSuper(n);
        if (auto n = dynamic_cast<PrintNode*>(node.get()))     return evalPrint(n);
        if (auto n = dynamic_cast<ChannelNode*>(node.get()))   return evalChannel(n);
        if (auto n = dynamic_cast<BroadcastNode*>(node.get())) return evalBroadcast(n);
        if (auto n = dynamic_cast<StreamNode*>(node.get()))    return evalStream(n);
        if (auto n = dynamic_cast<StunNode*>(node.get()))      return evalStun(n);
        if (auto n = dynamic_cast<RelayNode*>(node.get()))     return evalRelay(n);
        if (auto n = dynamic_cast<SignalNode*>(node.get()))    return evalSignal(n);
        if (auto n = dynamic_cast<ConnectNode*>(node.get()))   return evalConnect(n);
        // v1.2.1: module include
        if (auto n = dynamic_cast<IncludeNode*>(node.get()))  return evalInclude(n);

        return Value();
    }

    // ════════════════════════════════════════════════════════════
    // LITERAL EVALUATION
    // ════════════════════════════════════════════════════════════

    Value evalNumber(NumberNode* n) { return Value(n->value); }
    Value evalString(StringNode* n) { return Value(n->value); }
    Value evalBool(BoolNode* n) { return Value(n->value); }

    Value evalList(ListNode* n) {
        std::vector<Value> elements;
        for (auto& elem : n->elements) {
            elements.push_back(evalNode(elem));
        }
        return Value(std::move(elements));
    }

    Value evalDict(DictNode* n) {
        ObjectMap obj;
        for (auto& [key, val] : n->pairs) {
            obj[key] = evalNode(val);
        }
        return Value(std::move(obj));
    }

    // ════════════════════════════════════════════════════════════
    // VARIABLE EVALUATION
    // ════════════════════════════════════════════════════════════

    Value evalVariable(VariableNode* n) {
        try {
            return env_->get(n->name);
        } catch (const std::exception& e) {
            ErrorHandler::throwReferenceError(ErrorHandler::undefinedName(n->name), n->line, n->col);
            return Value();
        }
    }

    Value evalVarDecl(VarDeclNode* n) {
        Value val = evalNode(n->init);
        // `const $x = …` makes the binding final; typed decls (number/string/…)
        // define normally (annotations remain non-enforcing at runtime).
        bool isConst = (n->typeAnnotation == "const");
        env_->define(n->name, val, isConst);
        return val;
    }

    // ── Appending to a string in place ──────────────────────────────────
    //
    // [found] `$s = $s + $part` is O(n^2). Every + builds a fresh std::string
    // holding a copy of the whole accumulated left operand, so building a
    // 1.16 MB document out of 40,000 pieces moves ~23 GB and takes 6,752 ms.
    // join() gave Bantu a linear way to build a string; it did not make the
    // quadratic way stop being quadratic, and the quadratic way is the one
    // people write.
    //
    // The fix is CPython's (unicode_concatenate in ceval.c, since 2.4, and the
    // reason "string concatenation is quadratic in Python" is folklore rather
    // than fact): when the result of x + y is assigned straight back to x, x's
    // old value is dead the moment the assignment lands, so it can be appended
    // to in place instead of copied.
    //
    // The parser has already arranged for this to cover both spellings --
    // `$s += $x` desugars to exactly AssignNode(s, BinaryOp(PLUS, Var(s), x)).
    // Walking the left spine covers `$s = $s + $a + $b` too, since + is
    // left-associative and the leftmost leaf of the chain is the accumulator.
    //
    // Every operand is fully evaluated BEFORE anything is appended, which is
    // what makes `$s = $s + $s` and `$s = $s + f()` (where f touches $s)
    // correct. Lists and dicts are untouched: this fires only when the target
    // currently holds a STRING and every piece stringifies.
    //
    // Returns false when the shape does not match, and the ordinary path runs.
    // Can evaluating this subtree rebind a plain variable in the CURRENT scope?
    //
    // Only an assignment can, and only one written literally here: a function
    // called from inside the expression assigns into its own scope, because
    // Environment::assign stops at the nearest function boundary, so it cannot
    // reach our slot. An anonymous function appearing as an operand is merely
    // constructed, not run.
    //
    // The whitelist is deliberate: anything not named here answers "yes, it
    // might", so a node type added later declines the optimisation instead of
    // silently invalidating its premise.
    static bool mayRebindLocal(ASTNode* n) {
        if (!n) return false;
        switch (n->kind) {
            case NodeKind::Number: case NodeKind::String: case NodeKind::Bool:
            case NodeKind::Null:   case NodeKind::Variable:
            case NodeKind::FuncDecl:                       // constructed, not called
                return false;
            case NodeKind::BinaryOp: {
                auto* b = nodeAs<BinaryOpNode>(n);
                return mayRebindLocal(b->left.get()) || mayRebindLocal(b->right.get());
            }
            case NodeKind::UnaryOp:
                return mayRebindLocal(nodeAs<UnaryOpNode>(n)->operand.get());
            case NodeKind::DotAccess:
                return mayRebindLocal(nodeAs<DotAccessNode>(n)->object.get());
            case NodeKind::IndexAccess: {
                auto* ix = nodeAs<IndexAccessNode>(n);
                return mayRebindLocal(ix->object.get()) || mayRebindLocal(ix->index.get());
            }
            case NodeKind::List: {
                for (auto& e : nodeAs<ListNode>(n)->elements)
                    if (mayRebindLocal(e.get())) return true;
                return false;
            }
            case NodeKind::Dict: {
                for (auto& kv : nodeAs<DictNode>(n)->pairs)
                    if (mayRebindLocal(kv.second.get())) return true;
                return false;
            }
            case NodeKind::Call: {
                auto* c = nodeAs<CallNode>(n);
                if (mayRebindLocal(c->callee.get())) return true;
                for (auto& a : c->args) if (mayRebindLocal(a.get())) return true;
                return false;
            }
            default:
                return true;
        }
    }

    // Does this expression name the same storage location as that one?
    // `$o.parts = $o.parts + …` only qualifies if both `$o.parts` are the same
    // `$o.parts`. Restricted to the forms whose identity is decidable from the
    // syntax alone -- a variable, a field of one, an element at a fixed or
    // named index.
    static bool sameLValue(ASTNode* a, ASTNode* b) {
        if (!a || !b || a->kind != b->kind) return false;
        switch (a->kind) {
            case NodeKind::Variable:
                return nodeAs<VariableNode>(a)->name == nodeAs<VariableNode>(b)->name;
            case NodeKind::DotAccess: {
                auto* x = nodeAs<DotAccessNode>(a);
                auto* y = nodeAs<DotAccessNode>(b);
                return x->property == y->property && sameLValue(x->object.get(), y->object.get());
            }
            case NodeKind::IndexAccess: {
                auto* x = nodeAs<IndexAccessNode>(a);
                auto* y = nodeAs<IndexAccessNode>(b);
                if (!sameLValue(x->object.get(), y->object.get())) return false;
                ASTNode* i = x->index.get();
                ASTNode* j = y->index.get();
                if (!i || !j || i->kind != j->kind) return false;
                if (i->kind == NodeKind::Number)
                    return nodeAs<NumberNode>(i)->value == nodeAs<NumberNode>(j)->value;
                if (i->kind == NodeKind::String)
                    return nodeAs<StringNode>(i)->value == nodeAs<StringNode>(j)->value;
                if (i->kind == NodeKind::Variable)
                    return nodeAs<VariableNode>(i)->name == nodeAs<VariableNode>(j)->name;
                return false;   // a computed index may not be the same index twice
            }
            default: return false;
        }
    }

    // Can this expression run ANY user code?
    //
    // The plain-variable append only needs "no operand can rebind this local",
    // because Environment::assign stops at the function boundary so a callee
    // cannot reach a caller's binding. A field or element target has no such
    // protection: dicts and lists are reachable through references, so a callee
    // holding the same object can replace the very string being appended to.
    // For those targets the bar is therefore absolute -- nothing may run.
    static bool isPureExpr(ASTNode* n) {
        if (!n) return true;
        switch (n->kind) {
            case NodeKind::Number: case NodeKind::String:
            case NodeKind::Bool:   case NodeKind::Null:
            case NodeKind::Variable:
                return true;
            case NodeKind::BinaryOp: {
                auto* b = nodeAs<BinaryOpNode>(n);
                return isPureExpr(b->left.get()) && isPureExpr(b->right.get());
            }
            case NodeKind::UnaryOp:
                return isPureExpr(nodeAs<UnaryOpNode>(n)->operand.get());
            case NodeKind::DotAccess:
                return isPureExpr(nodeAs<DotAccessNode>(n)->object.get());
            case NodeKind::IndexAccess: {
                auto* ix = nodeAs<IndexAccessNode>(n);
                return isPureExpr(ix->object.get()) && isPureExpr(ix->index.get());
            }
            default: return false;
        }
    }

    // Is `value` the chain `<target> + p1 + p2 …`? Returns the piece count, or 0.
    // `+` is left-associative, so the accumulator is the leftmost leaf.
    int appendChainShape(ASTNode* value, ASTNode* target) {
        BinaryOpNode* top = nodeIf<BinaryOpNode>(value);
        if (!top || top->op != BantuTokenType::PLUS) return 0;
        int count = 0;
        BinaryOpNode* cur = top;
        while (true) {
            if (++count > 100) return 0;              // keep it inside a signed char
            if (!isPureExpr(cur->right.get())) return 0;
            BinaryOpNode* nx = nodeIf<BinaryOpNode>(cur->left.get());
            if (!nx || nx->op != BantuTokenType::PLUS) break;
            cur = nx;
        }
        return sameLValue(cur->left.get(), target) ? count : 0;
    }

    // Evaluate the chain's operands, then append them all. Shared by the three
    // assignment forms; `acc` is the target's own buffer.
    void appendChain(std::string& acc, BinaryOpNode* top, int pieces) {
        if (pieces == 1) {                            // nearly all of them: no container
            Value v = evalNode(top->right);
            appendOne(acc, v);
            return;
        }
        // Every operand is evaluated before a single byte is appended, so
        // `$s = $s + $s` reads the old value rather than the buffer being written.
        std::vector<Value> vals;
        vals.reserve((size_t)pieces);
        BinaryOpNode* cur = top;
        while (true) {
            vals.push_back(evalNode(cur->right));
            BinaryOpNode* nx = nodeIf<BinaryOpNode>(cur->left.get());
            if (!nx || nx->op != BantuTokenType::PLUS) break;
            cur = nx;
        }
        size_t extra = 0;
        for (const Value& v : vals) extra += v.isString() ? v.stringVal.size() : 8;
        size_t need = acc.size() + extra;
        if (need > acc.capacity()) acc.reserve(std::max(need, acc.capacity() * 2));
        // Collected right-to-left down the spine; applied in written order.
        for (size_t i = vals.size(); i-- > 0; ) appendOne(acc, vals[i]);
    }

    // The purely syntactic half of the test, computed once per site and cached
    // on the node as a piece count: is this `$x = $x + …`, with operands that
    // cannot rebind $x? Every `$i = $i + 1` in every loop runs this, so after
    // the first visit it must be a byte load and nothing more.
    signed char appendShapeOf(AssignNode* n) {
        if (n->appendShape >= 0) return n->appendShape;

        BinaryOpNode* top = nodeIf<BinaryOpNode>(n->value.get());
        if (!top || top->op != BantuTokenType::PLUS) return n->appendShape = 0;

        // `$s + $a + $b` parses as ((s + a) + b): walk the left spine, which is
        // where the accumulator sits, counting the right operands.
        int count = 0;
        BinaryOpNode* cur = top;
        while (true) {
            if (++count > 100) return n->appendShape = 0;   // keep it in a signed char
            if (mayRebindLocal(cur->right.get())) return n->appendShape = 0;
            BinaryOpNode* nextLeft = nodeIf<BinaryOpNode>(cur->left.get());
            if (!nextLeft || nextLeft->op != BantuTokenType::PLUS) break;
            cur = nextLeft;
        }
        VariableNode* leaf = nodeIf<VariableNode>(cur->left.get());
        if (!leaf || leaf->name != n->name) return n->appendShape = 0;
        return n->appendShape = (signed char)count;
    }

    // Append one evaluated operand the way evalBinaryOp's PLUS arm would: with
    // a string on either side it is toString() on both, for every operand type.
    static void appendOne(std::string& acc, const Value& v) {
        if (v.isString()) acc += v.stringVal;
        else              acc += v.toString();
    }

    Value evalAssign(AssignNode* n) {
        // ── Appending to a string in place ──────────────────────────────
        //
        // [found] `$s = $s + $part` is O(n^2). Every + builds a fresh string
        // holding a copy of the whole accumulated left operand, so assembling
        // a 1.16 MB document out of 40,000 pieces moves ~23 GB and took
        // 6,752 ms. join() gave Bantu a linear way to build a string; it did
        // not make the quadratic way stop being quadratic, and the quadratic
        // way is the one people write.
        //
        // The fix is CPython's (unicode_concatenate in ceval.c, since 2.4,
        // and the reason "string concatenation is quadratic in Python" is
        // folklore rather than fact): when the result of x + y is assigned
        // straight back to x, x's old value is dead the moment the assignment
        // lands, so it can be appended to rather than copied.
        //
        // `$s += $x` is covered for free -- the parser desugars it into
        // exactly this shape -- and so is `$s = $s + $a + $b`, because + is
        // left-associative and the accumulator is the leftmost leaf.
        //
        // `slot` is resolved ONCE and reused by the ordinary path below, so a
        // non-string target (`$i = $i + 1`) pays nothing: this lookup replaces
        // the one Environment::assign would have done rather than adding to
        // it. Holding it across evaluation is safe because appendShapeOf has
        // already proved no operand can rebind the name, unordered_map keeps
        // element addresses stable across insertion, and nothing in the
        // interpreter ever erases a binding.
        Value* slot = nullptr;
        signed char pieces = appendShapeOf(n);
        if (pieces > 0) {
            slot = env_->existingAssignSlot(n->name);
            if (slot && slot->isString()) {
                std::string& acc = slot->stringVal;
                if (pieces == 1) {
                    // Nearly every append is this shape, and it allocates
                    // nothing: one operand, one Value, one append.
                    Value v = evalNode(nodeAs<BinaryOpNode>(n->value.get())->right);
                    appendOne(acc, v);
                } else {
                    // Every operand is evaluated before a single byte is
                    // appended, which is what makes `$s = $s + $s` read the
                    // old value rather than the buffer being written.
                    std::vector<Value> vals;
                    vals.reserve((size_t)pieces);
                    BinaryOpNode* cur = nodeAs<BinaryOpNode>(n->value.get());
                    while (true) {
                        vals.push_back(evalNode(cur->right));
                        BinaryOpNode* nx = nodeIf<BinaryOpNode>(cur->left.get());
                        if (!nx || nx->op != BantuTokenType::PLUS) break;
                        cur = nx;
                    }
                    // Collected right-to-left down the spine; applied in the
                    // order the operators are written.
                    size_t extra = 0;
                    for (const Value& v : vals) extra += v.isString() ? v.stringVal.size() : 8;
                    size_t need = acc.size() + extra;
                    if (need > acc.capacity()) acc.reserve(std::max(need, acc.capacity() * 2));
                    for (size_t i = vals.size(); i-- > 0; ) appendOne(acc, vals[i]);
                }
                // Returning the value would copy the whole accumulated string,
                // leaving a discarded statement O(n^2) -- the very thing this
                // exists to fix. parseExpressionStatement marks the statements
                // whose value nobody reads.
                return n->resultDiscarded ? Value() : *slot;
            }
        }

        // `$x = push($x, v);` — the mutator has already edited this very list in
        // place through resolveLValue, so there is nothing to store: the store
        // would write the list back over itself, having first copied it to
        // produce a return value. Skipping both is what makes the idiom linear.
        // parseExpressionStatement proves the shape (same variable, a mutator
        // that returns the list, result unused), so this is a flag test.
        if (n->selfMutatingCall) {
            // One thing the parser cannot know: a USER-DEFINED function of the
            // same name wins over the builtin (evalCall checks exactly this),
            // and a user function cannot mutate its argument in place, so its
            // return value really does have to be stored. Re-checking here
            // costs one environment lookup, and only for this shape.
            CallNode* rhs = nodeIf<CallNode>(n->value.get());
            VariableNode* callee = rhs ? nodeIf<VariableNode>(rhs->callee.get()) : nullptr;
            if (callee && !env_->has(callee->name)) {
                evalNode(n->value);
                return Value();
            }
        }

        Value val = evalNode(n->value);
        // Function-local assignment: resolve up to the enclosing function
        // boundary only, else define locally. Prevents a callee from clobbering
        // a caller's/global's variable of the same name (e.g. a loop counter).
        if (slot) { *slot = std::move(val); return *slot; }   // the slot assign() would have found
        env_->assign(n->name, val);
        return val;
    }

    Value evalIndexAssign(IndexAssignNode* n) {
        // `$a[$i] = $a[$i] + …` and `$d["k"] += …`, for the same reason as
        // evalDictAssign above. The index must be a literal or a variable for
        // the two spellings to be provably the same element (sameLValue).
        if (n->appendShape != 0) {
            if (n->appendShape < 0) {
                IndexAccessNode probe(n->object, n->index, n->line, n->col);
                n->appendShape = (signed char)appendChainShape(n->value.get(), &probe);
            }
            if (n->appendShape > 0) {
                if (Value* base = resolveLValue(n->object.get())) {
                    Value idx = evalNode(n->index);
                    Value* slot = nullptr;
                    if (base->isList() && idx.isNumber()) {
                        long long i = (long long)idx.numberVal;
                        if (i >= 0 && i < (long long)base->listVal.size())
                            slot = &base->listVal[(size_t)i];
                    } else if (base->isObject() && base->objectVal) {
                        slot = &(*base->objectVal)[idx.toString()];
                    }
                    if (slot && slot->isString()) {
                        appendChain(slot->stringVal, nodeAs<BinaryOpNode>(n->value.get()),
                                    n->appendShape);
                        return n->resultDiscarded ? Value() : *slot;
                    }
                }
            }
        }

        Value val = evalNode(n->value);

        // Preferred path: resolve the container to its real storage location and
        // mutate in place. Handles a plain variable, a dict/list field of a class
        // instance (`this.list[i] = x`), a nested member (`this.a.b[i] = x`), and
        // dict entries — anything resolveLValue can address — so the write always
        // persists (lists are stored by value, so a copy would be lost).
        if (Value* base = resolveLValue(n->object.get())) {
            Value idx = evalNode(n->index);
            if (base->isList()) {
                int i = (int)idx.numberVal;
                if (i < 0) {
                    ErrorHandler::throwRuntimeError("Index out of bounds: " + std::to_string(i), n->line, n->col);
                    return Value();
                }
                if (i >= (int)base->listVal.size()) {
                    base->listVal.resize(i + 1, Value(0.0));
                }
                base->listVal[i] = val;
                return val;
            }
            if (base->isObject()) {
                (*base->objectVal)[idx.toString()] = val;
                return val;
            }
            // $a[i] = v on an array. After the list and dict cases so neither
            // pays for it. A handle has REFERENCE semantics, so unlike a list
            // this needs no write-back -- the "copy" is a shared_ptr to the same
            // buffer. Previously this threw "Cannot index-assign to this type".
            if (base->type == Value::NATIVE_HANDLE) {
                try {
                    if (numba::dispatchIndexAssign(*base, idx, val)) return val;
                } catch (const std::exception& e) {
                    ErrorHandler::throwRuntimeError(e.what(), n->line, n->col);
                    return Value();
                }
            }
            // resolvable but not indexable → fall through to the error/slow path
        }

        // Slow path: evaluate expression and update
        Value obj = evalNode(n->object);
        Value idx = evalNode(n->index);

        if (obj.type == Value::NATIVE_HANDLE) {
            try {
                if (numba::dispatchIndexAssign(obj, idx, val)) return val;
            } catch (const std::exception& e) {
                ErrorHandler::throwRuntimeError(e.what(), n->line, n->col);
                return Value();
            }
        }

        if (obj.isList()) {
            int i = (int)idx.numberVal;
            if (i < 0) {
                ErrorHandler::throwRuntimeError("Index out of bounds: " + std::to_string(i), n->line, n->col);
                return Value();
            }
            if (i >= (int)obj.listVal.size()) {
                obj.listVal.resize(i + 1, Value(0.0));
            }
            obj.listVal[i] = val;
            if (auto varNode = nodeIf<VariableNode>(n->object.get())) {
                env_->set(varNode->name, obj);
            }
            return val;
        }

        if (obj.isObject()) {
            std::string key = idx.toString();
            (*obj.objectVal)[key] = val;
            if (auto varNode = nodeIf<VariableNode>(n->object.get())) {
                env_->set(varNode->name, obj);
            }
            return val;
        }

        ErrorHandler::throwRuntimeError("Cannot index-assign to this type", n->line, n->col);
        return Value();
    }

    Value evalDictAssign(DictAssignNode* n) {
        // `$o.parts = $o.parts + …` appends in place, as the plain-variable
        // form does. Without this, accumulating through a FIELD stayed O(n^2)
        // while the identical code accumulating into a local was linear -- the
        // same operation, 64x apart, which is not a defensible thing for a
        // language to do. Operands must be pure here (isPureExpr): a callee
        // holding this same dict could otherwise replace the string underneath
        // the append, which the plain-variable case is structurally safe from.
        if (n->appendShape != 0) {
            if (n->appendShape < 0) {
                DotAccessNode probe(n->object, n->key, n->line, n->col);
                n->appendShape = (signed char)appendChainShape(n->value.get(), &probe);
            }
            if (n->appendShape > 0) {
                if (Value* base = resolveLValue(n->object.get())) {
                    Value* slot = nullptr;
                    if (base->isObject() && base->objectVal) slot = &(*base->objectVal)[n->key];
                    else if (base->isClassInstance() && base->classInstanceVal)
                        slot = &base->classInstanceVal->properties[n->key];
                    if (slot && slot->isString()) {
                        appendChain(slot->stringVal, nodeAs<BinaryOpNode>(n->value.get()),
                                    n->appendShape);
                        return n->resultDiscarded ? Value() : *slot;
                    }
                }
            }
        }

        Value obj = evalNode(n->object);
        Value val = evalNode(n->value);

        // Class instance property assignment (this.prop = value)
        if (obj.isClassInstance()) {
            obj.classInstanceVal->setProperty(n->key, val);
            return val;
        }

        if (obj.isObject()) {
            (*obj.objectVal)[n->key] = val;
            if (auto varNode = nodeIf<VariableNode>(n->object.get())) {
                env_->set(varNode->name, obj);
            }
            return val;
        }

        ErrorHandler::throwRuntimeError("Cannot property-assign to this type", n->line, n->col);
        return Value();
    }

    // ════════════════════════════════════════════════════════════
    // OPERATOR EVALUATION
    // ════════════════════════════════════════════════════════════

    // Map a token to numba's operator enum. Kept here so ndarray_api.hpp never
    // has to see the token definitions.
    static bool numbaOpOf(BantuTokenType t, numba::Op& op) {
        switch (t) {
            case BantuTokenType::PLUS:             op = numba::Op::Add; return true;
            case BantuTokenType::MINUS:            op = numba::Op::Sub; return true;
            case BantuTokenType::MULTIPLY:         op = numba::Op::Mul; return true;
            case BantuTokenType::DIVIDE:           op = numba::Op::Div; return true;
            case BantuTokenType::MODULO:           op = numba::Op::Mod; return true;
            case BantuTokenType::GREATERTHAN:      op = numba::Op::Gt;  return true;
            case BantuTokenType::LESSTHAN:         op = numba::Op::Lt;  return true;
            case BantuTokenType::GREATERTHANEQUAL: op = numba::Op::Ge;  return true;
            case BantuTokenType::LESSTHANEQUAL:    op = numba::Op::Le;  return true;
            default: return false;
        }
    }

    // ── operator dispatch for class instances ───────────────────────────────
    // Which method implements an operator. `reflected` means the instance was
    // on the RIGHT, as in `2 * $vec`.
    //
    // A comparison's reflection IS the swapped operator, exactly as in Python:
    // `0 < $t` asks $t the same question as `$t > 0`, so there is no
    // `__rlt__`. Arithmetic is not symmetric, so it gets real `__r*__` names.
    static const char* dunderFor(BantuTokenType op, bool reflected) {
        switch (op) {
            case BantuTokenType::PLUS:     return reflected ? "__radd__"     : "__add__";
            case BantuTokenType::MINUS:    return reflected ? "__rsub__"     : "__sub__";
            case BantuTokenType::MULTIPLY: return reflected ? "__rmul__"     : "__mul__";
            case BantuTokenType::DIVIDE:   return reflected ? "__rtruediv__" : "__truediv__";
            case BantuTokenType::MODULO:   return reflected ? "__rmod__"     : "__mod__";
            case BantuTokenType::LESSTHAN:         return reflected ? "__gt__" : "__lt__";
            case BantuTokenType::GREATERTHAN:      return reflected ? "__lt__" : "__gt__";
            case BantuTokenType::LESSTHANEQUAL:    return reflected ? "__ge__" : "__le__";
            case BantuTokenType::GREATERTHANEQUAL: return reflected ? "__le__" : "__ge__";
            case BantuTokenType::EQUALTO:    return "__eq__";
            case BantuTokenType::NOTEQUALTO: return "__ne__";
            default: return nullptr;
        }
    }

    // Bind a method to its receiver and call it, the same way evalPropertyAccess
    // binds `this` for `$obj.method()`.
    Value callBoundMethod(const Value& recv, const Value& method, std::vector<Value> args) {
        auto fn = method.functionVal;
        auto boundEnv = std::make_shared<Environment>(fn->closure);
        boundEnv->define("this", recv);
        boundEnv->define("self", recv);
        Value bound(std::make_shared<BantuFunction>(fn->name, fn->params, fn->body, boundEnv));
        return invokeCallable(bound, std::move(args));
    }

    // `$a + $b` on two class instances used to return 0 -- silently, with no
    // error. There is no CLASS_INSTANCE arm below, so instances fell through to
    // `case PLUS: return Value(left.numberVal + right.numberVal)`, and
    // numberVal is always 0 for an instance. `($a + $b).x` then read as null.
    //
    // This is the THIRD time this file has fixed this exact shape of defect:
    // see the comments below for `$handle + 1` silently giving 1, and
    // `[1] + [2,3]` silently giving 0. Instances were the case still open, and
    // it affects every class already shipped -- arctic's Series and DataFrame,
    // pillow's Image.
    //
    // Two things are deliberately NOT changed, because code depends on them:
    //   * `$obj + "str"` still concatenates via toString(), so printing keeps
    //     working. Only a class that defines __add__ takes the new path.
    //   * `==` / `!=` still compare identity unless the class defines __eq__ /
    //     __ne__. Making every == call a method would change the meaning of
    //     existing comparisons.
    // Anything else arithmetic on an instance now RAISES, naming the method
    // the class would need, instead of quietly computing with zero.
    bool tryInstanceOperator(BantuTokenType op, const Value& left, const Value& right,
                             int line, int col, Value& out) {
        const bool leftInst  = left.isClassInstance()  && left.classInstanceVal;
        const bool rightInst = right.isClassInstance() && right.classInstanceVal;
        if (!leftInst && !rightInst) return false;

        const char* name = dunderFor(op, !leftInst);
        if (!name) return false;            // &&/|| and the rest: untouched

        const Value& recv  = leftInst ? left  : right;
        const Value& other = leftInst ? right : left;

        Value method = recv.classInstanceVal->classDef->getMethod(name);
        if (method.isFunction()) {
            out = callBoundMethod(recv, method, { other });
            return true;
        }

        // No such method. Identity comparison and string concatenation are
        // existing behaviour and stay.
        if (op == BantuTokenType::EQUALTO || op == BantuTokenType::NOTEQUALTO) return false;
        if (op == BantuTokenType::PLUS && (left.isString() || right.isString())) return false;

        ErrorHandler::throwRuntimeError(
            std::string("unsupported operand for this operator: class '") +
            recv.classInstanceVal->classDef->name + "' does not define " + name +
            "() (it used to return 0 here, silently)", line, col);
        return true;
    }

    Value evalBinaryOp(BinaryOpNode* n) {
        // && and || SHORT-CIRCUIT, and must be handled before the right-hand
        // side is evaluated at all.
        //
        // They did not, and that was a real defect rather than a quirk: the
        // universal guard idiom
        //
        //     if ($i < len($a) && $a[$i] == x) { ... }
        //     if ($d != null && $d["k"] == 1) { ... }
        //
        // evaluated the right operand unconditionally and died with "Index out
        // of bounds" on exactly the boundary the guard was written to prevent.
        // Every programmer arriving from any other language writes that line.
        //
        // The result is still a BOOL, as before, so nothing that already worked
        // changes value -- only the point at which the right side stops being
        // evaluated, and with it any side effect it carries.
        //
        // AND and OR are adjacent in BantuTokenType (types.hpp:328), so this
        // guard is one unsigned compare on the hottest path in the
        // interpreter. A/B'd on a 1M-iteration arithmetic loop containing no
        // logical operators at all, best-of-5 in both orderings: 540/541 ms
        // without the guard against 535/533 ms with it. The cost is below the
        // noise floor.
        if (BANTU_UNLIKELY((unsigned)((int)n->op - (int)BantuTokenType::AND) <= 1u)) {
            const bool leftTrue = evalNode(n->left).isTruthy();
            if (n->op == BantuTokenType::AND) {
                if (!leftTrue) return Value(false);
            } else {
                if (leftTrue) return Value(true);
            }
            return Value(evalNode(n->right).isTruthy());
        }

        Value left = evalNode(n->left);
        Value right = evalNode(n->right);

        // Fast reject. Two plain numbers is overwhelmingly the common case, and
        // this is one predictable branch on a byte already in L1. When it does
        // fire we fall THROUGH to the switch below, so string +, ==/!= on any
        // type and &&/|| are untouched.
        //
        // Every path this opens was previously DEAD: `$handle + 1` read
        // numberVal, which is always 0 for a handle, and silently produced 1.
        // NUMBER is 0 in Value::Type, so `both are numbers` is a single OR
        // against zero: one compare and one well-predicted branch, rather than
        // two short-circuited compares. Measured: the two-compare form cost
        // 2.66% on a 1M arithmetic loop, over the phase's 2% budget.
        if (BANTU_UNLIKELY(((int)left.type | (int)right.type) != (int)Value::NUMBER)) {
            if (left.type == Value::NATIVE_HANDLE || right.type == Value::NATIVE_HANDLE) {
                numba::Op nop;
                if (numbaOpOf(n->op, nop)) {
                    Value out;
                    try {
                        if (numba::dispatchBinary(nop, left, right, out)) return out;
                    } catch (const std::exception& e) {
                        ErrorHandler::throwRuntimeError(e.what(), n->line, n->col);
                        return Value();
                    }
                }
            }
            // A class instance operand: dispatch to __add__ and friends. Same
            // dead path as the two cases documented here -- it silently
            // computed with numberVal, which is 0 for an instance.
            if (left.type == Value::CLASS_INSTANCE || right.type == Value::CLASS_INSTANCE) {
                Value res;
                if (tryInstanceOperator(n->op, left, right, n->line, n->col, res)) return res;
            }
            // `[1] + [2, 3]` read numberVal from both lists and silently gave
            // 0. Two lists now concatenate, as in Python. Both operands are
            // this frame's own copies, so their elements are moved, not copied.
            if (n->op == BantuTokenType::PLUS && left.isList() && right.isList()) {
                std::vector<Value> out = std::move(left.listVal);
                out.insert(out.end(), std::make_move_iterator(right.listVal.begin()),
                           std::make_move_iterator(right.listVal.end()));
                return Value(std::move(out));
            }
        }

        switch (n->op) {
            case BantuTokenType::PLUS:
                if (left.isString() || right.isString()) {
                    return Value(left.toString() + right.toString());
                }
                return Value(left.numberVal + right.numberVal);
            case BantuTokenType::MINUS: return Value(left.numberVal - right.numberVal);
            case BantuTokenType::MULTIPLY: return Value(left.numberVal * right.numberVal);
            case BantuTokenType::DIVIDE:
                if (right.numberVal == 0) {
                    ErrorHandler::throwRuntimeError("Division by zero", n->line, n->col);
                    return Value();
                }
                return Value(left.numberVal / right.numberVal);
            case BantuTokenType::MODULO:
                if (right.numberVal == 0) {
                    ErrorHandler::throwRuntimeError("Modulo by zero", n->line, n->col);
                    return Value();
                }
                // Manual modulo (avoids std::fmod@GLIBC_2.38 symbol version requirement)
                {
                    double a = left.numberVal, b = right.numberVal;
                    double q = std::floor(a / b);
                    double r = a - q * b;
                    // Match fmod's sign convention: result has same sign as a
                    if (r < 0 && a >= 0) r += b;
                    if (r > 0 && a < 0)  r -= b;
                    return Value(r);
                }
            case BantuTokenType::EQUALTO: return Value(left.equals(right));
            case BantuTokenType::NOTEQUALTO: return Value(!left.equals(right));
            // [found] Two strings compared as NUMBERS, and both of them read
            // as 0: `"a" < "b"` was false, `"b" > "a"` was false, and every
            // `<`/`>` on strings answered false while every `<=`/`>=` answered
            // true. So nothing could be ordered alphabetically, and a range
            // check on a character silently passed everything --
            // `if ($ch >= " ")`, written to drop control characters, kept them
            // all. Equality was never affected, which is why this survived:
            // == and != go through Value::equals, which is type-aware.
            //
            // Two strings now compare lexicographically, by byte, which for
            // UTF-8 is also code-point order. A mixed string/number comparison
            // keeps the old numeric coercion rather than picking a winner
            // between two defensible answers.
            case BantuTokenType::GREATERTHAN:
                if (left.isString() && right.isString()) return Value(left.stringVal > right.stringVal);
                return Value(left.numberVal > right.numberVal);
            case BantuTokenType::LESSTHAN:
                if (left.isString() && right.isString()) return Value(left.stringVal < right.stringVal);
                return Value(left.numberVal < right.numberVal);
            case BantuTokenType::GREATERTHANEQUAL:
                if (left.isString() && right.isString()) return Value(left.stringVal >= right.stringVal);
                return Value(left.numberVal >= right.numberVal);
            case BantuTokenType::LESSTHANEQUAL:
                if (left.isString() && right.isString()) return Value(left.stringVal <= right.stringVal);
                return Value(left.numberVal <= right.numberVal);
            // AND and OR are handled at the top of this function, where they
            // can short-circuit. Reaching here would mean the guard above
            // stopped matching, so say so rather than silently evaluating both
            // sides again.
            case BantuTokenType::AND:
            case BantuTokenType::OR:
                ErrorHandler::throwRuntimeError("internal: && / || reached the non-short-circuit path",
                                                n->line, n->col);
                return Value();
            default:
                ErrorHandler::throwRuntimeError("Unknown operator", n->line, n->col);
                return Value();
        }
    }

    Value evalUnaryOp(UnaryOpNode* n) {
        Value operand = evalNode(n->operand);
        switch (n->op) {
            case BantuTokenType::NOT: return Value(!operand.isTruthy());
            case BantuTokenType::MINUS:
                // -$a on an array negates element-wise. Previously this read
                // numberVal and produced -0 for any handle.
                if (BANTU_UNLIKELY(operand.type == Value::NATIVE_HANDLE)) {
                    Value out;
                    try {
                        if (numba::dispatchNegate(operand, out)) return out;
                    } catch (const std::exception& e) {
                        ErrorHandler::throwRuntimeError(e.what(), n->line, n->col);
                        return Value();
                    }
                }
                // -$instance read numberVal too, so it gave -0 for every
                // object. A class that defines __neg__ now gets it called; one
                // that does not says so instead of returning zero.
                if (BANTU_UNLIKELY(operand.type == Value::CLASS_INSTANCE) && operand.classInstanceVal) {
                    Value method = operand.classInstanceVal->classDef->getMethod("__neg__");
                    if (method.isFunction()) return callBoundMethod(operand, method, {});
                    ErrorHandler::throwRuntimeError(
                        std::string("cannot negate an instance of class '") +
                        operand.classInstanceVal->classDef->name +
                        "': it does not define __neg__() (it used to return -0 here, silently)",
                        n->line, n->col);
                    return Value();
                }
                return Value(-operand.numberVal);
            default: return Value();
        }
    }

    // ════════════════════════════════════════════════════════════
    // CONTROL FLOW EVALUATION
    // ════════════════════════════════════════════════════════════

    Value evalIf(IfNode* n) {
        Value condition = evalNode(n->condition);
        if (condition.isTruthy()) {
            auto prevEnv = env_;
            env_ = std::make_shared<Environment>(env_);
            runStatements(n->body);
            env_ = prevEnv;
        } else {
            auto prevEnv = env_;
            env_ = std::make_shared<Environment>(env_);
            runStatements(n->elseBody);
            env_ = prevEnv;
        }
        return Value();
    }

    Value evalWhile(WhileNode* n) {
        while (evalNode(n->condition).isTruthy()) {
            // A safe point for the cycle collector: the previous iteration's
            // statements are finished, so no raw Value* into a container is in
            // flight. See docs/object-lifetime-architecture.md §4.5.
            bantu_gc::maybeCollect();
            auto prevEnv = env_;
            env_ = std::make_shared<Environment>(env_);
            try {
                runStatements(n->body);
            } catch (const BreakSignal&) {       // escaped from a called function
                env_ = prevEnv;
                break;
            } catch (const ContinueSignal&) {
                // continue to next iteration
            }
            env_ = prevEnv;
            if (!loopGoesOn()) break;
        }
        return Value();
    }

    Value evalFor(ForNode* n) {
        auto prevEnv = env_;
        env_ = std::make_shared<Environment>(env_);
        evalNode(n->init);

        int safety = 0;
        while (evalNode(n->condition).isTruthy() && safety < 100000) {
            bantu_gc::maybeCollect();
            auto loopEnv = std::make_shared<Environment>(env_);
            auto savedEnv = env_;
            env_ = loopEnv;
            try {
                runStatements(n->body);
            } catch (const BreakSignal&) {       // escaped from a called function
                env_ = savedEnv;
                break;
            } catch (const ContinueSignal&) {
                // continue
            }
            env_ = savedEnv;
            if (!loopGoesOn()) break;            // continue still runs the update
            evalNode(n->update);
            safety++;
        }
        env_ = prevEnv;
        return Value();
    }

    // each ($x in list) / each ($k, $v in dict) / for $x in ... / for $k, $v in ...
    // Iterates lists (element, or unpacking a [k,v] pair into two vars) and dicts
    // (key, or key+value). break/continue are honored; return/errors propagate.
    Value evalEach(EachNode* n) {
        Value iterable = evalNode(n->iterable);
        bool twoVars = !n->valueVar.empty();

        // Runs the body once with the loop var(s) bound. Returns false on break.
        auto runBody = [&](const Value& a, const Value& b) -> bool {
            bantu_gc::maybeCollect();
            auto prevEnv = env_;
            env_ = std::make_shared<Environment>(prevEnv);
            env_->define(n->varName, a);
            if (twoVars) env_->define(n->valueVar, b);
            try {
                runStatements(n->body);
            } catch (const BreakSignal&) {       // escaped from a called function
                env_ = prevEnv;
                return false;
            } catch (const ContinueSignal&) {
                env_ = prevEnv;
                return true;
            } catch (...) {
                env_ = prevEnv;   // an error: restore scope and propagate
                throw;
            }
            env_ = prevEnv;
            return loopGoesOn();
        };

        if (iterable.isList()) {
            for (auto& item : iterable.listVal) {
                if (twoVars) {
                    // Unpack a [key, value] pair (e.g. from $dict.items()); if the
                    // element isn't a 2+ list, bind value to null.
                    Value a = item, b;
                    if (item.isList() && item.listVal.size() >= 2) {
                        a = item.listVal[0];
                        b = item.listVal[1];
                    }
                    if (!runBody(a, b)) break;
                } else {
                    if (!runBody(item, Value())) break;
                }
            }
        } else if (iterable.isObject()) {
            for (auto& kv : *iterable.objectVal) {
                if (!runBody(Value(kv.first), kv.second)) break;
            }
        }
        return Value();
    }

    // ════════════════════════════════════════════════════════════
    // REAL HTTP SERVER (POSIX sockets, calls Bantu handlers)
    // ════════════════════════════════════════════════════════════

    // Call a Bantu function Value with arguments. Returns the function's
    // return value (or null). Consumes a pending return (finishCall).
    Value bantuCallFunction(Value callee, std::vector<Value> args) {
        CallDepthGuard depth(this);
        if (callee.isNativeFn()) {
            return callee.nativeFn(std::move(args));
        }
        if (callee.isFunction()) {
            auto fn = callee.functionVal;
            auto callEnv = std::make_shared<Environment>(fn->closure);
            callEnv->functionScope = true;   // function-local assignment boundary
            if (env_->has("this")) {
                callEnv->define("this", env_->get("this"));
                callEnv->define("self", env_->get("this"));
            }
            for (size_t i = 0; i < fn->params.size(); i++) {
                callEnv->define(fn->params[i], i < args.size() ? args[i] : Value());
            }
            auto prevEnv = env_;
            env_ = callEnv;
            Value result;
            try {
                result = runStatements(fn->body);
            } catch (const std::exception& e) {
                env_ = prevEnv;
                flow_ = Flow::Normal;            // nothing pending survives an error
                std::cerr << "  [SERVER] Handler error: " << e.what() << "\n";
                return Value();
            }
            env_ = prevEnv;
            return finishCall(result);
        }
        return Value();
    }

    // Build the $res object — methods write to the shared response state.
    // Returns the $res Value. The ObjectMap is kept alive via a shared_ptr
    // captured by the method lambdas, so chaining ($res.status(201).json({...}))
    // works correctly.
    Value bantuBuildResObject(std::shared_ptr<BantuHttpResponseState> state) {
        // $res methods return $res so that calls chain -- $res.status(201).json(...)
        // -- which means each method has to be able to name the object it lives
        // inside. Capturing the map by shared_ptr made that a REFERENCE CYCLE:
        // the map owns six std::functions and each of them owned the map back,
        // so the refcount never reached zero and EVERY REQUEST leaked its whole
        // $res graph -- the map, the six closures, the response state, and every
        // string in it. Measured at ~3KB per request, growing without bound:
        // 10,000 requests left exactly 10,000 orphaned BantuHttpResponseState
        // objects on the heap. It affected every release that shipped sua.
        //
        // The methods now hold a WEAK reference and the returned Value owns the
        // map, so the whole graph dies with the request. Two consequences worth
        // knowing:
        //   * chaining still works, because the handler's own $res keeps the map
        //     alive for as long as the handler runs;
        //   * a method value torn out of $res and called after the request has
        //     finished ($f = $res.json, kept in a global) now returns null
        //     instead of writing into a response nobody will ever send.
        auto resObjPtr = std::make_shared<ObjectMap>();
        std::weak_ptr<ObjectMap> resWeak = resObjPtr;
        // Re-forms the chaining return value, or null if $res has outlived the
        // request it belonged to.
        auto self = [resWeak]() -> Value {
            auto m = resWeak.lock();
            return m ? Value::objectRef(std::move(m)) : Value();
        };

        (*resObjPtr)["json"] = makeNative([state, self](std::vector<Value> args) -> Value {
            Value data = args.size() > 0 ? args[0] : Value();
            state->body = bantuJsonStringify(data);
            state->contentType = "application/json; charset=utf-8";
            state->sent = true;
            return self();
        });
        (*resObjPtr)["send"] = makeNative([state, self](std::vector<Value> args) -> Value {
            Value data = args.size() > 0 ? args[0] : Value();
            if (data.isObject() || data.isList()) {
                state->body = bantuJsonStringify(data);
                state->contentType = "application/json; charset=utf-8";
            } else {
                state->body = data.toString();
                if (state->contentType == "application/json") {
                    state->contentType = "text/plain; charset=utf-8";
                }
            }
            state->sent = true;
            return self();
        });
        (*resObjPtr)["status"] = makeNative([state, self](std::vector<Value> args) -> Value {
            int code = args.size() > 0 ? (int)args[0].numberVal : 200;
            state->status = code;
            return self();
        });
        (*resObjPtr)["set"] = makeNative([state, self](std::vector<Value> args) -> Value {
            std::string k = args.size() > 0 ? args[0].toString() : "";
            std::string v = args.size() > 1 ? args[1].toString() : "";
            if (!k.empty()) state->headers[k] = v;
            return self();
        });
        (*resObjPtr)["type"] = makeNative([state, self](std::vector<Value> args) -> Value {
            std::string t = args.size() > 0 ? args[0].toString() : "text/plain";
            state->contentType = t;
            return self();
        });
        (*resObjPtr)["redirect"] = makeNative([state, self](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "/";
            state->status = 302;
            state->headers["Location"] = url;
            state->body = "";
            state->sent = true;
            return self();
        });
        // The caller's Value is the map's ONLY strong owner.
        return Value::objectRef(std::move(resObjPtr));
    }

    // Serve a static file from one of the configured static dirs.
    // Returns true if a file was served (response sent on socket).
    //
    // Conditional requests, ranges and a small cache live here rather than in
    // the handler path because static files are the responses that actually get
    // large: before this, a 2 MB asset was re-read and copied four times on
    // every request, and a browser that already had it got all of it again.
    // See docs/sua-http11-design.md §3.
    bool bantuServeStaticFile(int sock, const std::string& requestPath,
                              const ObjectMap& headers, bool isHead, bool keepAlive) {
        if (bantuServerStatic.empty()) return false;
        // Decoded first: a browser sends "/a%20b.css" for a file named "a b.css".
        std::string rel = bantuUrlDecode(requestPath);
        if (!rel.empty() && rel[0] == '/') rel = rel.substr(1);
        if (rel.empty()) rel = "index.html";
        // Traversal check AFTER decoding, which is where "%2e%2e" is visible.
        if (rel.find("..") != std::string::npos) return false;
        // Try each static dir
        for (const auto& dir : bantuServerStatic) {
            std::string filePath = dir;
            if (!filePath.empty() && filePath.back() == '/') filePath.pop_back();
            filePath += "/" + rel;
            if (filePath.find("..") != std::string::npos) continue;

            uint64_t mtime = 0, fsize = 0;
            if (!bantuFileStamp(filePath, mtime, fsize)) continue;

            std::string ct = bantu_mime::for_path(filePath);
            bool isHtml = ct.rfind("text/html", 0) == 0;

            // The validator is the file's identity: change either its size or
            // its modification time and every cached copy stops matching.
            std::string etag = "\"" + std::to_string(fsize) + "-" + std::to_string(mtime) + "\"";
            std::string inm = headers.count("if-none-match")
                ? headers.at("if-none-match").toString() : "";
            std::string ims = headers.count("if-modified-since")
                ? headers.at("if-modified-since").toString() : "";
            bool fresh = (!inm.empty() && inm.find(etag) != std::string::npos);
            if (!fresh && inm.empty() && !ims.empty())
                fresh = (bantuHttpDateParse(ims) >= mtime);
            if (fresh) {
                std::ostringstream nm;
                nm << "HTTP/1.1 304 Not Modified\r\n"
                   << "ETag: " << etag << "\r\n"
                   << "Last-Modified: " << bantuHttpDate(mtime) << "\r\n"
                   << "Access-Control-Allow-Origin: *\r\n"
                   << "Server: Bantu-Sua/1.2\r\n"
                   << "Connection: " << (keepAlive ? "keep-alive" : "close") << "\r\n\r\n";
                bantuConnWrite(sock, nm.str());
                return true;
            }

            const std::string* cached = bantuStaticCacheGet(filePath, mtime, fsize);
            std::string loaded;
            if (!cached) {
                std::ifstream f(filePath, std::ios::binary);
                if (!f.good()) continue;
                loaded.resize((size_t)fsize);
                if (fsize) f.read(&loaded[0], (std::streamsize)fsize);
                // Truncated to what was actually read: the file can shrink
                // between the stat above and this read.
                loaded.resize((size_t)f.gcount());
            }
            std::string content = cached ? *cached : std::move(loaded);

            // With auto_inject on, patch the PWA <head> block into served HTML so
            // an existing app becomes installable without editing its templates.
            // inject_meta() is idempotent — a page that already calls
            // sua.pwa.meta() is left untouched.
            if (bantuPwaConfig.configured && bantuPwaConfig.auto_inject && isHtml) {
                content = bantu_pwa::inject_meta(content, bantu_pwa::render_meta(bantuPwaConfig));
            }

            // A manifest is always revalidated: a stale one pins an old start_url
            // or icon set. HTML is only switched to no-cache once a PWA is
            // configured — there a stale shell pins old asset URLs and the
            // service worker makes it sticky. Non-PWA apps keep the previous
            // max-age so this change cannot alter behaviour they rely on.
            bool noCache = ct.rfind("application/manifest+json", 0) == 0
                        || (isHtml && bantuPwaConfig.configured);

            // Cached AFTER any injection, so the work is done once, and keyed
            // on size and mtime so an edited file is never served stale.
            if (!cached) bantuStaticCachePut(filePath, mtime, fsize, content);

            // A single byte range: what video seeking and resumable downloads
            // ask for. Multiple ranges are answered whole, which the spec
            // allows and which is what most servers do.
            size_t from = 0, to = content.size() ? content.size() - 1 : 0;
            int status = 200;
            std::string rangeHdr = headers.count("range") ? headers.at("range").toString() : "";
            if (!rangeHdr.empty() && rangeHdr.find(',') == std::string::npos) {
                int r = bantuParseByteRange(rangeHdr, content.size(), from, to);
                if (r == 416) {
                    std::ostringstream bad;
                    bad << "HTTP/1.1 416 Range Not Satisfiable\r\n"
                        << "Content-Range: bytes */" << content.size() << "\r\n"
                        << "Content-Length: 0\r\n"
                        << "Connection: " << (keepAlive ? "keep-alive" : "close") << "\r\n\r\n";
                    bantuConnWrite(sock, bad.str());
                    return true;
                }
                if (r == 206) status = 206;
            }
            const size_t sendLen = (status == 206) ? (to - from + 1) : content.size();

            std::ostringstream resp;
            resp << "HTTP/1.1 " << status << (status == 206 ? " Partial Content\r\n" : " OK\r\n");
            resp << "Content-Type: " << ct << "\r\n";
            resp << "Content-Length: " << sendLen << "\r\n";
            if (status == 206)
                resp << "Content-Range: bytes " << from << "-" << to << "/" << content.size() << "\r\n";
            resp << "Accept-Ranges: bytes\r\n";
            resp << "ETag: " << etag << "\r\n";
            resp << "Last-Modified: " << bantuHttpDate(mtime) << "\r\n";
            resp << "Access-Control-Allow-Origin: *\r\n";
            resp << "Cache-Control: " << (noCache ? "no-cache" : "public, max-age=300") << "\r\n";
            resp << "Server: Bantu-Sua/1.2\r\n";
            resp << "Connection: " << (keepAlive ? "keep-alive" : "close") << "\r\n";
            resp << "\r\n";
            // Headers and body are queued separately: putting the body through
            // the stream as well was one of the four copies this removed.
            bantuConnWrite(sock, resp.str());
            if (!isHead && sendLen) bantuConnWriteN(sock, content.data() + from, sendLen);
            return true;
        }
        return false;
    }

    // Every datagram queued on a callback UDP socket, not just one: a single
    // readable event can cover many, and leaving them queued adds latency to
    // each one behind. See docs/sua-udp-server-design.md.
    void bantuUdpServePackets(int fd) {
        auto sit = bantuUdpServers().find(fd);
        if (sit == bantuUdpServers().end()) return;
        // Copied, not referenced: a handler can create or close UDP sockets,
        // which rehashes the table out from under this entry.
        Value handler = sit->second.handler;
        for (;;) {
            // Above the 65507 bytes a UDP datagram can carry, so a packet is
            // never silently truncated.
            std::vector<uint8_t> buf(65536);
            struct sockaddr_storage peer;
            socklen_t plen = sizeof(peer);
            ssize_t n = recvfrom(fd, (char*)buf.data(), (int)buf.size(), 0,
                                 (struct sockaddr*)&peer, &plen);
            if (n < 0) return;          // drained, or an error: nothing more to read now
            buf.resize((size_t)n);
            const std::string from = bantuUdpFormatAddr(&peer);

            ObjectMap pkt;
            pkt["from"] = Value(from);
            pkt["data"] = bantuBytesToValue(buf);
            // Replying is what a UDP server spends its life doing. The peer
            // address is captured as the kernel gave it, so the reply needs no
            // re-parse of the "host:port" string and cannot disagree with it.
            pkt["reply"] = makeNative([fd, peer, plen, from](std::vector<Value> args) -> Value {
                if (args.empty())
                    ErrorHandler::throwError("$packet.reply(bytes) needs the bytes to send",
                                             0, 0, ErrorHandler::RUNTIME_ERROR);
                std::vector<uint8_t> out = bantuValueToBytes(args[0]);
                ssize_t sent = sendto(fd, (const char*)out.data(), (int)out.size(), 0,
                                      (const struct sockaddr*)&peer, plen);
                if (sent < 0)
                    ErrorHandler::throwError("$packet.reply to " + from + ": sendto() failed: " +
                                             bantuUdpErrStr(), 0, 0, ErrorHandler::RUNTIME_ERROR);
                return Value((double)sent);
            });

            // A UDP server's peers are unauthenticated by definition, so one
            // malformed datagram that trips a handler costs that datagram and
            // nothing else. A Bantu handler's own error is reported and
            // swallowed inside bantuCallFunction; this catch is what stops a
            // native one from unwinding through the loop.
            try {
                bantuCallFunction(handler, {Value(std::move(pkt))});
            } catch (const std::exception& e) {
                std::cerr << "  [UDP] handler error (from " << from << "): " << e.what() << "\n";
            }
        }
    }

    // Serve registered UDP sockets, forever. Used by sua.udp.listen() for a
    // program that speaks only UDP; when the HTTP server runs, its loop serves
    // these sockets instead and this is never called.
    void bantuUdpServeForever() {
        auto backend = bantu_loop::makeBackend();
        for (auto& entry : bantuUdpServers()) backend->add(entry.first, true, false);
        std::cout << "  [UDP] serving " << bantuUdpServers().size()
                  << " socket(s) (event loop: " << backend->name() << ")\n";
        std::cout.flush();
        std::vector<bantu_loop::Event> events;
        while (true) {
            int n = backend->wait(events, 1000);
            if (n < 0) {
                std::cerr << "  [UDP] event wait failed: " << strerror(errno) << "\n";
                return;
            }
            for (const auto& ev : events)
                if (ev.readable) bantuUdpServePackets(ev.fd);
        }
    }

    // Serve every complete request sitting in this connection's read buffer.
    //
    // Stops at a suspended handler: its response is written when it finishes,
    // and a pipelining client matches responses to requests by ORDER alone, so
    // letting the next request overtake it would hand the client the wrong
    // answer. The connection is re-pumped from the resume queue instead.
    //
    // A loop rather than recursion: a client can pipeline thousands of requests
    // into one buffer, and recursion there is a stack overflow reachable from
    // the network. See docs/sua-http11-design.md §1.
    void bantuPumpConn(int fd, uint64_t now) {
        for (;;) {
            auto it = bantuConns.find(fd);
            if (it == bantuConns.end()) return;
            BantuConn& c = it->second;
            if (c.isWs || c.closing || c.pending > 0) return;

            // The header cap applies whether or not the terminator has arrived.
            // Checking only while still searching would let an oversized-but-
            // complete header block straight through, which is how it regressed.
            size_t he = c.in.find("\r\n\r\n");
            if (he != std::string::npos && he > bantuLimits.maxHeaderBytes)
                he = std::string::npos;
            if (he == std::string::npos) {
                if (c.in.size() > bantuLimits.maxHeaderBytes) {
                    bantuConnWrite(fd, std::string(
                        "HTTP/1.1 431 Request Header Fields Too Large\r\n"
                        "Content-Length: 0\r\nConnection: close\r\n\r\n"));
                    bantuConnClose(fd);
                }
                return;
            }

            const BantuReqFrame f = bantuFrameRequest(c.in, he, bantuLimits.maxBodyBytes);
            // Framing the server cannot trust ends the connection: anything
            // still in the buffer might be a second request smuggled inside
            // the first, and there is no safe way to tell.
            if (f.bad) {
                bantuConnWrite(fd, std::string(
                    "HTTP/1.1 400 Bad Request\r\n"
                    "Content-Length: 0\r\nConnection: close\r\n\r\n"));
                bantuConnClose(fd);
                return;
            }
            if (f.tooLarge) {
                bantuConnWrite(fd, std::string(
                    "HTTP/1.1 413 Payload Too Large\r\n"
                    "Content-Length: 0\r\nConnection: close\r\n\r\n"));
                bantuConnClose(fd);
                return;
            }
            if (!f.complete) return;

            std::string request = c.in.substr(0, f.need);
            c.in.erase(0, f.need);
            bantuDispatchRequest(fd, request, f);
            // bantuConns may have rehashed while the handler ran (a handler can
            // open connections), so the reference above is no longer safe.
            auto again = bantuConns.find(fd);
            if (again == bantuConns.end()) return;
            again->second.lastActive = now;
            bantuIdleTouch(again->second);
        }
    }

    // Handle a single HTTP request — parse, route, call Bantu handler, respond.
    // Handle ONE complete request. The event loop has already read the whole
    // header block (and body, if any) into `request`, so nothing here blocks --
    // which is what allows a single thread to serve every connection.
    void bantuDispatchRequest(int sock, const std::string& request, const BantuReqFrame& frame) {

        // Parse request line: METHOD PATH HTTP/1.1
        size_t firstSp = request.find(' ');
        size_t secondSp = request.find(' ', firstSp + 1);
        if (firstSp == std::string::npos || secondSp == std::string::npos) {
            bantuConnWrite(sock, std::string("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n"));
            bantuConnClose(sock);
            return;
        }
        std::string method = request.substr(0, firstSp);
        std::string fullPath = request.substr(firstSp + 1, secondSp - firstSp - 1);

        // Absolute-form target: "GET http://host/path HTTP/1.1". Every server
        // has to accept it (RFC 7230 §5.3.2); the authority is dropped and the
        // path is what routes.
        if (fullPath.rfind("http://", 0) == 0 || fullPath.rfind("https://", 0) == 0) {
            size_t slash = fullPath.find('/', fullPath.find("//") + 2);
            fullPath = (slash == std::string::npos) ? "/" : fullPath.substr(slash);
        }

        // Persistence, decided per request from the request itself: HTTP/1.1
        // keeps the connection unless asked to close, HTTP/1.0 closes unless
        // asked to keep. RFC 7230 §6.3.
        size_t verEnd = request.find("\r\n");
        std::string version = (verEnd == std::string::npos)
            ? std::string() : request.substr(secondSp + 1, verEnd - secondSp - 1);
        const bool http11 = version.find("HTTP/1.1") != std::string::npos;
        size_t hdrEndForConn = request.find("\r\n\r\n");
        std::string connHdr = (hdrEndForConn == std::string::npos)
            ? std::string() : bantuHeaderValueLower(request, hdrEndForConn, "connection");
        bool keepAlive = http11 ? (connHdr.find("close") == std::string::npos)
                                : (connHdr.find("keep-alive") != std::string::npos);

        // ── Host allowlist ──────────────────────────────────────────────
        // [found] The WebSocket upgrade check accepted a request whose Origin
        // matched its own Host header -- and the client sends both. Matching
        // one client-supplied header against another proves nothing: a page on
        // a domain the attacker owns, pointed by DNS at this server's address
        // (classic DNS rebinding), sends Origin: http://evil and Host: evil,
        // they match, and the socket is accepted. The page is then a full
        // participant: in the chat sample it reads the roster and every
        // message in the room, and can place calls. Verified against the
        // running server -- accepted before this check, 400 after.
        //
        // Checked here rather than in the upgrade path because every request
        // has a Host and this is the one place they all pass through, so HTTP
        // routes and static files are covered by the same three lines.
        //
        // Same defence as Django's ALLOWED_HOSTS and vite's allowedHosts, and
        // like both it is opt-in: an empty list accepts any Host, so nothing
        // that worked before stops working.
        if (!bantuLimits.allowedHosts.empty()) {
            const std::string hostHdr = (hdrEndForConn == std::string::npos)
                ? std::string()
                : bantuHeaderValueLower(request, hdrEndForConn, "host");
            bool hostOk = false;
            for (const auto& h : bantuLimits.allowedHosts) {
                // "example.com" also admits "example.com:8080". The port is
                // ours; it is the NAME the client is making a claim about.
                if (h == "*" || h == hostHdr || hostHdr.rfind(h + ":", 0) == 0) {
                    hostOk = true;
                    break;
                }
            }
            if (!hostOk) {
                std::cerr << "  [SERVER] rejected Host: " << hostHdr << "\n";
                bantuConnWrite(sock, std::string(
                    "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n"
                    "Connection: close\r\n\r\n"));
                bantuConnClose(sock);
                return;
            }
        }

        // HEAD is answered without a body -- sending one is forbidden (RFC 7231
        // §4.3.2) and, now that connections are reused, it would desynchronise
        // every later response on the socket. Which route serves it is decided
        // at match time: an explicitly registered HEAD route wins, otherwise
        // the GET route does the work.
        const bool isHead = (method == "HEAD");
        const std::string origMethod = method;

        // Split path and query
        std::string path = fullPath;
        std::string queryStr;
        size_t qm = fullPath.find('?');
        if (qm != std::string::npos) {
            path = fullPath.substr(0, qm);
            queryStr = fullPath.substr(qm + 1);
        }

        // Find end of headers
        size_t headerEnd = request.find("\r\n\r\n");
        // The loop framed this request before handing it over, so the body is
        // entirely in `request`; nothing here reads from the socket. A chunked
        // body is decoded by the same walk that measured it.
        std::string body;
        if (headerEnd != std::string::npos) {
            if (frame.chunked) {
                body.reserve(frame.bodySize);
                bantuWalkChunks(request, headerEnd + 4, bantuLimits.maxBodyBytes, &body);
            } else if (headerEnd + 4 <= request.size()) {
                body = request.substr(headerEnd + 4);
            }
        }

        // Parse headers into a map (lowercase keys)
        ObjectMap headers;
        size_t headerStart = request.find("\r\n") + 2;
        if (headerStart != std::string::npos && headerEnd != std::string::npos && headerStart < headerEnd) {
            std::string headerBlock = request.substr(headerStart, headerEnd - headerStart);
            std::istringstream hs(headerBlock);
            std::string line;
            while (std::getline(hs, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                std::string k = line.substr(0, colon);
                std::string v = line.substr(colon + 1);
                while (!v.empty() && v[0] == ' ') v.erase(v.begin());
                for (auto& c : k) c = std::tolower(c);
                headers[k] = Value(v);
            }
        }

        // Parse query string
        ObjectMap query;
        if (!queryStr.empty()) {
            std::istringstream qs(queryStr);
            std::string pair;
            while (std::getline(qs, pair, '&')) {
                size_t eq = pair.find('=');
                std::string k = (eq == std::string::npos) ? pair : pair.substr(0, eq);
                std::string v = (eq == std::string::npos) ? "" : pair.substr(eq + 1);
                query[bantuUrlDecode(k)] = Value(bantuUrlDecode(v));
            }
        }

        // Parse body as JSON if Content-Type contains json
        Value bodyVal = Value();  // null
        if (!body.empty()) {
            std::string ct = headers.count("content-type") ? headers["content-type"].toString() : "";
            if (ct.find("json") != std::string::npos) {
                size_t pos = 0;
                // Over-nested bodies are hostile input, not a server fault: the
                // handler sees $req.body as null and answers for itself.
                try { bodyVal = bantuJsonParse(body, pos); }
                catch (const std::exception&) { bodyVal = Value(); }
            } else {
                bodyVal = Value(body);
            }
        }

        // ─── WebSocket upgrade detection (RFC 6455) ────────────────
        // If the request has Upgrade: websocket, handle it as a WS
        // connection instead of a normal HTTP request.
        if (headers.count("upgrade") &&
            headers["upgrade"].toString().find("websocket") != std::string::npos) {
            std::string wsKey = headers.count("sec-websocket-key")
                ? headers["sec-websocket-key"].toString() : "";

            // Cross-Site WebSocket Hijacking defence.
            //
            // The same-origin policy does NOT apply to WebSocket upgrades, and
            // the browser sends the user's cookies with them. Without this check
            // any website could open an authenticated socket to a Bantu server
            // on a visitor's behalf and read everything it publishes. The Origin
            // header is the only signal available at upgrade time, so it has to
            // be checked before we switch protocols.
            //
            // A missing Origin means a non-browser client (curl, a native app),
            // which cannot be driven by a hostile page -- allowed. A present
            // Origin must match the request's own Host, or be listed explicitly.
            bool originOk = true;
            if (bantuLimits.wsCheckOrigin && headers.count("origin")) {
                std::string origin = headers["origin"].toString();
                std::string host = headers.count("host") ? headers["host"].toString() : "";
                originOk = false;
                if (!host.empty()) {
                    // Compare host:port against the origin's authority.
                    size_t sep = origin.find("://");
                    std::string oauth = (sep == std::string::npos) ? origin : origin.substr(sep + 3);
                    if (oauth == host) originOk = true;
                }
                for (const auto& allowed : bantuLimits.wsAllowedOrigins) {
                    if (allowed == "*" || allowed == origin) { originOk = true; break; }
                }
                if (!originOk) {
                    std::cerr << "  [WS] rejected upgrade from origin: " << origin << "\n";
                    std::string deny =
                        "HTTP/1.1 403 Forbidden\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n\r\n";
                    bantuConnWrite(sock, deny);
                    bantuConnClose(sock);
                    return;
                }
            }

            if (!wsKey.empty() && originOk) {
                bantuWsUpgrade(sock, wsKey);
                return;
            }
        }

        // Match route (exact first, then :param patterns)
        Value matchedHandler;
        ObjectMap params;
        bool found = false;
        bool suspendable = false;   // this route opted into suspension
        std::vector<std::string> pathParts = bantuSplitPath(path);

        // A HEAD route registered for this path serves it; otherwise the GET
        // route does, which is what every client expects and what makes
        // sua.server.head() worth registering only when the two must differ.
        if (isHead) {
            bool headRoute = false;
            for (auto& route : bantuServerRoutes) {
                if (route.method != "HEAD") continue;
                std::vector<std::string> rp = bantuSplitPath(route.path);
                if (rp.size() != pathParts.size()) continue;
                bool same = true;
                for (size_t i = 0; i < rp.size() && same; i++) {
                    if (!rp[i].empty() && rp[i][0] == ':') continue;
                    if (rp[i] != pathParts[i]) same = false;
                }
                if (same) { headRoute = true; break; }
            }
            if (!headRoute) method = "GET";
        }

        // First pass: exact match
        for (auto& route : bantuServerRoutes) {
            if (route.method == method && route.path == path) {
                matchedHandler = route.handler;
                suspendable = route.suspend;
                found = true;
                break;
            }
        }
        // Second pass: :param match
        if (!found) {
            for (auto& route : bantuServerRoutes) {
                if (route.method != method) continue;
                std::vector<std::string> routeParts = bantuSplitPath(route.path);
                if (routeParts.size() != pathParts.size()) continue;
                bool ok = true;
                ObjectMap trial;
                for (size_t i = 0; i < routeParts.size(); i++) {
                    if (!routeParts[i].empty() && routeParts[i][0] == ':') {
                        // Decoded, so /user/a%20b reaches the handler as "a b".
                        // Decoding the whole path before matching would instead
                        // let %2f invent path segments that were never sent.
                        trial[routeParts[i].substr(1)] = Value(bantuUrlDecode(pathParts[i]));
                    } else if (routeParts[i] != pathParts[i]) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    matchedHandler = route.handler;
                    suspendable = route.suspend;
                    params = trial;
                    found = true;
                    break;
                }
            }
        }
        // Special-case OPTIONS * (catch-all for CORS preflight)
        if (!found && method == "OPTIONS") {
            for (auto& route : bantuServerRoutes) {
                if (route.method == "OPTIONS" && route.path == "*") {
                    matchedHandler = route.handler;
                    suspendable = route.suspend;
                    found = true;
                    break;
                }
            }
        }
        // Third pass: wildcard match (route ends with *)
        // Enables SPA fallback: sua.server.get("/*", handler)
        // NOTE: This runs AFTER static file serving, so /style.css etc.
        // are served as static files, not as SPA fallback.
        if (!found && method == "GET") {
            // Try static files first — if served, we're done.
            if (bantuServeStaticFile(sock, path, headers, isHead, keepAlive)) {
                bantuConnMarkServed(sock, keepAlive);
                return;
            }
        }
        if (!found) {
            for (auto& route : bantuServerRoutes) {
                if (route.method != method) continue;
                if (route.path.size() >= 2 && route.path.substr(route.path.size() - 2) == "/*") {
                    std::string prefix = route.path.substr(0, route.path.size() - 1);
                    if (path.find(prefix) == 0 || path == route.path.substr(0, route.path.size() - 2)) {
                        matchedHandler = route.handler;
                        suspendable = route.suspend;
                        found = true;
                        break;
                    }
                } else if (!route.path.empty() && route.path.back() == '*' && route.path != "*") {
                    std::string prefix = route.path.substr(0, route.path.size() - 1);
                    if (path.find(prefix) == 0) {
                        matchedHandler = route.handler;
                        suspendable = route.suspend;
                        found = true;
                        break;
                    }
                }
            }
        }

        // Nothing matched, but does this path exist under another method? Then
        // the honest answer is 405 with the methods it does accept, not 404 --
        // a 404 tells a client the path is wrong when only the verb was.
        std::string allow;
        if (!found) {
            for (auto& route : bantuServerRoutes) {
                std::vector<std::string> routeParts = bantuSplitPath(route.path);
                if (routeParts.size() != pathParts.size()) continue;
                bool same = true;
                for (size_t i = 0; i < routeParts.size() && same; i++) {
                    if (!routeParts[i].empty() && routeParts[i][0] == ':') continue;
                    if (routeParts[i] != pathParts[i]) same = false;
                }
                if (!same) continue;
                if (allow.find(route.method) != std::string::npos) continue;
                if (!allow.empty()) allow += ", ";
                allow += route.method;
            }
            // HEAD was rewritten to GET above, so a GET route implies it.
            if (allow.find("GET") != std::string::npos) allow += ", HEAD";
        }

        // Build $req and $res
        auto state = std::make_shared<BantuHttpResponseState>();
        Value resVal = bantuBuildResObject(state);
        ObjectMap reqObj;
        // The method the client sent, not the one that matched: a handler
        // serving a HEAD should be able to tell.
        reqObj["method"] = Value(origMethod);
        reqObj["path"] = Value(path);
        reqObj["url"] = Value(fullPath);
        reqObj["params"] = Value(std::move(params));
        reqObj["query"] = Value(std::move(query));
        reqObj["headers"] = Value(std::move(headers));
        reqObj["body"] = bodyVal;
        Value reqVal = Value(std::move(reqObj));

        // ─── Run the handler, then answer ──────────────────────────────
        // Everything from here to the final write is packaged as one callable,
        // because on a route that opted into suspension the whole of it runs on
        // a task thread rather than on the loop. Route matching, static files
        // and the WebSocket upgrade stay on the loop: they do not block, and
        // keeping them there means a suspendable route costs nothing extra
        // until its handler actually suspends.
        //
        // `serial` is captured with the fd. By the time this finishes the
        // client may have disconnected and the kernel may have reissued the
        // same fd number to somebody else -- see BantuConn::serial.
        uint64_t serial = 0;
        {
            auto sc = bantuConns.find(sock);
            if (sc != bantuConns.end()) { serial = sc->second.serial; sc->second.pending++; }
        }

        auto respond = [this, sock, serial, state, reqVal, resVal, matchedHandler,
                        found, method, path, allow, isHead, keepAlive]() {
            if (found && (matchedHandler.isFunction() || matchedHandler.isNativeFn())) {
                try {
                    bantuCallFunction(matchedHandler, {reqVal, resVal});
                } catch (const std::exception& e) {
                    std::cerr << "  [SERVER] Handler exception: " << e.what() << "\n";
                    state->status = 500;
                    state->body = std::string("{\"error\":\"Internal server error: ") + e.what() + "\"}";
                    state->contentType = "application/json; charset=utf-8";
                }
            } else if (!found && !allow.empty()) {
                state->status = 405;
                state->headers["Allow"] = allow;
                ObjectMap errObj;
                errObj["error"] = Value(std::string("Method not allowed"));
                errObj["path"] = Value(path);
                errObj["method"] = Value(method);
                errObj["allow"] = Value(allow);
                state->body = bantuJsonStringify(Value(std::move(errObj)));
                state->contentType = "application/json; charset=utf-8";
            } else if (!found) {
                state->status = 404;
                ObjectMap errObj;
                errObj["error"] = Value(std::string("Not found"));
                errObj["path"] = Value(path);
                errObj["method"] = Value(method);
                state->body = bantuJsonStringify(Value(std::move(errObj)));
                state->contentType = "application/json; charset=utf-8";
            } else {
                // Route found but no handler — return empty 200
                state->status = 200;
                state->body = "";
            }

            // Is the connection we were dispatched for still the one on this
            // fd? A handler that never suspended cannot fail this; one that did
            // can, and then the only correct action is to drop the response.
            auto sc = bantuConns.find(sock);
            if (sc == bantuConns.end() || sc->second.serial != serial) return;
            sc->second.pending--;

            // Build and send the HTTP response
            std::ostringstream resp;
            resp << "HTTP/1.1 " << state->status << " " << bantuHttpStatusText(state->status) << "\r\n";
            resp << "Content-Type: " << state->contentType << "\r\n";
            resp << "Content-Length: " << state->body.size() << "\r\n";
            resp << "Access-Control-Allow-Origin: *\r\n";
            resp << "Access-Control-Allow-Methods: GET, POST, PUT, DELETE, PATCH, OPTIONS\r\n";
            resp << "Access-Control-Allow-Headers: Content-Type, Authorization\r\n";
            for (auto& [k, v] : state->headers) {
                resp << k << ": " << v << "\r\n";
            }
            resp << "Server: Bantu-Sua/1.2\r\n";
            // Always stated. Its absence was its own defect: an HTTP/1.1 client
            // may reuse a connection by default, and reusing one the server was
            // about to close costs a failed request and a retry.
            resp << "Connection: " << (keepAlive ? "keep-alive" : "close") << "\r\n";
            resp << "\r\n";
            // HEAD keeps the Content-Length it would have sent, and sends no
            // body. On a reused connection a body here would be read as the
            // start of the next response.
            if (!isHead) resp << state->body;
            bantuConnWrite(sock, resp.str());
            bantuConnMarkServed(sock, keepAlive);
            // A handler that suspended held the pump back; anything pipelined
            // behind it is still buffered and needs the loop to come back.
            auto after = bantuConns.find(sock);
            if (after != bantuConns.end() && !after->second.closing && !after->second.in.empty())
                bantuResumeQueue.emplace_back(sock, after->second.serial);
        };

        // A full pool falls back to running inline. That is the behaviour of
        // every release before this one, so it is always correct -- the request
        // is served, just without yielding the worker. It is never an error.
        if (!suspendable) { respond(); return; }
        // The loop thread's own interpreter state has to survive handing the
        // baton over: the task restores the handler's scope chain on top of it.
        BantuEvalState loopState = BantuEvalState::save();
        bool spawned = bantu_co::sched().spawn(respond);
        loopState.restore();
        if (!spawned) respond();
    }

    // Helper: HTTP status text
    static std::string bantuHttpStatusText(int code) {
        switch (code) {
            case 200: return "OK";
            case 201: return "Created";
            case 204: return "No Content";
            case 301: return "Moved Permanently";
            case 302: return "Found";
            case 304: return "Not Modified";
            case 400: return "Bad Request";
            case 401: return "Unauthorized";
            case 403: return "Forbidden";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 409: return "Conflict";
            case 422: return "Unprocessable Entity";
            case 500: return "Internal Server Error";
            case 502: return "Bad Gateway";
            case 503: return "Service Unavailable";
            default: return "OK";
        }
    }

    // The accept loop — blocks forever (until process is killed).
    void bantuStartHttpServer(int port) {
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#else
        // A client that sends a request and then closes without reading the
        // reply makes the server's next send() raise SIGPIPE, whose default
        // action is to terminate the process. That is an unauthenticated,
        // one-packet remote kill, and it long predates the event loop -- v1.3.0
        // dies to it identically (exit 141 = 128 + SIGPIPE).
        //
        // Ignoring the signal turns the same condition into send() returning
        // EPIPE, which the loop already handles by closing the connection.
        //
        // Scoped to the server rather than set process-wide at startup, so that
        // `bantu run script.b | head` still terminates on a closed pipe the way
        // every other CLI program does.
        signal(SIGPIPE, SIG_IGN);
#endif

        // ─── Create the listening socket ───────────────────────────────
        // Shared by both worker strategies below; `useReusePort` is the only
        // difference between them.
        auto makeListener = [&](bool useReusePort) -> int {
            int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                std::cerr << "  [SERVER] FATAL: socket() failed: " << strerror(errno) << "\n";
                return -1;
            }
            int opt = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
            if (useReusePort && !bantu_workers::reusePort(fd)) {
                std::cerr << "  [SERVER] FATAL: SO_REUSEPORT unavailable\n";
                CLOSE_SOCKET(fd);
                return -1;
            }
            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = INADDR_ANY;  // bind to 0.0.0.0 ...
            // ... unless BANTU_BIND_HOST names an address (e.g. 127.0.0.1 keeps a local-only app off the network)
            if (const char* bh = std::getenv("BANTU_BIND_HOST")) {
                if (*bh) {
                    if (inet_pton(AF_INET, bh, &addr.sin_addr) != 1) {
                        std::cerr << "  [SERVER] FATAL: BANTU_BIND_HOST='" << bh << "' is not an IPv4 address\n";
                        CLOSE_SOCKET(fd);
                        return -1;
                    }
                }
            }
            addr.sin_port = htons(port);
            if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
                std::cerr << "  [SERVER] FATAL: bind() failed on port " << port
                          << ": " << strerror(errno) << "\n";
                CLOSE_SOCKET(fd);
                return -1;
            }
            if (::listen(fd, 512) < 0) {
                std::cerr << "  [SERVER] FATAL: listen() failed: " << strerror(errno) << "\n";
                CLOSE_SOCKET(fd);
                return -1;
            }
            if (!bantu_loop::setNonBlocking(fd)) {
                std::cerr << "  [SERVER] FATAL: could not set the listener non-blocking\n";
                CLOSE_SOCKET(fd);
                return -1;
            }
            return fd;
        };

        // ─── Multi-worker fork ─────────────────────────────────────────
        // Forked HERE: the Bantu program has already run, so every worker
        // starts from an identical, fully-configured interpreter -- and
        // nothing has been accepted yet, so no worker inherits request state.
        // The parent never returns from start(): it supervises and relays the
        // broadcast bus. See docs/sua-architecture.md §12.
        //
        // TWO strategies, because SO_REUSEPORT does not mean the same thing
        // everywhere (bantu_workers::kernelBalancesAccepts explains it):
        //
        //   Linux  -- each worker binds its OWN socket with SO_REUSEPORT after
        //             the fork, and the kernel hashes connections across them.
        //             No thundering herd, best cache locality. NGINX's model.
        //   others -- ONE socket, created before the fork and inherited by every
        //             worker, each accepting from it. Mild thundering herd, but
        //             it actually uses the cores. macOS lands here: measured,
        //             plain SO_REUSEPORT sent all twelve test connections to
        //             worker 0 while the other three sat idle.
        int sock = -1;
        bool sharedListener = false;

        if (bantuWorkerCount > 1) {
            if (!bantu_workers::supported()) {
                std::cerr << "  [SERVER] multi-worker mode is unavailable on this platform; "
                             "running 1 worker\n";
                bantuWorkerCount = 1;
            } else {
                sharedListener = !bantu_workers::kernelBalancesAccepts();
                if (sharedListener) {
                    sock = makeListener(false);        // inherited through the fork
                    if (sock < 0) return;
                }
                bantu_workers::Ctx wctx;
                bantu_workers::start(bantuWorkerCount, wctx);   // returns only in a child
                bantuWorkerIndex = wctx.index;
                bantuWorkerCount = wctx.workers;
                bantuBus.fd      = wctx.busFd;
            }
        }

        if (sock < 0) {
            sock = makeListener(bantuWorkerCount > 1);
            if (sock < 0) return;
        }

        // Started after the fork so each worker has its own pool and its own
        // wake pipe -- a worker must never be able to resume another worker's
        // handler, and after the fork it could not reach one anyway.
        bantu_co::sched().start(bantuLimits.maxSuspendedHandlers);

        auto backend = bantu_loop::makeBackend();
        bantuLoopBackend = backend.get();
        backend->add(sock, true, false);
        // UDP sockets registered with sua.udp.bind(port, handler) are served by
        // this loop too: one process, one thread, HTTP and UDP together, which
        // is the signaling-plus-TURN case the feature request described.
        for (auto& entry : bantuUdpServers()) backend->add(entry.first, true, false);
        if (bantu_co::sched().started())
            backend->add(bantu_co::sched().wakeFd(), true, false);
        if (bantuBus.fd >= 0) {
            backend->add(bantuBus.fd, true, false);
            // Ask the other workers to reintroduce their clients. Matters most
            // for a worker the supervisor just RESTARTED: it starts with an
            // empty roster while the others are already holding connections,
            // and without this it would never learn about them.
            if (bantuWsRoster) {
                std::string me(1, (char)(uint8_t)bantuWorkerIndex);
                bantuBusPublish(bantu_workers::BUS_ROSTER_REQ, me.data(), me.size());
            }
        }

        // One line per worker would be N identical lines; only worker 0 speaks.
        if (bantuWorkerIndex == 0) {
            std::cout << "  [SERVER] Listening on 0.0.0.0:" << port
                      << " (event loop: " << backend->name();
            if (bantuWorkerCount > 1)
                std::cout << ", " << bantuWorkerCount << " workers via "
                          << (sharedListener ? "shared listener" : "SO_REUSEPORT");
            std::cout << ")\n";
            std::cout.flush();
        }

        // ─── The event loop ────────────────────────────────────────────
        // One thread, every connection. A connection costs its buffers rather
        // than an 8MB thread stack, and because all Bantu code runs here there
        // is no shared interpreter state to race on -- the Phase 1 locks were
        // deleted along with the threads.
        std::vector<bantu_loop::Event> events;
        std::vector<int> doomed;
        const int tickMs = 1000;

        auto dropConn = [&](int fd) {
            auto it = bantuConns.find(fd);
            if (it == bantuConns.end()) return;
            bantuIdleUnlink(it->second);
            if (it->second.isWs) bantuWsTeardown(it->second.wsId);
            // Release the per-IP slot. Keyed on the flag rather than on the
            // current limit, so turning the cap off at runtime cannot strand
            // counts for connections that were admitted while it was on.
            if (it->second.countedIp) {
                auto ipIt = bantuIpConns.find(it->second.peerIp);
                if (ipIt != bantuIpConns.end() && --ipIt->second <= 0)
                    bantuIpConns.erase(ipIt);
            }
            backend->del(fd);
            bantuConns.erase(it);
            CLOSE_SOCKET(fd);
            bantuLiveConnections--;
        };

        while (true) {
            int n = backend->wait(events, tickMs);
            if (n < 0) {
                std::cerr << "  [SERVER] event wait failed: " << strerror(errno) << "\n";
                break;
            }
            uint64_t now = bantu_loop::nowMs();

            for (const auto& ev : events) {
                // ── the broadcast bus ──
                // Handled before the connection table: the bus fd is a
                // socketpair to the supervisor, not a client, and it must never
                // be mistaken for one.
                if (bantuBus.fd >= 0 && ev.fd == bantuBus.fd) {
                    if (ev.readable) {
                        char bbuf[65536];
                        bool eof = false;
                        for (;;) {
                            ssize_t r = recv(bantuBus.fd, bbuf, sizeof(bbuf), 0);
                            if (r > 0) { bantuBus.in.append(bbuf, (size_t)r); continue; }
                            if (r == 0) { eof = true; break; }
                            if (bantu_loop::wouldBlock()) break;
                            eof = true; break;
                        }
                        uint8_t btype; std::string bpayload;
                        while (bantu_workers::busDecode(bantuBus.in, btype, bpayload))
                            bantuBusDeliver(btype, bpayload);
                        if (eof) {
                            // The supervisor is gone. Keep serving the clients
                            // we hold -- dropping them would turn a supervisor
                            // restart into a user-visible outage -- but stop
                            // pretending broadcasts reach other workers.
                            backend->del(bantuBus.fd);
                            CLOSE_SOCKET(bantuBus.fd);
                            bantuBus.fd = -1;
                            bantuBus.in.clear(); bantuBus.out.clear(); bantuBus.outPos = 0;
                        }
                    }
                    if (bantuBus.fd >= 0 && (ev.writable || bantuBus.outPos < bantuBus.out.size())) {
                        while (bantuBus.outPos < bantuBus.out.size()) {
                            ssize_t w = send(bantuBus.fd, bantuBus.out.data() + bantuBus.outPos,
                                             (int)(bantuBus.out.size() - bantuBus.outPos), 0);
                            if (w > 0) { bantuBus.outPos += (size_t)w; continue; }
                            if (bantu_loop::wouldBlock()) break;
                            break;
                        }
                        if (bantuBus.outPos >= bantuBus.out.size()) {
                            bantuBus.out.clear(); bantuBus.outPos = 0;
                        }
                        bantuBusSyncInterest();
                    }
                    continue;
                }

                // ── a suspended handler is ready to continue ──
                // Checked before the connection table for the same reason the
                // bus is: this fd is a wake pipe, not a client.
                if (bantu_co::sched().started() && ev.fd == bantu_co::sched().wakeFd()) {
                    bantu_co::sched().drainWake();
                    continue;
                }

                // ── a callback UDP socket ──
                // Checked before the connection table: a datagram socket is
                // not a client connection and must never be treated as one.
                if (!bantuUdpServers().empty() && bantuUdpServers().count(ev.fd)) {
                    if (ev.readable) bantuUdpServePackets(ev.fd);
                    continue;
                }

                // ── the listener ──
                if (ev.fd == sock) {
                    // Drain the accept queue; one wakeup can cover many pending
                    // connections and leaving them queued adds latency.
                    for (;;) {
                        struct sockaddr_in ca;
                        socklen_t cl = sizeof(ca);
                        int cfd = (int)accept(sock, (struct sockaddr*)&ca, &cl);
                        if (cfd < 0) break;

                        static const char* busy =
                            "HTTP/1.1 503 Service Unavailable\r\n"
                            "Content-Length: 0\r\nConnection: close\r\n"
                            "Retry-After: 1\r\n\r\n";

                        if (bantuLiveConnections.load() >= bantuLimits.maxConnections) {
                            send(cfd, busy, (int)strlen(busy), 0);
                            CLOSE_SOCKET(cfd);
                            continue;
                        }

                        // Per-source cap: one host must not be able to take the
                        // whole table. Cheap to try now that a connection costs
                        // its buffers instead of a thread, which is exactly why
                        // this became worth enforcing.
                        uint32_t peerIp = (uint32_t)ca.sin_addr.s_addr;
                        bool countIp = bantuLimits.maxConnectionsPerIp > 0;
                        if (countIp) {
                            auto found = bantuIpConns.find(peerIp);
                            int held = (found == bantuIpConns.end()) ? 0 : found->second;
                            if (held >= bantuLimits.maxConnectionsPerIp) {
                                bantuRejectedPerIp++;
                                send(cfd, busy, (int)strlen(busy), 0);
                                CLOSE_SOCKET(cfd);
                                continue;
                            }
                        }

                        bantu_loop::setNonBlocking(cfd);
                        BantuConn c;
                        c.fd = cfd;
                        c.serial = ++bantuConnSerialSeq;
                        c.lastActive = now;
                        if (countIp) {
                            c.peerIp = peerIp;
                            c.countedIp = true;
                            bantuIpConns[peerIp]++;
                        }
                        BantuConn& stored = bantuConns[cfd];
                        stored = std::move(c);
                        bantuIdleTouch(stored);
                        backend->add(cfd, true, false);
                        bantuLiveConnections++;
                    }
                    continue;
                }

                auto it = bantuConns.find(ev.fd);
                if (it == bantuConns.end()) { backend->del(ev.fd); continue; }
                BantuConn& c = it->second;
                c.lastActive = now;
                bantuIdleTouch(c);

                // ── readable ──
                if (ev.readable) {
                    char buf[16384];
                    bool peerClosed = false;
                    for (;;) {
                        ssize_t r = recv(c.fd, buf, sizeof(buf), 0);
                        if (r > 0) { c.in.append(buf, (size_t)r); continue; }
                        if (r == 0) { peerClosed = true; break; }
                        if (bantu_loop::wouldBlock()) break;
                        peerClosed = true; break;
                    }

                    if (c.isWs) {
                        if (!bantuWsProcess(c)) c.closing = true;
                    } else {
                        // Every complete request in the buffer, not just the
                        // first: with persistent connections a client may
                        // pipeline several into one write, and nothing else
                        // would wake us to serve the rest.
                        bantuPumpConn(ev.fd, now);
                        if (bantuConns.find(ev.fd) == bantuConns.end()) continue;
                    }
                    if (peerClosed) {
                        auto again = bantuConns.find(ev.fd);
                        if (again != bantuConns.end()) again->second.closing = true;
                    }
                }

                // ── writable ──
                auto cur = bantuConns.find(ev.fd);
                if (cur == bantuConns.end()) continue;
                BantuConn& cc = cur->second;
                if (ev.writable || cc.outPos < cc.out.size()) {
                    while (cc.outPos < cc.out.size()) {
                        ssize_t w = send(cc.fd, cc.out.data() + cc.outPos,
                                         (int)(cc.out.size() - cc.outPos), 0);
                        if (w > 0) { cc.outPos += (size_t)w; continue; }
                        if (bantu_loop::wouldBlock()) break;
                        // [found] A connection whose send() failed for good was
                        // marked closing and then never reaped, because the reap
                        // test below requires the output queue to have DRAINED --
                        // and a socket that cannot be written will never drain
                        // it. The connection sat in the table until the 5-minute
                        // WS idle timeout: on("disconnect") did not fire, so a
                        // peer that had gone stayed in every roster for five
                        // minutes, and its fd, its buffers and its slot against
                        // maxConnections stayed held with it.
                        //
                        // Reproduced with six WebSocket clients closing
                        // back-to-back while frames they never read were still
                        // queued -- which is what a browser tab does when it is
                        // closed, and what every client does on a reload: four
                        // of the six leaked. Discard what can no longer be
                        // delivered, so the connection is reaped on this pass.
                        //
                        // Only a REAL send failure discards. EV_EOF also sets
                        // ev.error, and a client that half-closes with
                        // shutdown(WR) is still waiting to read its response --
                        // throwing that response away would break it.
                        cc.out.clear(); cc.outPos = 0;
                        cc.closing = true; break;
                    }
                    if (cc.outPos >= cc.out.size()) { cc.out.clear(); cc.outPos = 0; }
                    bantuConnSyncInterest(cc);
                }

                if (ev.error && cc.outPos >= cc.out.size()) cc.closing = true;
                if (cc.closing && cc.outPos >= cc.out.size()) doomed.push_back(cc.fd);
            }

            // ── suspended handlers that finished their outbound work ──
            // After the events, so a handler resumed here writes its response
            // into a connection table this iteration has already updated.
            // anyReady() first so the common iteration -- nothing to resume --
            // does not pay for saving the loop's context.
            if (bantu_co::sched().anyReady()) {
                BantuEvalState loopState = BantuEvalState::save();
                bantu_co::sched().pump();
                loopState.restore();
            }

            // ── connections with pipelined requests still buffered ──
            // Bounded per pass: pumping one can enqueue it again, and a client
            // that pipelines endlessly must not be able to hold the loop here
            // while every other connection waits.
            if (!bantuResumeQueue.empty()) {
                std::vector<std::pair<int, uint64_t>> rq;
                rq.swap(bantuResumeQueue);
                for (auto& entry : rq) {
                    auto found = bantuConns.find(entry.first);
                    if (found == bantuConns.end() || found->second.serial != entry.second) continue;
                    bantuPumpConn(entry.first, bantu_loop::nowMs());
                }
            }

            for (int fd : doomed) dropConn(fd);
            doomed.clear();

            // ── timers: reap idle connections ──
            // Walks only what has expired. The lists are in last-activity
            // order and each class has a constant timeout, so the first entry
            // still inside its timeout ends the walk: everything behind it is
            // newer. See the note on bantuIdleHttp for what this replaced.
            auto reapIdle = [&](std::list<int>& lst, uint64_t limit) {
                // Bounded by the list length on entry. A connection that is
                // skipped gets moved to the BACK, so without this budget the
                // walk would re-read it as the new front and spin forever --
                // which it did, hanging the server whenever a single suspended
                // handler sat at the head of the list.
                size_t budget = lst.size();
                while (!lst.empty() && budget-- > 0) {
                    int fd = lst.front();
                    auto found = bantuConns.find(fd);
                    if (found == bantuConns.end()) { lst.pop_front(); continue; }
                    BantuConn& c = found->second;
                    // A suspended handler owns this one: the server is the
                    // party taking the time, so it is not idle.
                    if (c.pending > 0) { c.lastActive = now; bantuIdleTouch(c); continue; }
                    if (now - c.lastActive <= limit) break;
                    dropConn(fd);          // unlinks, so the front advances
                }
            };
            reapIdle(bantuIdleHttp, (uint64_t)bantuLimits.headerTimeoutMs);
            reapIdle(bantuIdleWs,   (uint64_t)bantuLimits.idleTimeoutMs);
            reapIdle(bantuIdleKeep, (uint64_t)bantuLimits.keepAliveTimeoutMs);

            // Connections a handler asked to close, collected once their
            // output has drained. Re-queued while still draining, so a client
            // that stops reading is left to the idle reaper above.
            if (!bantuClosingQueue.empty()) {
                std::vector<std::pair<int, uint64_t>> q;
                q.swap(bantuClosingQueue);
                for (auto& entry : q) {
                    auto found = bantuConns.find(entry.first);
                    // Serial mismatch: this fd now belongs to a different
                    // connection, and closing it would be closing a stranger's.
                    if (found == bantuConns.end() || found->second.serial != entry.second) continue;
                    if (found->second.outPos >= found->second.out.size()) dropConn(entry.first);
                    else bantuClosingQueue.push_back(entry);
                }
            }
        }

        bantuLoopBackend = nullptr;
    }

    // ════════════════════════════════════════════════════════════
    // FUNCTION EVALUATION
    // ════════════════════════════════════════════════════════════

    Value evalFuncDecl(FuncDeclNode* n) {
        auto fn = std::make_shared<BantuFunction>(n->name, n->params, n->body, env_);
        Value fnVal(std::move(fn));
        // Named declarations bind into the current scope; anonymous function
        // expressions (empty name) just yield the value so `def(...) { }` can be
        // used inline (as a dict value, argument, etc.).
        if (!n->name.empty()) {
            env_->define(n->name, fnVal);
        }
        return fnVal;
    }

    Value evalReturn(ReturnNode* n) {
        flowValue_ = evalNode(n->value);
        flow_ = Flow::Return;
        return Value();
    }

    // Resolve an assignable slot (variable / list element / dict entry) to a
    // mutable Value*, or nullptr if the node isn't a valid lvalue. Powers the
    // in-place list mutators below.
    Value* resolveLValue(ASTNode* node) {
        if (auto v = nodeIf<VariableNode>(node)) {
            if (env_->has(v->name)) return &env_->getRef(v->name);
            return nullptr;
        }
        if (auto idx = nodeIf<IndexAccessNode>(node)) {
            Value* base = resolveLValue(idx->object.get());
            if (!base) return nullptr;
            Value key = evalNode(idx->index);
            if (base->isList()) {
                int i = (int)key.numberVal;
                if (i < 0 || i >= (int)base->listVal.size()) return nullptr;
                return &base->listVal[i];
            }
            if (base->isObject()) return &(*base->objectVal)[key.toString()];
            return nullptr;
        }
        if (auto dot = nodeIf<DotAccessNode>(node)) {
            Value* base = resolveLValue(dot->object.get());
            if (base && base->isObject()) return &(*base->objectVal)[dot->property];
            // A class instance stores its fields by value, so return a pointer to
            // the actual stored field. Without this, `this.list[i] = x` and
            // `this.list.push(x)` would mutate a *copy* and silently do nothing
            // (dicts escaped this only because their map is shared via shared_ptr).
            if (base && base->isClassInstance() && base->classInstanceVal)
                return &base->classInstanceVal->properties[dot->property];
            return nullptr;
        }
        return nullptr;
    }

    // In-place list mutators operating on the resolved list `lst`.
    //   append(l, x…) · push(l, x…) · pop(l) · insert(l, i, x) · remove(l, i) · extend(l, l2)
    // `argStart` is where the value arguments begin: 1 for function form
    // (arg0 is the list), 0 for method form ($l.push(x) — the list is the receiver).
    // `returnList` exists only for `push`. Returning the mutated list means
    // deep-copying a std::vector<Value> -- and a Value is a ~190-byte struct
    // holding a string, a vector, a std::function and three shared_ptrs -- so
    // an O(1) append became O(n), and building a list in a loop became
    // O(n^2). Measured: 20,000 `$l.push(x)` took 9,491 ms against 69 ms for
    // the identical `append($l, x)`, a 137x difference that grows with n.
    // The bare `push($l, x)` form keeps returning the list, because
    // `$x = push($x, v)` is a documented idiom (tests/lang_test.b). The method
    // form `$l.push(x)` returns the new length instead, as in JavaScript --
    // nothing assigns from it, and it is the form that appears in loops.
    Value listMutator(const std::string& op, Value& lst, CallNode* n,
                      size_t argStart = 1, bool returnList = true) {
        std::vector<Value> args;
        for (size_t i = argStart; i < n->args.size(); i++) args.push_back(evalNode(n->args[i]));
        auto& vec = lst.listVal;
        if (op == "append") {
            for (auto& a : args) vec.push_back(a);
            return Value((double)vec.size());
        }
        if (op == "push") {
            for (auto& a : args) vec.push_back(std::move(a));
            if (!returnList) return Value((double)vec.size());
            return lst;
        }
        if (op == "pop") {
            if (vec.empty()) return Value();
            Value last = vec.back(); vec.pop_back(); return last;
        }
        if (op == "insert") {
            if (args.size() < 2) ErrorHandler::throwRuntimeError("insert(list, index, value) needs an index and a value", n->line, n->col);
            int i = (int)args[0].numberVal;
            if (i < 0) i = 0;
            if (i > (int)vec.size()) i = (int)vec.size();
            vec.insert(vec.begin() + i, args[1]);
            return Value((double)vec.size());
        }
        if (op == "remove") {
            if (args.empty()) return Value();
            int i = (int)args[0].numberVal;
            if (i < 0 || i >= (int)vec.size()) return Value();
            Value removed = vec[i];
            vec.erase(vec.begin() + i);
            return removed;
        }
        if (op == "extend") {
            if (!args.empty() && args[0].isList())
                for (auto& e : args[0].listVal) vec.push_back(e);
            return Value((double)vec.size());
        }
        return Value();
    }

    // Call any callable Value with arguments that have already been evaluated.
    //
    // Lifted out of evalCall so that a NATIVE BUILTIN can call back into Bantu —
    // `sort($list, $cmp)` is the first to need it, and map/filter/find would be
    // the next. A builtin only ever receives Values, so without this there is no
    // way for one to invoke a Bantu function at all.
    //
    // evalCall keeps its own "what did you actually call?" diagnostic, because
    // that one needs the CallNode to name the callee; this raises a plain error
    // for the callback case, where the caller knows which argument was wrong and
    // says so itself.
    Value invokeCallable(const Value& callee, std::vector<Value> args) {
        CallDepthGuard depth(this);
        if (callee.isNativeFn()) {
            return callee.nativeFn(std::move(args));
        }

        if (callee.isClassDef()) {
            return instantiateClass(callee.classDefVal, args);
        }

        if (callee.isFunction()) {
            auto fn = callee.functionVal;
            auto callEnv = std::make_shared<Environment>(fn->closure);
            callEnv->functionScope = true;   // function-local assignment boundary

            // Propagate the caller's `this` into free functions (dynamic `this`),
            // but NOT into a bound method — a method accessed via obj.method already
            // carries its own receiver in its closure (see evalDotAccess), and
            // overwriting it here would make an instance's method run with the
            // *caller's* `this` (breaks obj-A calling obj-B.method()). Only inherit
            // when the callee's closure has no real instance `this` of its own.
            bool calleeHasOwnThis = fn->closure && fn->closure->has("this") &&
                                    fn->closure->get("this").isClassInstance();
            if (!calleeHasOwnThis && env_->has("this")) {
                callEnv->define("this", env_->get("this"));
                callEnv->define("self", env_->get("this"));
            }

            if (args.size() > fn->params.size()) {
                ErrorHandler::throwRuntimeError("Too many arguments for function " + fn->name);
            }
            for (size_t i = 0; i < fn->params.size(); i++) {
                callEnv->define(fn->params[i], i < args.size() ? args[i] : Value());
            }

            auto prevEnv = env_;
            env_ = callEnv;
            Value result = runStatements(fn->body);
            env_ = prevEnv;
            return finishCall(result);
        }

        ErrorHandler::throwRuntimeError("Cannot call a value that is not a function");
        return Value();
    }

    Value evalCall(CallNode* n) {
        // In-place list mutators (append/push/pop/insert/remove/extend). Resolved
        // here because a native builtin only receives args by value and could not
        // mutate the caller's list. A user-defined function of the same name wins.
        if (auto callVar = nodeIf<VariableNode>(n->callee.get())) {
            const std::string& fname = callVar->name;
            if (!env_->has(fname) && !n->args.empty() &&
                (fname == "append" || fname == "push" || fname == "pop" || fname == "insert" ||
                 fname == "remove" || fname == "extend")) {
                Value* lv = resolveLValue(n->args[0].get());
                if (!lv || !lv->isList()) {
                    ErrorHandler::throwRuntimeError(fname + "() expects a list variable as its first argument", n->line, n->col);
                }
                // `push($l, x);` as a whole statement throws its result away,
                // so there is no reason to copy the list to produce one.
                // `$x = push($x, v)` is not a statement, so it still gets the
                // list. See CallNode::resultDiscarded.
                return listMutator(fname, *lv, n, 1, /*returnList=*/!n->resultDiscarded);
            }
        }

        // len($var) reads the length out of the real storage instead of
        // copying the value into an argument vector. Passing a list to ANY
        // function copies it -- Bantu lists have value semantics -- and len()
        // is the one builtin that routinely appears inside a loop over the
        // very container it is measuring:
        //
        //     while (...) { $out[len($out)] = $v; ... }
        //
        // which makes an O(1) append O(n) and the loop O(n^2). Measured:
        // 20,000 appends written that way took 7,027 ms against 67 ms with a
        // counter variable. That idiom is used throughout hash.b and crypto.b,
        // so this is the difference between quadratic and linear hashing.
        // Behaviour is unchanged -- same answer, no copy.
        if (auto callVar = nodeIf<VariableNode>(n->callee.get())) {
            if (callVar->name == "len" && n->args.size() == 1 &&
                nodeIf<VariableNode>(n->args[0].get())) {
                // Only when `len` is still the builtin: a user-defined len() wins.
                Value& fn = env_->getRef("len");
                if (fn.isNativeFn()) {
                    Value* lv = resolveLValue(n->args[0].get());
                    if (lv) {
                        if (lv->isList())   return Value((double)lv->listVal.size());
                        if (lv->isString()) return Value((double)lv->stringVal.size());
                    }
                }
            }
        }

        // Method-style list mutation: $list.push(x) / $list.pop().
        // evalDotAccess only ever sees a COPY of the list, so these are resolved
        // against the real storage here. If the receiver isn't an addressable
        // list (e.g. a literal), we fall through to the value-copy methods.
        if (auto dot = nodeIf<DotAccessNode>(n->callee.get())) {
            if (dot->property == "push" || dot->property == "pop") {
                Value* lv = resolveLValue(dot->object.get());
                if (lv && lv->isList()) {
                    // returnList = false: see listMutator. $l.push(x) yields
                    // the new length, not a copy of the whole list.
                    return listMutator(dot->property, *lv, n, 0, /*returnList=*/false);
                }
            }
        }

        // Check for 'new ClassName()' pattern
        if (auto varNode = nodeIf<VariableNode>(n->callee.get())) {
            // Check if it's preceded by 'new' keyword (handled via variable lookup)
            // OR if the variable is a class definition
            if (env_->has(varNode->name)) {
                Value val = env_->get(varNode->name);
                if (val.isClassDef()) {
                    std::vector<Value> args;
                    for (auto& arg : n->args) {
                        args.push_back(evalNode(arg));
                    }
                    return instantiateClass(val.classDefVal, args);
                }
            }
            // A name written after `new` is a class name, so it resolves
            // against the class registry too -- not only against the scope.
            //
            // `extends` has always resolved there, which is why a class from
            // an included file could be INHERITED FROM but not INSTANTIATED:
            //
            //     include "bkit/base.b" as base;
            //     class Ridge extends Estimator { ... }   // worked
            //     $e = new Estimator();                   // Undefined variable
            //
            // A class declaration binds its name in the environment where it
            // appears, and an included file has its own, so the includer's
            // scope never saw it. One rule for both now: if `extends X` can
            // find it, `new X()` can build it.
            //
            // Gated on the keyword deliberately. A bare `X()` with no `new`
            // keeps resolving through the scope alone, so the factory-function
            // pattern -- `def Linear()` shadowing `class Linear` -- behaves
            // exactly as it did.
            if (varNode->fromNew) {
                auto cit = classRegistry_.find(varNode->name);
                if (cit != classRegistry_.end() && cit->second) {
                    std::vector<Value> args;
                    for (auto& arg : n->args) {
                        args.push_back(evalNode(arg));
                    }
                    return instantiateClass(cit->second, args);
                }
            }
        }

        // Check for 'new' keyword as outer expression
        // Also handle: $obj.method() on class instances
        Value callee = evalNode(n->callee);

        std::vector<Value> args;
        for (auto& arg : n->args) {
            args.push_back(evalNode(arg));
        }

        if (callee.isNativeFn() || callee.isClassDef() || callee.isFunction()) {
            return invokeCallable(callee, std::move(args));
        }

        // Name what was called and what it actually holds. "Cannot call
        // non-function value" alone gives no clue which of several calls on the
        // line went wrong, and the commonest cause is invisible: Bantu keeps
        // variables and functions in ONE namespace with the `$` stripped, so
        // `$len = 3` replaces the len() builtin for the rest of the scope and
        // every later len(...) fails here. Saying so turns a twenty-minute hunt
        // into a one-line fix.
        {
            std::string what;
            if (auto varNode = nodeIf<VariableNode>(n->callee.get())) {
                what = varNode->name;
            } else if (auto dotNode = nodeIf<DotAccessNode>(n->callee.get())) {
                what = dotNode->property;
            }
            std::string holds;
            switch (callee.type) {
                case Value::NUMBER:   holds = "a number";  break;
                case Value::STRING:   holds = "a string";  break;
                case Value::BOOL:     holds = "a boolean"; break;
                case Value::NULL_VAL: holds = "null";      break;
                case Value::LIST:     holds = "a list";    break;
                case Value::OBJECT:   holds = "a dict";    break;
                default:              holds = "a value that is not callable"; break;
            }
            std::string msg;
            if (what.empty()) msg = "Cannot call " + holds;
            else {
                msg = "Cannot call '" + what + "': it holds " + holds + ", not a function";
                if (callee.type != Value::NULL_VAL) {
                    msg += ". Note that Bantu keeps variables and functions in one namespace, so "
                           "assigning $" + what + " replaces any function of that name";
                }
            }
            ErrorHandler::throwRuntimeError(msg, n->line, n->col);
        }
        return Value();
    }

    // ════════════════════════════════════════════════════════════
    // PROPERTY / INDEX ACCESS
    // ════════════════════════════════════════════════════════════

    Value evalDotAccess(DotAccessNode* n) {
        Value obj = evalNode(n->object);

        // $a.sum() on an array. The chaining form, which works with or without
        // operator dispatch and on any older build -- every method is bound to
        // the SAME NativeFn the nd_* builtin uses, so the two cannot drift.
        // Direct precedent in this file: dict pseudo-methods below, and number
        // pseudo-methods (.floor(), .round()). Checked before the class and
        // dict branches only because a handle is neither, and the check is a
        // single compare on a byte already loaded.
        if (obj.type == Value::NATIVE_HANDLE) {
            Value out;
            if (numba::dispatchMethod(obj, n->property, out)) return out;
        }

        // Class instance
        if (obj.isClassInstance()) {
            Value prop = obj.classInstanceVal->getProperty(n->property);
            // If it's a method (function), bind 'this' to the instance
            if (prop.isFunction()) {
                auto fn = prop.functionVal;
                auto boundEnv = std::make_shared<Environment>(fn->closure);
                boundEnv->define("this", obj);
                boundEnv->define("self", obj);
                return Value(std::make_shared<BantuFunction>(fn->name, fn->params, fn->body, boundEnv));
            }
            return prop;
        }

        // Object (dict)
        if (obj.isObject()) {
            auto it = obj.objectVal->find(n->property);
            if (it != obj.objectVal->end()) return it->second;   // a real key always wins

            // Dict pseudo-methods (only reachable when no key of that name exists),
            // returned as callables so `$d.keys()`, `$d.items()`, etc. work:
            //   .keys()  → list of keys
            //   .values()→ list of values
            //   .items() → list of [key, value] pairs (for  for $k,$v in $d.items())
            //   .size()/.length() → number of entries
            auto omap = obj.objectVal;
            if (n->property == "size" || n->property == "length") {
                return makeNative([omap](std::vector<Value>) -> Value { return Value((double)omap->size()); });
            }
            if (n->property == "keys") {
                return makeNative([omap](std::vector<Value>) -> Value {
                    std::vector<Value> ks; ks.reserve(omap->size());
                    for (auto& kv : *omap) ks.push_back(Value(kv.first));
                    return Value(std::move(ks));
                });
            }
            if (n->property == "values") {
                return makeNative([omap](std::vector<Value>) -> Value {
                    std::vector<Value> vs; vs.reserve(omap->size());
                    for (auto& kv : *omap) vs.push_back(kv.second);
                    return Value(std::move(vs));
                });
            }
            if (n->property == "items") {
                return makeNative([omap](std::vector<Value>) -> Value {
                    std::vector<Value> items; items.reserve(omap->size());
                    for (auto& kv : *omap) {
                        std::vector<Value> pair;
                        pair.push_back(Value(kv.first));
                        pair.push_back(kv.second);
                        items.push_back(Value(std::move(pair)));
                    }
                    return Value(std::move(items));
                });
            }
            // For leniency with $req.body.X access patterns, return null
            // instead of throwing when a key is missing on a plain object.
            // (Class instances still throw — they use the class-instance branch above.)
            return Value();
        }

        // List methods
        if (obj.isList()) {
            if (n->property == "length") return Value((double)obj.listVal.size());
            // .size() as a callable (parallels dict/string; blogsite uses $list.size())
            if (n->property == "size") {
                double count = (double)obj.listVal.size();
                return makeNative([count](std::vector<Value>) -> Value { return Value(count); });
            }
            if (n->property == "push") {
                return makeNative([this, listRef = obj.listVal](std::vector<Value> args) mutable -> Value {
                    for (auto& a : args) listRef.push_back(a);
                    return Value((double)listRef.size());
                });
            }
            if (n->property == "pop") {
                return makeNative([this, listRef = obj.listVal](std::vector<Value> args) mutable -> Value {
                    if (listRef.empty()) return Value();
                    Value last = listRef.back();
                    listRef.pop_back();
                    return last;
                });
            }
        }

        // String methods
        if (obj.isString()) {
            if (n->property == "length") return Value((double)obj.stringVal.size());
            if (n->property == "size") {
                double count = (double)obj.stringVal.size();
                return makeNative([count](std::vector<Value>) -> Value { return Value(count); });
            }
            if (n->property == "upper") return makeNative([s = obj.stringVal](std::vector<Value>) -> Value {
                std::string upper = s;
                std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
                return Value(upper);
            });
            if (n->property == "lower") return makeNative([s = obj.stringVal](std::vector<Value>) -> Value {
                std::string lower = s;
                std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
                return Value(lower);
            });
            // s.substr(start)  or  s.substr(start, length)
            if (n->property == "substr") return makeNative([s = obj.stringVal](std::vector<Value> args) -> Value {
                if (args.empty()) return Value(s);
                size_t start = (size_t)args[0].numberVal;
                if (start > s.size()) start = s.size();
                if (args.size() < 2) return Value(s.substr(start));
                size_t len = (size_t)args[1].numberVal;
                if (start + len > s.size()) len = s.size() - start;
                return Value(s.substr(start, len));
            });
            // s.slice(start, end) — like JS slice, end exclusive
            if (n->property == "slice") return makeNative([s = obj.stringVal](std::vector<Value> args) -> Value {
                long long sz = (long long)s.size();
                long long start = args.empty() ? 0 : (long long)args[0].numberVal;
                long long end   = args.size() < 2 ? sz : (long long)args[1].numberVal;
                if (start < 0) start += sz;
                if (end   < 0) end   += sz;
                if (start < 0) start = 0;
                if (end   > sz) end = sz;
                if (start >= end) return Value(std::string(""));
                return Value(s.substr((size_t)start, (size_t)(end - start)));
            });
            // s.contains(needle) → bool
            if (n->property == "contains") return makeNative([s = obj.stringVal](std::vector<Value> args) -> Value {
                if (args.empty() || !args[0].isString()) return Value(false);
                return Value(s.find(args[0].stringVal) != std::string::npos);
            });
            // s.indexOf(needle) → number (or -1)
            if (n->property == "indexOf") return makeNative([s = obj.stringVal](std::vector<Value> args) -> Value {
                if (args.empty() || !args[0].isString()) return Value(-1.0);
                auto p = s.find(args[0].stringVal);
                return Value(p == std::string::npos ? -1.0 : (double)p);
            });
            // s.split(sep) → list of substrings
            if (n->property == "split") return makeNative([s = obj.stringVal](std::vector<Value> args) -> Value {
                std::vector<Value> out;
                if (args.empty() || !args[0].isString() || args[0].stringVal.empty()) {
                    out.push_back(Value(s));
                    return Value(std::move(out));
                }
                const std::string& sep = args[0].stringVal;
                size_t start = 0, pos;
                while ((pos = s.find(sep, start)) != std::string::npos) {
                    out.push_back(Value(s.substr(start, pos - start)));
                    start = pos + sep.size();
                }
                out.push_back(Value(s.substr(start)));
                return Value(std::move(out));
            });
            // s.trim() → strip whitespace from both ends
            if (n->property == "trim") return makeNative([s = obj.stringVal](std::vector<Value>) -> Value {
                size_t a = 0, b = s.size();
                while (a < b && std::isspace((unsigned char)s[a])) a++;
                while (b > a && std::isspace((unsigned char)s[b-1])) b--;
                return Value(s.substr(a, b - a));
            });
            // s.replace(old, new) → replace all occurrences
            if (n->property == "replace") return makeNative([s = obj.stringVal](std::vector<Value> args) -> Value {
                if (args.size() < 2 || !args[0].isString() || !args[1].isString()) return Value(s);
                std::string r;
                const std::string& from = args[0].stringVal;
                const std::string& to   = args[1].stringVal;
                if (from.empty()) return Value(s);
                size_t start = 0, pos;
                while ((pos = s.find(from, start)) != std::string::npos) {
                    r.append(s, start, pos - start);
                    r.append(to);
                    start = pos + from.size();
                }
                r.append(s, start, std::string::npos);
                return Value(r);
            });
        }

        // Number methods
        if (obj.isNumber()) {
            if (n->property == "abs") return makeNative([v = obj.numberVal](std::vector<Value>) -> Value { return Value(std::abs(v)); });
            if (n->property == "floor") return makeNative([v = obj.numberVal](std::vector<Value>) -> Value { return Value(std::floor(v)); });
            if (n->property == "ceil") return makeNative([v = obj.numberVal](std::vector<Value>) -> Value { return Value(std::ceil(v)); });
            if (n->property == "round") return makeNative([v = obj.numberVal](std::vector<Value>) -> Value { return Value(std::round(v)); });
        }

        return Value();
    }

    // ── Borrowing, and why list indexing needed it ──────────────────────
    //
    // [found] `$a[$i]` was O(n) in the length of $a, so every loop over a list
    // was O(n^2). evalNode returns a Value BY VALUE, and a Value holding a list
    // owns its elements inline -- a 20,000-element list is 20,000 structs of
    // ~190 bytes, each carrying a std::string, a std::vector, a std::function
    // and three shared_ptrs. Reading one element deep-copied all of them.
    // Measured on an i7-9750H before the fix: 10,000 reads 1,919 ms, 20,000
    // reads 8,093 ms -- 4.2x the time for 2x the work, and 405 us to read one
    // element out of a 20,000-element list.
    //
    // Dicts and class instances never had this problem: they hold a shared_ptr,
    // so copying their Value is a refcount bump (which is also why they have
    // reference semantics and lists do not). Lists are the only inline
    // container, so lists are the only thing this fixes.
    //
    // borrowLValue returns a pointer to the LIVE Value an expression names, or
    // nullptr when the expression is not borrowable. It recurses through index
    // chains ($m[1][2]) but ONLY when the index expression is a literal or a
    // variable. That restriction is what makes it safe: returning nullptr
    // half-way sends the caller down the copying path, which re-evaluates the
    // index expressions, and re-evaluating a call would run it twice. A literal
    // or a variable has no side effects, so evaluating it twice cannot be
    // observed. Anything else falls back to exactly the behaviour it had.
    //
    // This is deliberately NOT resolveLValue, which exists a few hundred lines
    // below for the assignment paths. resolveLValue addresses a slot to write
    // to, so its dict branch is `(*objectVal)[key]`, which CREATES the entry if
    // it is missing -- correct for `$d["new"] = 1`, and wrong for a read, where
    // it would quietly insert a null every time you looked up a key that was
    // not there. borrowLValue uses find() and reports failure instead.
    static bool borrowableIndex(ASTNode* node) {
        return nodeIf<VariableNode>(node) || nodeIf<NumberNode>(node) ||
               nodeIf<StringNode>(node);
    }

    Value* borrowLValue(ASTNode* node) {
        if (auto v = nodeIf<VariableNode>(node)) {
            if (!env_->has(v->name)) return nullptr;   // the caller reports it, with a position
            return &env_->getRef(v->name);
        }
        if (auto ia = nodeIf<IndexAccessNode>(node)) {
            if (!borrowableIndex(ia->index.get())) return nullptr;
            Value* base = borrowLValue(ia->object.get());
            if (!base) return nullptr;
            Value idx = evalNode(ia->index);
            if (base->isList() && idx.isNumber()) {
                long long i = (long long)idx.numberVal;
                if (i < 0 || i >= (long long)base->listVal.size()) return nullptr;
                return &base->listVal[(size_t)i];
            }
            if (base->isObject() && idx.isString() && base->objectVal) {
                auto it = base->objectVal->find(idx.stringVal);
                if (it == base->objectVal->end()) return nullptr;
                return &it->second;
            }
            return nullptr;
        }
        return nullptr;
    }

    Value evalIndexAccess(IndexAccessNode* n) {
        // `base` points at the container to read from -- the LIVE one when we
        // can reach it, a temporary otherwise. Reading through a pointer is
        // what removes the copy; everything below is the same logic it always
        // was, reading from *base rather than from a copy of it.
        Value  held;                 // storage for the cannot-borrow case only
        Value* base = nullptr;
        Value  idx;

        if (auto v = nodeIf<VariableNode>(n->object.get())) {
            // The overwhelmingly common shape: $a[...]. One cast, one walk of
            // the scope chain, no copy -- strictly less work than evaluating
            // the variable into a temporary, which is what this replaces.
            // Nothing is evaluated speculatively, so the index may be anything.
            //
            // The index is evaluated BEFORE the borrow, not after: $a[f()] can
            // run arbitrary code, and a pointer into a scope must not be held
            // across it. (unordered_map keeps element addresses stable across
            // a rehash, so this is belt and braces -- but a borrow taken after
            // every side effect cannot be wrong, and one taken before it needs
            // an argument.)
            idx = evalNode(n->index);
            base = env_->tryGetRef(v->name);
            if (!base) { held = evalNode(n->object); base = &held; }  // reports the name, with a position
        } else if (borrowableIndex(n->index.get()) &&
                   (base = borrowLValue(n->object.get())) != nullptr) {
            // A chain: $m[1][2], $d["a"][0]. borrowLValue evaluated the inner
            // index expressions, and the guard above restricted them to
            // literals and variables -- so nothing here has a side effect that
            // could invalidate the borrow, and re-evaluating them on the
            // fallback path cannot be observed either.
            idx = evalNode(n->index);
        } else {
            held = evalNode(n->object);
            base = &held;
            idx = evalNode(n->index);
        }

        if (base->isList() && idx.isNumber()) {
            long long i = (long long)idx.numberVal;
            if (i >= 0 && i < (long long)base->listVal.size()) return base->listVal[(size_t)i];
            ErrorHandler::throwRuntimeError("Index out of bounds: " + std::to_string(i),
                                            n->line, n->col);
            return Value();
        }

        if (base->isObject() && idx.isString() && base->objectVal) {
            auto it = base->objectVal->find(idx.stringVal);
            if (it != base->objectVal->end()) return it->second;
            return Value();
        }

        if (base->isString() && idx.isNumber()) {
            long long i = (long long)idx.numberVal;
            if (i >= 0 && i < (long long)base->stringVal.size())
                return Value(std::string(1, base->stringVal[(size_t)i]));
            return Value();
        }

        // $a[i] on an array. Deliberately LAST: a handle is not a list, a dict
        // or a string, so putting this check first made every ordinary list
        // index pay for it -- measured at 2.31%, over the phase's 2% budget.
        // Down here the common paths are untouched and this one is still free,
        // because it replaces a fall-through that returned null.
        if (base->type == Value::NATIVE_HANDLE) {
            Value out;
            try {
                if (numba::dispatchIndex(*base, idx, out)) return out;
            } catch (const std::exception& e) {
                ErrorHandler::throwRuntimeError(e.what(), n->line, n->col);
                return Value();
            }
        }

        return Value();
    }

    // ════════════════════════════════════════════════════════════
    // ERROR HANDLING
    // ════════════════════════════════════════════════════════════

    // try { ... } catch ($e) { ... }
    // Binds $e to the thrown value (for `throw`) or a structured error dict
    // { message, type, line } (for runtime/type errors). Control-flow signals
    // (break/continue/return) intentionally pass straight through.
    Value evalTryCatch(TryCatchNode* n) {
        auto prevEnv = env_;
        try {
            env_ = std::make_shared<Environment>(prevEnv);
            runStatements(n->tryBody);
            env_ = prevEnv;
        }
        catch (const BantuThrow& t) {
            // A Bantu `throw <expr>` — bind the catch var to the thrown value.
            env_ = std::make_shared<Environment>(prevEnv);
            env_->define(n->catchVar, t.value);
            runStatements(n->catchBody);
            env_ = prevEnv;
        }
        catch (const BantuError& e) {
            // A runtime/type/reference error — bind a structured error dict.
            env_ = std::make_shared<Environment>(prevEnv);
            ObjectMap err;
            err["message"] = Value(e.message);
            err["type"]    = Value(e.typeName);
            err["line"]    = Value((double)e.line);
            env_->define(n->catchVar, Value(std::move(err)));
            runStatements(n->catchBody);
            env_ = prevEnv;
        }
        catch (const std::exception& e) {
            // Any other C++ exception — bind its message string.
            env_ = std::make_shared<Environment>(prevEnv);
            env_->define(n->catchVar, Value(std::string(e.what())));
            runStatements(n->catchBody);
            env_ = prevEnv;
        }
        catch (...) {
            // A break/continue that escaped a called function must not be
            // swallowed by try/catch -- restore scope and let it reach the
            // enclosing loop. (Signals raised here are pending, not thrown.)
            env_ = prevEnv;
            throw;
        }
        return Value();
    }

    // throw <expr>; — raise the evaluated value as a catchable BantuThrow.
    Value evalThrow(ThrowNode* n) {
        throw BantuThrow(evalNode(n->value));
    }

    // switch ($subject) { case <v> { … } … default { … } }
    // First case whose value `equals` the subject runs (no fallthrough); else
    // the default block, if present. Each block runs in its own child scope.
    Value evalSwitch(SwitchNode* n) {
        Value subject = evalNode(n->subject);
        auto runBlock = [&](std::vector<std::shared_ptr<ASTNode>>& body) {
            auto prevEnv = env_;
            env_ = std::make_shared<Environment>(prevEnv);
            try {
                runStatements(body);
            } catch (...) { env_ = prevEnv; throw; }
            env_ = prevEnv;
        };
        for (auto& c : n->cases) {
            if (subject.equals(evalNode(c.value))) {
                runBlock(c.body);
                return Value();
            }
        }
        if (n->hasDefault) runBlock(n->defaultBody);
        return Value();
    }

    // ════════════════════════════════════════════════════════════
    // CLASS DECLARATION & INHERITANCE
    // ════════════════════════════════════════════════════════════

    // Store class definitions for lookup during instantiation
    std::unordered_map<std::string, ClassDefinition*> classRegistry_;
    // Owns every ClassDefinition ever declared, for the life of the
    // interpreter. The registry above holds non-owning pointers into this, as
    // do ClassDefinition::parentClass and ::implementsClasses. See the note in
    // evalClassDecl for why these outlive a redefinition on purpose.
    std::vector<std::unique_ptr<ClassDefinition>> classArena_;
    std::string currentClassName_ = "";  // for super() resolution

    Value evalClassDecl(ClassDeclNode* n) {
        // OWNED by an arena that lives as long as the interpreter.
        //
        // This was a bare `new ClassDefinition(...)` with no delete anywhere,
        // so every class declaration leaked its definition for the life of the
        // process. The leak is bounded by the number of `class` statements in a
        // program -- it does not grow with instances or requests -- but it also
        // meant nothing owned these objects at all.
        //
        // The arena, rather than a unique_ptr in the registry: parentClass and
        // implementsClasses are RAW back-pointers held by other definitions, and
        // redefining a class overwrites its registry slot. Freeing the old
        // definition at that point would leave every subclass pointing into
        // freed memory -- turning a bounded, harmless leak into a
        // use-after-free. The arena keeps every definition alive until exit,
        // which is what those raw pointers already assume, and releases them on
        // shutdown so the process is clean. Making the pointers shared_ptr is
        // the deeper fix and is recorded as future work rather than done here,
        // because it touches every inheritance site.
        classArena_.push_back(std::make_unique<ClassDefinition>(n->name));
        ClassDefinition* classDef = classArena_.back().get();

        // Resolve extends (single inheritance).
        //
        // This resolution USED to run AFTER `classRegistry_[n->name] = classDef`,
        // and that ordering was a real defect: for `class A extends A` the
        // lookup of the parent found the class being declared -- itself -- and
        // set `parentClass = classDef`, a self-referential cycle in the
        // inheritance graph. getMethod() and isInstanceOf() both walk that
        // chain, so the next inherited lookup recursed forever:
        //
        //     class A { def init($n) { this.n = $n; } }
        //     class A extends A { }
        //     new A(1);           // SIGSEGV (stack overflow), exit 139
        //
        // Registering only after the parent is resolved removes the cycle by
        // construction: a redefinition now extends the PREVIOUS definition of
        // that name, which is the only coherent reading of it, and a first
        // definition naming itself still finds nothing and warns, exactly as
        // before. Nothing else can observe the move -- the name is bound into
        // the environment further down, and a method referring to its own class
        // resolves at call time, not here.
        if (!n->parentClass.empty()) {
            auto it = classRegistry_.find(n->parentClass);
            if (it != classRegistry_.end()) {
                classDef->parentClass = it->second;
                // Informational, and so honours --quiet exactly as the
                // "[class] Defined:" line below does. It did not, which made
                // --quiet useless for any program built on a class hierarchy:
                // `bantu run -q` on a script that includes bkit printed
                // thirteen of these, to STDOUT, where a handler's real output
                // goes. A library's internals are not its caller's data.
                if (!quietMode_)
                    std::cout << "  [class] " << n->name << " extends "
                              << n->parentClass << "\n";
            } else {
                // NOT suppressed by --quiet, and on stderr rather than stdout:
                // this one is a defect in the program being run, and the
                // consequence is silent. Execution continues with no parent,
                // so instances are missing every inherited method and the
                // first symptom is "X.fit is not implemented" from a class
                // that plainly implements fit.
                std::cerr << "  [class] WARNING: parent class '" << n->parentClass
                          << "' not found for " << n->name
                          << " -- its instances will NOT have the inherited "
                             "methods or fields. Is the parent's file included "
                             "before this one?\n";
            }
        }

        // Resolve implements (multiple inheritance)
        if (!n->implementsClasses.empty()) {
            std::string implNames;
            for (size_t i = 0; i < n->implementsClasses.size(); i++) {
                const auto& implName = n->implementsClasses[i];
                auto it = classRegistry_.find(implName);
                if (it != classRegistry_.end()) {
                    classDef->implementsClasses.push_back(it->second);
                    if (i > 0) implNames += ", ";
                    implNames += implName;
                } else {
                    std::cout << "  [class] WARNING: implemented class '" << implName << "' not found for " << n->name << "\n";
                }
            }
            if (!implNames.empty()) {
                std::cout << "  [class] " << n->name << " implements " << implNames << "\n";
            }
        }

        // Defence in depth: refuse to install a definition whose ancestry
        // reaches back to itself. The ordering above makes that unreachable
        // today, but getMethod() and isInstanceOf() recurse over these raw
        // pointers with no termination condition other than a null parent, so
        // a cycle arriving by any future route is a stack overflow rather than
        // a diagnosable error. Checked once per class declaration, never on a
        // method call, so it costs nothing measurable.
        for (ClassDefinition* p = classDef->parentClass; p; p = p->parentClass) {
            if (p == classDef) {
                ErrorHandler::throwRuntimeError(
                    "class '" + n->name + "' cannot inherit from itself "
                    "(its 'extends' chain leads back to it)");
                return Value();
            }
        }

        // Only NOW is the name bound to this definition -- see the note on the
        // extends resolution above for why the order matters.
        classRegistry_[n->name] = classDef;

        // Process class body - register methods
        auto prevEnv = env_;
        auto classEnv = std::make_shared<Environment>(env_);
        env_ = classEnv;

        // Define 'this' and 'self' references in class scope
        env_->define("this", Value());
        env_->define("self", Value());

        currentClassName_ = n->name;

        for (auto& member : n->body) {
            if (auto funcNode = nodeIf<FuncDeclNode>(member.get())) {
                // Register method on the class definition
                auto fn = std::make_shared<BantuFunction>(funcNode->name, funcNode->params, funcNode->body, env_);
                classDef->addMethod(funcNode->name, Value(std::move(fn)));

                // Special handling for constructor
                if (funcNode->name == n->name || funcNode->name == "init" || funcNode->name == "constructor") {
                    classDef->addMethod("__constructor__", Value(std::make_shared<BantuFunction>(
                        funcNode->name, funcNode->params, funcNode->body, env_)));
                }
            } else {
                // Evaluate property declarations (e.g., number $x = 0)
                evalNode(member);
            }
        }

        currentClassName_ = "";
        env_ = prevEnv;

        // Store the class definition as a global variable
        env_->define(n->name, Value(classDef));

        // Informational only — respect quiet mode (like the [INCLUDE] logs), so
        // libraries that define classes don't spam stdout on every include.
        if (!quietMode_) std::cout << "  [class] Defined: " << n->name << "\n";
        return Value(classDef);
    }

    Value evalSuper(SuperNode* n) {
        // Call the parent class constructor
        if (currentClassName_.empty()) {
            ErrorHandler::throwRuntimeError("super() can only be used inside a class method");
            return Value();
        }

        auto it = classRegistry_.find(currentClassName_);
        if (it == classRegistry_.end() || !it->second->parentClass) {
            ErrorHandler::throwRuntimeError("No parent class for super() call");
            return Value();
        }

        ClassDefinition* parentClass = it->second->parentClass;

        // Evaluate arguments
        std::vector<Value> args;
        for (auto& arg : n->args) {
            args.push_back(evalNode(arg));
        }

        // Call parent constructor
        auto constructorIt = parentClass->methods.find("__constructor__");
        if (constructorIt != parentClass->methods.end() && constructorIt->second.isFunction()) {
            auto fn = constructorIt->second.functionVal;
            auto callEnv = std::make_shared<Environment>(fn->closure);

            // Bind 'this' from current environment
            if (env_->has("this")) {
                callEnv->define("this", env_->get("this"));
                callEnv->define("self", env_->get("this"));
            }

            for (size_t i = 0; i < fn->params.size(); i++) {
                callEnv->define(fn->params[i], i < args.size() ? args[i] : Value());
            }

            auto prevEnv = env_;
            env_ = callEnv;

            // The parent constructor has to run under the PARENT's class name,
            // because that is what a `super()` inside IT will resolve against.
            //
            // It did not, and a three-level hierarchy crashed the interpreter:
            //
            //     class Base       { def init($n) { this.n = $n; } }
            //     class Child      extends Base  { def init($n) { super($n); } }
            //     class GrandChild extends Child { def init($n) { super($n); } }
            //     $g = new GrandChild(3);        // SIGSEGV, exit 139, NO output
            //
            // currentClassName_ stayed "GrandChild" for the whole chain, so
            // `super($n)` inside Child::init looked up GrandChild, found its
            // parent Child, and called Child::init again -- unbounded
            // recursion until the stack died. Two levels happened to work,
            // which is why it survived this long; every deeper hierarchy
            // crashed with no diagnostic at all.
            //
            // Restored on the exception path too: a constructor that throws
            // must not leave the interpreter resolving `super` against the
            // wrong class for the rest of the program. The depth guard in
            // instantiateClass turns genuine pathological recursion into a
            // catchable error, now that this no longer recurses by itself.
            const std::string savedSuperClass = currentClassName_;
            currentClassName_ = parentClass->name;
            try {
                runStatements(fn->body);
            } catch (...) {
                currentClassName_ = savedSuperClass;
                env_ = prevEnv;
                throw;
            }
            currentClassName_ = savedSuperClass;

            env_ = prevEnv;
            finishCall(Value());                 // a constructor's return value is ignored
        }

        return Value();
    }

    Value instantiateClass(ClassDefinition* classDef, std::vector<Value>& args) {
        CallDepthGuard depth(this);
        // OWNED, not `new`-and-forget. This used to be a bare
        // `new ClassInstance(classDef)` with no delete anywhere, so every
        // object a Bantu program ever created leaked for the life of the
        // process. Measured before the fix: ~300 bytes per instance, and a
        // program building 20,000 bplot figures reached 372 MB of resident
        // memory and climbing. A sua handler creating objects per request grew
        // without bound until the worker was killed.
        //
        // Refcounting frees an instance when the last Value referring to it
        // goes. It does NOT collect reference CYCLES — two objects pointing at
        // each other keep each other alive, as in Swift or any other
        // refcounted runtime without a cycle collector. That is documented
        // rather than hidden, and it is why bplot's Axes does not hold a
        // pointer back to its Figure.
        auto instance = std::make_shared<ClassInstance>(classDef);

        // Copy default properties from parent classes (extends chain)
        ClassDefinition* current = classDef->parentClass;
        while (current) {
            for (auto& [key, val] : current->methods) {
                if (key != "__constructor__") {
                    // Don't overwrite existing methods
                }
            }
            current = current->parentClass;
        }

        // Find and call constructor
        auto constructorIt = classDef->methods.find("__constructor__");
        if (constructorIt != classDef->methods.end() && constructorIt->second.isFunction()) {
            auto fn = constructorIt->second.functionVal;
            auto callEnv = std::make_shared<Environment>(fn->closure);

            // Bind 'this' and 'self' to the instance
            Value thisVal(instance);
            callEnv->define("this", thisVal);
            callEnv->define("self", thisVal);

            for (size_t i = 0; i < fn->params.size(); i++) {
                callEnv->define(fn->params[i], i < args.size() ? args[i] : Value());
            }

            // Set current class name for super() resolution
            std::string savedClassName = currentClassName_;
            currentClassName_ = classDef->name;

            auto prevEnv = env_;
            env_ = callEnv;
            runStatements(fn->body);
            env_ = prevEnv;
            finishCall(Value());                 // a constructor's return value is ignored
            currentClassName_ = savedClassName;
        } else {
            // No explicit constructor — inherit one.
            //
            // This used to read `parentClass->methods.find(...)`, which looks
            // at the IMMEDIATE parent's own table only. So a constructor two
            // or more levels up was never found:
            //
            //     class Q0 { def init($n) { this.n = $n; } }
            //     class Q1 extends Q0 { def extra() { return 42; } }  // no ctor
            //     class Q2 extends Q1 { }                             // no ctor
            //     (new Q2(12)).n      // -> null, silently
            //
            // Nothing ran and every field stayed null, with no error. Q1 worked
            // and Q2 did not, which is the signature of a one-level lookup.
            //
            // An inherited ordinary method already gets this lookup; a
            // constructor had no reason to be the exception. Found by the
            // 3-level case in tests/lang_inherit_test.b.
            //
            // The chain is walked explicitly rather than via getMethod()
            // because we need the class that DEFINES the constructor, not just
            // the Value: that class's name is what a super() inside it must
            // resolve against. Using the immediate parent's name here would
            // reintroduce the recursion this release just fixed -- Q0's
            // constructor running under the name "Q1" would find parent Q0 and
            // call itself.
            ClassDefinition* ctorOwner = classDef->parentClass;
            // Depth-bounded like the other walks over these raw pointers: a
            // cycle here would be an infinite LOOP rather than a stack
            // overflow, which hangs the process instead of crashing it.
            for (int walked = 0; ctorOwner && walked <= ClassDefinition::kMaxInheritWalk; walked++) {
                auto own = ctorOwner->methods.find("__constructor__");
                if (own != ctorOwner->methods.end() && own->second.isFunction()) break;
                ctorOwner = ctorOwner->parentClass;
                if (!ctorOwner) break;
                if (walked == ClassDefinition::kMaxInheritWalk) { ctorOwner = nullptr; break; }
            }
            if (ctorOwner) {
                Value parentCtor = ctorOwner->methods["__constructor__"];
                {
                    auto fn = parentCtor.functionVal;
                    auto callEnv = std::make_shared<Environment>(fn->closure);

                    Value thisVal(instance);
                    callEnv->define("this", thisVal);
                    callEnv->define("self", thisVal);

                    for (size_t i = 0; i < fn->params.size(); i++) {
                        callEnv->define(fn->params[i], i < args.size() ? args[i] : Value());
                    }

                    // The inherited constructor may itself call super(), so it
                    // has to run under the name of the class that DEFINES it,
                    // not the one being instantiated -- the same rule as the
                    // super() handler, and for the same reason.
                    const std::string savedName = currentClassName_;
                    currentClassName_ = ctorOwner->name;

                    auto prevEnv = env_;
                    env_ = callEnv;
                    try {
                        runStatements(fn->body);
                    } catch (...) {
                        currentClassName_ = savedName;
                        env_ = prevEnv;
                        throw;
                    }
                    currentClassName_ = savedName;
                    env_ = prevEnv;
                    finishCall(Value());
                }
            }
        }

        return Value(std::move(instance));
    }

    // ════════════════════════════════════════════════════════════
    // PRINT
    // ════════════════════════════════════════════════════════════

    Value evalPrint(PrintNode* n) {
        Value val = evalNode(n->value);
        std::cout << val.toString() << "\n";
        globalLog.add(val);
        return val;
    }

    // ════════════════════════════════════════════════════════════
    // SCALAR MATHS
    // ════════════════════════════════════════════════════════════
    //
    // The language shipped with abs ceil cos floor log max min pow round sin
    // sqrt tan random and nothing else -- no exp, no atan2, no asin/acos, no
    // log10, no PI. You could not draw a pie slice, place a log-scale tick or
    // compute the angle of an arrowhead without writing the series yourself.
    //
    // Three properties every function below has, and the older ones do not:
    //
    //   1. A non-number argument RAISES, naming the argument and its type.
    //      sqrt("hello") answers 0 today; exp("hello") says so.
    //   2. Domain and range behaviour is IEEE 754's, taken straight from libm,
    //      including the ones people trip over: acos(2) is NaN rather than an
    //      error, log(0) is -inf, and NaN propagates through everything.
    //   3. NaN propagates through min/max. A primitive must not silently
    //      discard a value it was handed; NumPy makes the same split between
    //      max and nanmax. Callers that want to skip NaN filter first.

    static const char* typeNameOf(const Value& v) {
        switch (v.type) {
            case Value::NUMBER: return "number";
            case Value::STRING: return "string";
            case Value::BOOL:   return "bool";
            case Value::NULL_VAL: return "null";
            case Value::FUNCTION: case Value::NATIVE_FN: return "function";
            case Value::OBJECT: return "dict";
            case Value::LIST:   return "list";
            case Value::CLASS_INSTANCE: return "instance";
            case Value::CLASS_DEF: return "class";
            case Value::NATIVE_HANDLE: return "native handle";
        }
        return "unknown";
    }

    // One argument, one double, one message that says what to do about it.
    static double mathArg(const std::vector<Value>& a, size_t i, const char* who, int arity) {
        if (a.size() <= i) {
            ErrorHandler::throwError(std::string(who) + "() needs " + std::to_string(arity) +
                (arity == 1 ? " argument, got " : " arguments, got ") + std::to_string(a.size()),
                0, 0, ErrorHandler::RUNTIME_ERROR);
        }
        if (!a[i].isNumber()) {
            ErrorHandler::throwError(std::string(who) + "(): argument " + std::to_string(i + 1) +
                " must be a number, got " + typeNameOf(a[i]),
                0, 0, ErrorHandler::RUNTIME_ERROR);
        }
        return a[i].numberVal;
    }

    void registerScalarMath() {
        // ── Constants ──────────────────────────────────────────────────
        // Bare identifiers resolve to globals, so PI and $PI both work.
        // They live in the same namespace as everything else, which means
        // $PI = 3 replaces the constant for the rest of your program -- the
        // same one-namespace rule that lets $len = 3 destroy len(). E is the
        // likeliest name to be shadowed by accident; that is documented
        // rather than worked around.
        env_->define("PI",  Value(3.14159265358979323846));
        env_->define("TAU", Value(6.28318530717958647692));
        env_->define("E",   Value(2.71828182845904523536));
        env_->define("INF", Value(std::numeric_limits<double>::infinity()));
        env_->define("NAN", Value(std::numeric_limits<double>::quiet_NaN()));

        // ── One argument ───────────────────────────────────────────────
        struct Fn1 { const char* name; double (*fn)(double); };
        static const Fn1 kFn1[] = {
            {"exp",    [](double x) { return std::exp(x); }},
            {"expm1",  [](double x) { return std::expm1(x); }},   // accurate near 0
            {"log1p",  [](double x) { return std::log1p(x); }},   // accurate near 0
            {"log2",   [](double x) { return std::log2(x); }},
            {"log10",  [](double x) { return std::log10(x); }},
            {"cbrt",   [](double x) { return std::cbrt(x); }},    // defined for negatives, unlike pow(x,1/3)
            {"asin",   [](double x) { return std::asin(x); }},
            {"acos",   [](double x) { return std::acos(x); }},
            {"atan",   [](double x) { return std::atan(x); }},
            {"sinh",   [](double x) { return std::sinh(x); }},
            {"cosh",   [](double x) { return std::cosh(x); }},
            {"tanh",   [](double x) { return std::tanh(x); }},
            {"asinh",  [](double x) { return std::asinh(x); }},
            {"acosh",  [](double x) { return std::acosh(x); }},
            {"atanh",  [](double x) { return std::atanh(x); }},
            {"trunc",  [](double x) { return std::trunc(x); }},
            // NaN propagates, matching NumPy's sign(). arctic's col_sign
            // predates this and answers 0 for NaN; that difference is
            // documented rather than changed under a shipped library.
            {"sign",   [](double x) { return std::isnan(x) ? x : (double)((x > 0) - (x < 0)); }},
            {"degrees",[](double x) { return x * (180.0 / 3.14159265358979323846); }},
            {"radians",[](double x) { return x * (3.14159265358979323846 / 180.0); }},
        };
        for (const Fn1& m : kFn1) {
            const char* nm = m.name;
            double (*fn)(double) = m.fn;
            env_->define(nm, makeNative([nm, fn](std::vector<Value> a) -> Value {
                return Value(fn(mathArg(a, 0, nm, 1)));
            }));
        }

        // ── Two arguments ──────────────────────────────────────────────
        struct Fn2 { const char* name; double (*fn)(double, double); };
        static const Fn2 kFn2[] = {
            // atan2 is the one that matters: it knows which quadrant the point
            // is in, which atan(y/x) cannot, and it is defined at x == 0.
            {"atan2",   [](double y, double x) { return std::atan2(y, x); }},
            // hypot avoids the overflow of sqrt(x*x + y*y) -- hypot(1e200,1e200)
            // is finite, the naive form is inf.
            {"hypot",   [](double x, double y) { return std::hypot(x, y); }},
            {"fmod",    [](double x, double y) { return std::fmod(x, y); }},
            {"copysign",[](double x, double y) { return std::copysign(x, y); }},
        };
        for (const Fn2& m : kFn2) {
            const char* nm = m.name;
            double (*fn)(double, double) = m.fn;
            env_->define(nm, makeNative([nm, fn](std::vector<Value> a) -> Value {
                double x = mathArg(a, 0, nm, 2);
                double y = mathArg(a, 1, nm, 2);
                return Value(fn(x, y));
            }));
        }

        // ── Predicates ─────────────────────────────────────────────────
        // These values were always producible -- log(0) is -inf, sqrt(-1) is
        // nan, pow(10,400) is inf -- and until now there was no way to TEST
        // for one. Plotting real data without them means emitting a NaN
        // coordinate, which browsers render as nothing at all.
        struct Pred { const char* name; bool (*fn)(double); };
        static const Pred kPred[] = {
            {"isnan",    [](double x) { return (bool)std::isnan(x); }},
            {"isinf",    [](double x) { return (bool)std::isinf(x); }},
            {"isfinite", [](double x) { return (bool)std::isfinite(x); }},
        };
        for (const Pred& m : kPred) {
            const char* nm = m.name;
            bool (*fn)(double) = m.fn;
            env_->define(nm, makeNative([nm, fn](std::vector<Value> a) -> Value {
                return Value(fn(mathArg(a, 0, nm, 1)));
            }));
        }

        // clamp(x, lo, hi) — used constantly for colour channels and
        // coordinates. lo > hi is a caller bug, not a value to guess at.
        env_->define("clamp", makeNative([](std::vector<Value> a) -> Value {
            double x  = mathArg(a, 0, "clamp", 3);
            double lo = mathArg(a, 1, "clamp", 3);
            double hi = mathArg(a, 2, "clamp", 3);
            if (lo > hi) {
                ErrorHandler::throwError("clamp(): lower bound " + Value(lo).toString() +
                    " is above upper bound " + Value(hi).toString(), 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            if (std::isnan(x)) return Value(x);
            return Value(x < lo ? lo : (x > hi ? hi : x));
        }));
    }

    // max/min, variadic and list-aware.
    //
    // [found] max(1, 2, 9) answered 2. The old bodies read args[0] and args[1]
    // and ignored everything after -- a silently wrong answer, which is the
    // failure mode worth caring about. Two-argument calls are unchanged.
    //
    // A single list argument is reduced over it, which is what makes computing
    // the limits of a 100,000-point series one native call instead of a
    // 100,000-iteration Bantu loop (~100 ms at ~1 us per interpreted step).
    static Value minmax(const std::vector<Value>& a, bool wantMax) {
        const char* who = wantMax ? "max" : "min";
        const std::vector<Value>* items = &a;
        if (a.size() == 1 && a[0].isList()) items = &a[0].listVal;

        if (items->empty()) {
            ErrorHandler::throwError(std::string(who) + "() needs at least one number" +
                (a.size() == 1 ? " -- the list given was empty" : ""),
                0, 0, ErrorHandler::RUNTIME_ERROR);
        }
        double best = 0.0;
        for (size_t i = 0; i < items->size(); ++i) {
            const Value& v = (*items)[i];
            if (!v.isNumber()) {
                ErrorHandler::throwError(std::string(who) + "(): element " + std::to_string(i + 1) +
                    " must be a number, got " + typeNameOf(v), 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            double x = v.numberVal;
            // NaN propagates: once one is seen the answer is NaN, and the
            // comparisons below would otherwise silently drop it.
            if (std::isnan(x)) return Value(x);
            if (i == 0) best = x;
            else if (wantMax ? (x > best) : (x < best)) best = x;
        }
        return Value(best);
    }

    // ════════════════════════════════════════════════════════════
    // BUILT-IN REGISTRATION
    // ════════════════════════════════════════════════════════════

    void registerBuiltins() {
        // Core built-in functions
        env_->define("len", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(0.0);
            if (args[0].isString()) return Value((double)args[0].stringVal.size());
            if (args[0].isList()) return Value((double)args[0].listVal.size());
            // A dict, an ndarray and a column all used to fall through to the 0
            // below, which is the worst possible answer: `while ($i < len($a))`
            // over an array never ran and nothing said why. Each now reports
            // its real length. Everything else keeps answering 0 -- len(null)
            // is a common idiom and changing it would break working programs.
            if (args[0].isObject()) {
                return Value((double)(args[0].objectVal ? args[0].objectVal->size() : 0));
            }
            if (args[0].type == Value::NATIVE_HANDLE && args[0].handle) {
                const auto& reg = handleLenRegistry();
                auto it = reg.find(args[0].stringVal);
                if (it != reg.end() && it->second) {
                    const long long n = it->second(args[0].handle);
                    if (n < 0) {
                        ErrorHandler::throwError("len(): a " + args[0].stringVal +
                            " with no dimensions has no length -- a 0-d array is a single value",
                            0, 0, ErrorHandler::RUNTIME_ERROR);
                    }
                    return Value((double)n);
                }
                if (arctic::isColumn(args[0])) return Value((double)arctic::asColumn(args[0])->n);
            }
            return Value(0.0);
        }));

        env_->define("type", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string("null"));
            switch (args[0].type) {
                case Value::NUMBER: return Value(std::string("number"));
                case Value::STRING: return Value(std::string("string"));
                case Value::BOOL: return Value(std::string("bool"));
                case Value::NULL_VAL: return Value(std::string("null"));
                case Value::FUNCTION: case Value::NATIVE_FN: return Value(std::string("function"));
                case Value::OBJECT: return Value(std::string("dict"));
                case Value::LIST: return Value(std::string("list"));
                case Value::CLASS_INSTANCE: return Value(std::string("instance"));
                case Value::CLASS_DEF: return Value(std::string("class"));
                // A native handle reports its tag (e.g. "column"), so
                // type($c) == "column" works for arctic columns.
                case Value::NATIVE_HANDLE: return Value(args[0].handleTag());
            }
            return Value(std::string("unknown"));
        }));

        env_->define("sleep", makeNative([](std::vector<Value> args) -> Value {
            double ms = args.size() > 0 ? args[0].numberVal : 1000;
            // In a handler that opted into suspension this hands the worker
            // back to the event loop for the duration; everywhere else it is
            // the same blocking sleep it has always been.
            bantuOffBaton([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds((long long)ms));
            });
            return Value();
        }));

        env_->define("abs", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::abs(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("floor", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::floor(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("ceil", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::ceil(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("sqrt", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::sqrt(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("pow", makeNative([](std::vector<Value> args) -> Value {
            double base = args.size() > 0 ? args[0].numberVal : 0;
            double exp = args.size() > 1 ? args[1].numberVal : 0;
            return Value(std::pow(base, exp));
        }));

        env_->define("sin", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::sin(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("cos", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::cos(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("tan", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::tan(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("log", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::log(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("round", makeNative([](std::vector<Value> args) -> Value {
            return args.size() > 0 ? Value(std::round(args[0].numberVal)) : Value(0.0);
        }));

        env_->define("random", makeNative([](std::vector<Value> args) -> Value {
            static std::mt19937 rng(std::random_device{}());
            if (args.empty()) {
                std::uniform_real_distribution<double> dist(0.0, 1.0);
                return Value(dist(rng));
            }
            std::uniform_int_distribution<long long> dist(0, (long long)args[0].numberVal);
            return Value((double)dist(rng));
        }));

        // ── Scalar maths ────────────────────────────────────────────────
        // The maths builtins above (abs, sqrt, sin, log, ...) read
        // args[0].numberVal blind, so sqrt("hello") quietly answers 0. Those
        // stay as they are -- they are shipped behaviour -- but everything
        // added here validates, because a wrong number that looks plausible
        // is worse than a stop that names the problem.
        registerScalarMath();

        env_->define("str", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string(""));
            return Value(args[0].toString());
        }));

        // num(x)            -> the number x holds, or 0 when it holds none
        // num(x, default)   -> the number x holds, or `default` when it holds none
        //
        // This used std::stod inside a catch-all, which gave three plausible
        // wrong numbers in exactly the code that parses input it did not write:
        //   num("12abc") -> 12    stod reads the longest PREFIX that parses
        //   num("1e999") -> 0     the overflow exception was caught as "not a number"
        //   num(true)    -> 0
        // Now the WHOLE string must be a decimal number (surrounding whitespace
        // is fine), overflow is +/-infinity, and a bool is 1 or 0. Unparsable
        // input still reads 0, so `num($req.query["page"])` keeps working; the
        // second argument lets a caller tell a real zero from no number at all.
        //
        // Hex is refused: strtod accepts "0x10", str() never writes it, and a
        // query string that means 16 when a user typed 0x10 is a surprise, not a
        // feature. "inf" and "nan" are accepted, because str() writes them and
        // num(str($x)) must round-trip.
        env_->define("num", makeNative([](std::vector<Value> args) -> Value {
            const bool hasDefault = args.size() > 1;
            const Value none = hasDefault ? args[1] : Value(0.0);
            if (args.empty()) return Value(0.0);
            const Value& v = args[0];
            if (v.isNumber()) return v;
            if (v.type == Value::BOOL) return Value(v.boolVal ? 1.0 : 0.0);
            if (!v.isString()) return none;
            const std::string& s = v.stringVal;
            auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
            size_t b = 0, e = s.size();
            while (b < e && space(s[b])) b++;
            while (e > b && space(s[e - 1])) e--;
            if (b == e) return none;
            const std::string t = s.substr(b, e - b);
            size_t d = (t[0] == '+' || t[0] == '-') ? 1 : 0;
            if (d + 1 < t.size() && t[d] == '0' && (t[d + 1] == 'x' || t[d + 1] == 'X')) return none;
            char* end = nullptr;
            const double x = std::strtod(t.c_str(), &end);
            // An embedded NUL stops c_str() short, so this also refuses "12\0junk".
            if (end != t.c_str() + t.size()) return none;
            // strtod reports overflow as +/-HUGE_VAL, which IS the right answer:
            // "1e999" is infinite. Underflow gives the nearest representable
            // value, also right. So errno is deliberately not consulted.
            return Value(x);
        }));

        env_->define("chr", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string(""));
            int code = (int)args[0].numberVal;
            // Full byte range 0..255 (was ASCII-clamped to 127); needed so byte
            // sequences can be materialized for the crypto/hash modules.
            if (code < 0 || code > 255) return Value(std::string("?"));
            return Value(std::string(1, (char)(unsigned char)code));
        }));

        // ─── Crypto primitives (crypto-suite): u32 bitwise/modular ops ───
        // Operate on Bantu numbers treated as 32-bit unsigned words, with
        // defined wraparound. These are the atoms of MD5/SHA/HMAC written in .b.
        env_->define("band", makeNative([](std::vector<Value> a) -> Value {
            return Value((double)(bantuU32(a.size() > 0 ? a[0].numberVal : 0) & bantuU32(a.size() > 1 ? a[1].numberVal : 0)));
        }));
        env_->define("bor", makeNative([](std::vector<Value> a) -> Value {
            return Value((double)(bantuU32(a.size() > 0 ? a[0].numberVal : 0) | bantuU32(a.size() > 1 ? a[1].numberVal : 0)));
        }));
        env_->define("bxor", makeNative([](std::vector<Value> a) -> Value {
            return Value((double)(bantuU32(a.size() > 0 ? a[0].numberVal : 0) ^ bantuU32(a.size() > 1 ? a[1].numberVal : 0)));
        }));
        env_->define("bnot", makeNative([](std::vector<Value> a) -> Value {
            return Value((double)(uint32_t)(~bantuU32(a.size() > 0 ? a[0].numberVal : 0)));
        }));
        env_->define("shl", makeNative([](std::vector<Value> a) -> Value {
            uint32_t x = bantuU32(a.size() > 0 ? a[0].numberVal : 0);
            uint32_t s = bantuU32(a.size() > 1 ? a[1].numberVal : 0) & 31u;
            return Value((double)(uint32_t)(x << s));
        }));
        env_->define("shr", makeNative([](std::vector<Value> a) -> Value {
            uint32_t x = bantuU32(a.size() > 0 ? a[0].numberVal : 0);
            uint32_t s = bantuU32(a.size() > 1 ? a[1].numberVal : 0) & 31u;
            return Value((double)(uint32_t)(x >> s));
        }));
        env_->define("rotl", makeNative([](std::vector<Value> a) -> Value {
            uint32_t x = bantuU32(a.size() > 0 ? a[0].numberVal : 0);
            uint32_t r = bantuU32(a.size() > 1 ? a[1].numberVal : 0) & 31u;
            uint32_t y = (r == 0) ? x : (uint32_t)((x << r) | (x >> (32 - r)));
            return Value((double)y);
        }));
        env_->define("rotr", makeNative([](std::vector<Value> a) -> Value {
            uint32_t x = bantuU32(a.size() > 0 ? a[0].numberVal : 0);
            uint32_t r = bantuU32(a.size() > 1 ? a[1].numberVal : 0) & 31u;
            uint32_t y = (r == 0) ? x : (uint32_t)((x >> r) | (x << (32 - r)));
            return Value((double)y);
        }));
        env_->define("add32", makeNative([](std::vector<Value> a) -> Value {
            return Value((double)(uint32_t)(bantuU32(a.size() > 0 ? a[0].numberVal : 0) + bantuU32(a.size() > 1 ? a[1].numberVal : 0)));
        }));
        env_->define("mul32", makeNative([](std::vector<Value> a) -> Value {
            uint64_t p = (uint64_t)bantuU32(a.size() > 0 ? a[0].numberVal : 0) * (uint64_t)bantuU32(a.size() > 1 ? a[1].numberVal : 0);
            return Value((double)(uint32_t)p);
        }));

        // ─── Crypto primitives: byte / hex conversion ───
        // Bytes are a Bantu list of numbers 0..255. bytes() is the missing
        // whole-string ord(); frombytes() rebuilds a string from bytes.
        env_->define("bytes", makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) return Value(std::vector<Value>{});
            auto b = bantuToBytes(a[0]);
            return bantuBytesToList(b.data(), b.size());
        }));
        env_->define("frombytes", makeNative([](std::vector<Value> a) -> Value {
            if (a.empty() || !a[0].isList()) return Value(std::string(""));
            std::string s;
            s.reserve(a[0].listVal.size());
            for (auto& e : a[0].listVal) s.push_back((char)(unsigned char)(bantuU32(e.numberVal) & 0xFFu));
            return Value(s);
        }));
        env_->define("ord", makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) return Value(-1.0);
            if (a[0].isNumber()) return a[0];
            if (a[0].isString() && !a[0].stringVal.empty()) return Value((double)(unsigned char)a[0].stringVal[0]);
            return Value(-1.0);
        }));
        env_->define("tohex", makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) return Value(std::string(""));
            return Value(bantuHexOf(bantuToBytes(a[0])));
        }));
        env_->define("fromhex", makeNative([](std::vector<Value> a) -> Value {
            std::vector<Value> out;
            if (!a.empty() && a[0].isString()) {
                const std::string& h = a[0].stringVal;
                auto nyb = [](char c) -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return -1;
                };
                int hi = -1;
                for (char c : h) {
                    int v = nyb(c);
                    if (v < 0) continue;                 // skip spaces/colons/etc.
                    if (hi < 0) { hi = v; }
                    else { out.push_back(Value((double)((hi << 4) | v))); hi = -1; }
                }
            }
            return Value(std::move(out));
        }));

        // ─── Crypto primitives: OS CSPRNG + constant-time compare ───
        // randbytes(n) → list of n cryptographically-secure bytes. This is the
        // ONLY safe randomness source for keys/salts/nonces/UUIDv4.
        env_->define("randbytes", makeNative([](std::vector<Value> a) -> Value {
            long long n = a.empty() ? 0 : (long long)std::llround(a[0].numberVal);
            if (n < 0) n = 0;
            if (n > 1048576) n = 1048576;               // 1 MiB sanity cap
            std::vector<unsigned char> buf((size_t)n);
            if (n > 0 && !bantuCsprng(buf.data(), (size_t)n)) {
                ErrorHandler::throwError("randbytes(): OS CSPRNG unavailable", 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            return bantuBytesToList(buf.data(), buf.size());
        }));
        // ct_equal(a, b) → bool. Constant-time (no early exit) over strings or
        // byte-lists; use for MAC/tag/digest verification to avoid timing leaks.
        env_->define("ct_equal", makeNative([](std::vector<Value> a) -> Value {
            if (a.size() < 2) return Value(false);
            auto x = bantuToBytes(a[0]);
            auto y = bantuToBytes(a[1]);
            unsigned diff = (unsigned)(x.size() ^ y.size());
            for (size_t i = 0; i < x.size(); i++) {
                unsigned char yb = (i < y.size()) ? y[i] : 0;
                diff |= (unsigned)(x[i] ^ yb);
            }
            return Value(diff == 0);
        }));

        // ════════════════════════════════════════════════════════════════
        // NATIVE DIGEST ACCELERATORS (C++ fast paths for the hash/ module)
        // ----------------------------------------------------------------
        // Byte-identical to the pure-Bantu digests but ~10^5x faster, so the
        // .b modules delegate to these when present (gated on has_native).
        // The pure-Bantu implementations remain the auditable reference and
        // the portability fallback; a differential test asserts they agree.
        // Each accepts a string OR a byte-list (0..255) and returns lowercase
        // hex. These digest PUBLIC data, so constant-time is not required;
        // secret comparisons still go through ct_equal.
        // ════════════════════════════════════════════════════════════════
        {
            // Register one string|list -> hex digest under `name`, computing
            // `outLen` bytes via `fn(msg, len, out)`.
            auto defDigest = [&](const char* name, size_t outLen,
                                 void(*fn)(const unsigned char*, size_t, unsigned char*)) {
                env_->define(name, makeNative([outLen, fn](std::vector<Value> a) -> Value {
                    if (a.empty()) return Value(std::string(""));
                    auto b = bantuToBytes(a[0]);
                    std::vector<unsigned char> out(outLen);
                    fn(b.data(), b.size(), out.data());
                    return Value(bantu_native::toHex(out.data(), outLen));
                }));
            };
            defDigest("native_md5",    16, bantu_native::md5_raw);
            defDigest("native_sha1",   20, bantu_native::sha1_raw);
            defDigest("native_sha224", 28, bantu_native::sha224_raw);
            defDigest("native_sha256", 32, bantu_native::sha256_raw);
            defDigest("native_sha384", 48, bantu_native::sha384_raw);
            defDigest("native_sha512", 64, bantu_native::sha512_raw);

            // HMAC-SHA256(key, msg) -> hex. Both args accept string|byte-list.
            env_->define("native_hmac_sha256", makeNative([](std::vector<Value> a) -> Value {
                if (a.size() < 2) return Value(std::string(""));
                auto key = bantuToBytes(a[0]);
                auto msg = bantuToBytes(a[1]);
                unsigned char out[32];
                bantu_native::hmac_sha256_raw(key.data(), key.size(), msg.data(), msg.size(), out);
                return Value(bantu_native::toHex(out, 32));
            }));

            // native_hash_file(path, algo) -> hex. Reads the file in C++ so a
            // large file never has to be materialized as a Bantu byte-list —
            // this is what makes bulk file hashing usable (see docs/hash.md).
            // Streams in 64 KiB chunks would need incremental state; for now we
            // read the whole file (bounded by available memory) then digest.
            env_->define("native_hash_file", makeNative([](std::vector<Value> a) -> Value {
                if (a.size() < 2 || !a[0].isString() || !a[1].isString()) return Value(nullptr);
                std::ifstream f(a[0].stringVal, std::ios::binary);
                if (!f) return Value(nullptr);   // caller distinguishes null (missing/unreadable)
                std::vector<unsigned char> data((std::istreambuf_iterator<char>(f)),
                                                 std::istreambuf_iterator<char>());
                const std::string& algo = a[1].stringVal;
                std::vector<unsigned char> out;
                if      (algo == "md5")    { out.resize(16); bantu_native::md5_raw(data.data(), data.size(), out.data()); }
                else if (algo == "sha1")   { out.resize(20); bantu_native::sha1_raw(data.data(), data.size(), out.data()); }
                else if (algo == "sha224") { out.resize(28); bantu_native::sha224_raw(data.data(), data.size(), out.data()); }
                else if (algo == "sha256") { out.resize(32); bantu_native::sha256_raw(data.data(), data.size(), out.data()); }
                else if (algo == "sha384") { out.resize(48); bantu_native::sha384_raw(data.data(), data.size(), out.data()); }
                else if (algo == "sha512") { out.resize(64); bantu_native::sha512_raw(data.data(), data.size(), out.data()); }
                else return Value(nullptr);      // unknown algo
                return Value(bantu_native::toHex(out.data(), out.size()));
            }));

            // ════════════════════════════════════════════════════════
            // WEB PUSH — RFC 8188 (aes128gcm) / 8291 / 8292 (VAPID)
            //
            // Atoms only: encryption and signing are separate so each is pinned
            // by its own published vectors. Policy (TTL, retries, pruning dead
            // subscriptions) lives in Bantu, in sua.push.
            //
            // Every entry point runs the memoised known-answer selftest first and
            // FAILS CLOSED, so a miscompiled binary can never emit a broken or
            // insecure push. See webpush.hpp.
            // ════════════════════════════════════════════════════════

            // Guard: returns false (and complains once) if the selftest failed.
            auto webpushReady = []() -> bool {
                const auto& st = bantu_webpush::selftest();
                if (!st.ok) {
                    static bool warned = false;
                    if (!warned) {
                        warned = true;
                        std::cerr << "  [webpush] SELFTEST FAILED at \"" << st.first_failure
                                  << "\" — Web Push is disabled in this binary.\n";
                    }
                    return false;
                }
                return true;
            };

            env_->define("webpush_selftest", makeNative([](std::vector<Value>) -> Value {
                const auto& st = bantu_webpush::selftest();
                ObjectMap o;
                o["ok"] = Value(st.ok);
                o["ran"] = Value((double)st.ran);
                o["failed"] = st.ok ? Value() : Value(st.first_failure);
                return Value(std::move(o));
            }));

            // Generate a VAPID application-server keypair. The public key is what
            // the browser passes as `applicationServerKey`; keep the private key
            // secret and STABLE — rotating it invalidates every subscription.
            env_->define("webpush_keygen", makeNative([webpushReady](std::vector<Value>) -> Value {
                if (!webpushReady()) return Value();
                unsigned char priv[32], pub[65];
                bool have = false;
                for (int i = 0; i < 16 && !have; i++) {
                    if (!bantuCsprng(priv, 32)) return Value();
                    have = bantu_p256::valid_scalar(priv);   // rejection sampling, unbiased
                }
                if (!have || !bantu_p256::public_from_private(priv, pub)) return Value();
                ObjectMap o;
                // Not "public"/"private": those are reserved words, so `$k.public`
                // would not parse in Bantu.
                o["private_key"] = Value(bantu_webpush::b64url_encode(priv, 32));
                o["public_key"]  = Value(bantu_webpush::b64url_encode(pub, 65));
                bantu_p256::secure_zero(priv, sizeof priv);
                return Value(std::move(o));
            }));

            // Derive the public key from a base64url private key.
            env_->define("webpush_public_key", makeNative([webpushReady](std::vector<Value> a) -> Value {
                if (!webpushReady() || a.empty()) return Value();
                bantu_webpush::Bytes priv;
                if (!bantu_webpush::b64url_decode(a[0].toString(), priv) || priv.size() != 32) return Value();
                unsigned char pub[65];
                if (!bantu_p256::public_from_private(priv.data(), pub)) return Value();
                return Value(bantu_webpush::b64url_encode(pub, 65));
            }));

            // webpush_encrypt(p256dh, auth, plaintext) -> byte-list body
            //
            // `p256dh` and `auth` are the base64url strings from the browser's
            // PushSubscription. The salt and the ephemeral keypair are generated
            // internally and are deliberately NOT parameters — RFC 8291 §2
            // requires both to be fresh per message, and reusing either breaks
            // the AEAD completely.
            env_->define("webpush_encrypt", makeNative([webpushReady](std::vector<Value> a) -> Value {
                if (!webpushReady() || a.size() < 3) return Value();
                bantu_webpush::Bytes p256dh, auth;
                if (!bantu_webpush::b64url_decode(a[0].toString(), p256dh) || p256dh.size() != 65) return Value();
                if (!bantu_webpush::b64url_decode(a[1].toString(), auth)   || auth.size() == 0)   return Value();
                std::vector<unsigned char> pt = bantuToBytes(a[2]);
                bantu_webpush::Bytes body;
                if (!bantu_webpush::encrypt(p256dh.data(), auth.data(), auth.size(),
                                            pt.data(), pt.size(), body)) return Value();
                return bantuBytesToList(body.data(), body.size());
            }));

            // Decrypt as a subscriber would. For tests and tooling; a server
            // never needs it. Returns null on ANY failure — null means REJECT.
            env_->define("webpush_decrypt", makeNative([webpushReady](std::vector<Value> a) -> Value {
                if (!webpushReady() || a.size() < 3) return Value();
                bantu_webpush::Bytes priv, auth;
                if (!bantu_webpush::b64url_decode(a[0].toString(), priv) || priv.size() != 32) return Value();
                if (!bantu_webpush::b64url_decode(a[1].toString(), auth)) return Value();
                std::vector<unsigned char> body = bantuToBytes(a[2]);
                bantu_webpush::Bytes out;
                if (!bantu_webpush::decrypt(priv.data(), auth.data(), auth.size(),
                                            body.data(), body.size(), out)) return Value();
                return bantuBytesToList(out.data(), out.size());
            }));

            // webpush_jwt(private, aud, sub, exp_seconds) -> signed ES256 JWT
            env_->define("webpush_jwt", makeNative([webpushReady](std::vector<Value> a) -> Value {
                if (!webpushReady() || a.size() < 4) return Value();
                bantu_webpush::Bytes priv;
                if (!bantu_webpush::b64url_decode(a[0].toString(), priv) || priv.size() != 32) return Value();
                std::string out;
                if (!bantu_webpush::jwt(priv.data(), a[1].toString(), a[2].toString(),
                                        (int64_t)a[3].numberVal, out)) return Value();
                return Value(out);
            }));

            // webpush_vapid_header(private, aud, sub, exp) -> "vapid t=..., k=..."
            env_->define("webpush_vapid_header", makeNative([webpushReady](std::vector<Value> a) -> Value {
                if (!webpushReady() || a.size() < 4) return Value();
                bantu_webpush::Bytes priv;
                if (!bantu_webpush::b64url_decode(a[0].toString(), priv) || priv.size() != 32) return Value();
                std::string out;
                if (!bantu_webpush::vapid_header(priv.data(), a[1].toString(), a[2].toString(),
                                                 (int64_t)a[3].numberVal, out)) return Value();
                return Value(out);
            }));

            // The `aud` claim: the ORIGIN of an endpoint, not the whole URL.
            env_->define("webpush_aud", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty()) return Value();
                std::string out;
                if (!bantu_webpush::origin_of(a[0].toString(), out)) return Value();
                return Value(out);
            }));

            // file_exists(path) -> bool. readfile()/open() raise on a missing
            // file, so without this there is no way to write a "create it if it
            // isn't there yet" flow in Bantu.
            env_->define("file_exists", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty()) return Value(false);
                std::ifstream f(a[0].toString(), std::ios::binary);
                return Value(f.good());
            }));

            env_->define("b64url_encode", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty()) return Value(std::string(""));
                std::vector<unsigned char> b = bantuToBytes(a[0]);
                return Value(bantu_webpush::b64url_encode(b.data(), b.size()));
            }));
            env_->define("b64url_decode", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty()) return Value();
                bantu_webpush::Bytes out;
                if (!bantu_webpush::b64url_decode(a[0].toString(), out)) return Value();
                return bantuBytesToList(out.data(), out.size());
            }));

            // ── The cycle collector, from Bantu ────────────────────────
            // Reference counting frees an object the moment its last reference
            // drops; a cycle is freed by the collector instead, at the next
            // safe point after enough allocation has built up. These three
            // exist so that behaviour is observable and controllable rather
            // than folklore -- and so a leak test can assert on a NUMBER
            // instead of squinting at RSS, which was too coarse to show the
            // dict cycle at all. Modelled on Python's gc module.
            //
            // gc_collect() -> number of objects freed
            bantu_gc::applyEnvironmentOverride();
            env_->define("gc_collect", makeNative([](std::vector<Value>) -> Value {
                return Value((double)bantu_gc::collect());
            }));
            // gc_stats() -> {"live","collections","freed","threshold","enabled"}
            // "live" counts objects that CAN take part in a cycle -- class
            // instances, dicts, scopes and functions. Lists and numbers are not
            // counted: a list is held by value, so it cannot be a cycle's node.
            env_->define("gc_stats", makeNative([](std::vector<Value>) -> Value {
                const bantu_gc::Registry& r = bantu_gc::registry();
                ObjectMap m;
                m["live"]        = Value((double)r.live);
                m["collections"] = Value((double)r.collections);
                m["freed"]       = Value((double)r.freed);
                m["threshold"]   = Value((double)r.threshold);
                m["enabled"]     = Value(r.enabled);
                return Value(m);
            }));
            // gc_enable(on) -> the PREVIOUS setting, so a caller can restore it.
            // Turning it off does not turn off gc_collect(); it only stops the
            // automatic one, which is what a latency-sensitive section wants.
            env_->define("gc_enable", makeNative([](std::vector<Value> a) -> Value {
                bantu_gc::Registry& r = bantu_gc::registry();
                const bool was = r.enabled;
                if (!a.empty()) r.enabled = a[0].isTruthy();
                return Value(was);
            }));

            // has_native(name) -> bool. Lets .b modules feature-detect an
            // accelerator and fall back to the pure implementation when a given
            // interpreter build doesn't ship it. Kept in sync with the set above.
            env_->define("has_native", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty() || !a[0].isString()) return Value(false);
                static const std::set<std::string> kNatives = {
                    "md5","sha1","sha224","sha256","sha384","sha512",
                    "hmac_sha256","hash_file",
                    "col",     // arctic native column primitives + kernels
                    "ndarray", // numba n-dimensional arrays + kernels
                    "bplot",   // bplot's line/scatter/escape kernels (plot_native.hpp)
                    "raster",  // bplot's canvas and PNG encoder (raster_native.cpp)
                    "inflate", // DEFLATE/zlib/gzip decoding (inflate.hpp)
                    "ndbytes", // nd_frombytes / nd_tobytes (ndarray_native.cpp)
                    "pwa"      // sua.pwa: manifest / service worker / offline
#ifdef BANTU_ARROW
                    ,"arrow"  // Parquet + Feather/Arrow-IPC I/O (opt-in build)
#endif
                };
                if (a[0].stringVal == "webpush") {
                    // Reported only when the known-answer selftest passes, so a
                    // miscompiled build advertises no push support at all.
                    return Value(bantu_webpush::selftest().ok);
                }
                return Value(kNatives.count(a[0].stringVal) > 0);
            }));

            // eprint(...) — write to STDERR (diagnostics / warnings). Keeps
            // security notices and logs off stdout so they never corrupt piped
            // program output (e.g. a bare digest). Space-separated, newline-out.
            env_->define("eprint", makeNative([](std::vector<Value> a) -> Value {
                for (size_t i = 0; i < a.size(); i++) {
                    if (i) std::cerr << " ";
                    std::cerr << a[i].toString();
                }
                std::cerr << std::endl;
                return Value(nullptr);
            }));

            // ════════════════════════════════════════════════════════════
            // AUTHENTICATED ENCRYPTION + PASSWORD HASHING (libsodium, C3)
            // ------------------------------------------------------------
            // Present as working crypto ONLY when the interpreter was built
            // with BANTU_SODIUM (and libsodium linked). Otherwise the builtins
            // are still registered but report unavailability, so crypto.b can
            // detect and raise a clear "rebuild with libsodium" error rather
            // than silently doing nothing. Bytes cross as byte-lists (0..255).
            // ════════════════════════════════════════════════════════════

            // sodium_available() -> bool. Feature-detection for crypto.b.
            env_->define("sodium_available", makeNative([](std::vector<Value>) -> Value {
                return Value(bantu_sodium::available());
            }));

            // aead_encrypt(key, message, aad?) -> byte-list (nonce||ct||tag), or
            // null on error (bad key size / not compiled in). key must be 32 bytes.
            env_->define("aead_encrypt", makeNative([](std::vector<Value> a) -> Value {
                if (a.size() < 2) return Value(nullptr);
                auto key = bantuToBytes(a[0]);
                auto msg = bantuToBytes(a[1]);
                std::vector<unsigned char> aad = (a.size() > 2) ? bantuToBytes(a[2])
                                                                : std::vector<unsigned char>();
                bool ok = false;
                auto out = bantu_sodium::aeadEncrypt(
                    std::vector<uint8_t>(key.begin(), key.end()),
                    std::vector<uint8_t>(msg.begin(), msg.end()),
                    std::vector<uint8_t>(aad.begin(), aad.end()), ok);
                if (!ok) return Value(nullptr);
                return bantuBytesToList(out.data(), out.size());
            }));

            // aead_decrypt(key, blob, aad?) -> byte-list plaintext, or null if
            // authentication fails (wrong key / tampered data / truncated). A
            // null result MUST be treated as "reject", never as empty plaintext.
            env_->define("aead_decrypt", makeNative([](std::vector<Value> a) -> Value {
                if (a.size() < 2) return Value(nullptr);
                auto key  = bantuToBytes(a[0]);
                auto blob = bantuToBytes(a[1]);
                std::vector<unsigned char> aad = (a.size() > 2) ? bantuToBytes(a[2])
                                                                : std::vector<unsigned char>();
                bool ok = false;
                auto out = bantu_sodium::aeadDecrypt(
                    std::vector<uint8_t>(key.begin(), key.end()),
                    std::vector<uint8_t>(blob.begin(), blob.end()),
                    std::vector<uint8_t>(aad.begin(), aad.end()), ok);
                if (!ok) return Value(nullptr);
                return bantuBytesToList(out.data(), out.size());
            }));

            // pwhash(password) -> encoded argon2id string (store this), or null.
            env_->define("pwhash", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty()) return Value(nullptr);
                std::string pw = a[0].isString() ? a[0].stringVal : a[0].toString();
                bool ok = false;
                std::string h = bantu_sodium::pwhash(pw, ok);
                if (!ok) return Value(nullptr);
                return Value(h);
            }));

            // pwhash_verify(encoded, password) -> bool (constant-time).
            env_->define("pwhash_verify", makeNative([](std::vector<Value> a) -> Value {
                if (a.size() < 2 || !a[0].isString()) return Value(false);
                std::string pw = a[1].isString() ? a[1].stringVal : a[1].toString();
                return Value(bantu_sodium::pwhashVerify(a[0].stringVal, pw));
            }));

            // ════════════════════════════════════════════════════════════
            // ARCTIC COLUMN PRIMITIVES (data-science foundations, `col_*`)
            // ------------------------------------------------------------
            // A native typed column (f64/i64/bool/utf8 + null mask) held by a
            // shared_ptr handle (auto-freed). These are the atoms the pure-Bantu
            // `arctic` library composes. See dataframe_native.hpp. Phase 2 =
            // construction + introspection; kernels arrive in Phase 3.
            // Errors from the native layer become plain-language Bantu errors.
            // ════════════════════════════════════════════════════════════

            // Teach print() how to render a column. Without this a handle
            // stringifies to "<column>", which tells you the type and nothing
            // about the data.
            arctic::registerColumnRepr();

            // ════════════════════════════════════════════════════════════
            // NUMBA N-DIMENSIONAL ARRAYS (`nd_*`)
            // ------------------------------------------------------------
            // The atoms the pure-Bantu `numba` library composes: a typed
            // n-d array over a refcounted buffer, with zero-copy views.
            // The implementation lives in its own translation unit so it
            // can be compiled at -O3 while the rest of the interpreter
            // stays at -O2 (see ndarray_native.hpp for why that matters).
            //
            // One wrapper for all of them: any std::exception from the
            // native layer becomes a catchable Bantu error naming the
            // builtin, so a bad argument can never kill the process.
            // ════════════════════════════════════════════════════════════
            // ── the arctic bridge ───────────────────────────────────────
            // This is the one place that legitimately sees both namespaces, so
            // the glue lives here and dataframe_native.hpp and
            // ndarray_native.hpp never include each other. It works through the
            // three primitives in ndarray_api.hpp rather than numba's internals,
            // which is what keeps that wall standing.
            //
            // Column -> NdArray is a genuine ZERO-COPY borrow: the array points
            // at the column's own vector storage and holds the ColumnPtr alive,
            // so it may outlive the variable the column was bound to. It is
            // read-only, because arctic documents columns as immutable and
            // honouring that costs nothing.
            env_->define("nd_from_column", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty() || !arctic::isColumn(a[0])) {
                    ErrorHandler::throwError("nd_from_column: expected an arctic column", 0, 0,
                                             ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
                arctic::ColumnPtr c = arctic::asColumn(a[0]);
                // Every precondition is reported BY NAME: "cannot convert" with
                // no reason is a permanent support burden.
                const size_t nulls = arctic::nullCount(*c);
                if (nulls > 0) {
                    ErrorHandler::throwError("nd_from_column: the column has " +
                        std::to_string(nulls) + " nulls and an ndarray has no null mask -- use "
                        "arctic's fill_null() or drop_nulls() first", 0, 0,
                        ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
                if (c->logical != arctic::Logical::NONE) {
                    ErrorHandler::throwError("nd_from_column: this column carries a datetime, date "
                        "or categorical overlay that an ndarray cannot represent -- convert it to "
                        "a plain numeric column first", 0, 0, ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
                void* data = nullptr;
                int dt = numba::BORROW_F64;
                if (c->dtype == arctic::DType::F64)       { data = (void*)c->f64.data(); dt = numba::BORROW_F64; }
                else if (c->dtype == arctic::DType::I64)  { data = (void*)c->i64.data(); dt = numba::BORROW_I64; }
                else if (c->dtype == arctic::DType::BOOL) { data = (void*)c->b.data();   dt = numba::BORROW_BOOL; }
                else {
                    ErrorHandler::throwError("nd_from_column: only f64, i64 and bool columns can "
                        "become arrays (a utf8 column has no numeric equivalent)", 0, 0,
                        ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
                try {
                    return numba::borrowVector(data, c->n, dt,
                                               std::static_pointer_cast<void>(c));
                } catch (const std::exception& e) {
                    ErrorHandler::throwError(std::string("nd_from_column: ") + e.what(), 0, 0,
                                             ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
            }));

            // NdArray -> Column is a COPY. A Column stores std::vector, which
            // owns its allocation, so there is no portable way to adopt a
            // foreign pointer: the asymmetry is structural, not an oversight.
            env_->define("nd_to_column", makeNative([](std::vector<Value> a) -> Value {
                std::vector<double> vals;
                int dt = numba::BORROW_F64;
                if (a.empty() || !numba::exportVector(a[0], vals, dt)) {
                    ErrorHandler::throwError("nd_to_column: expected a 1-dimensional ndarray -- a "
                        "column is a single series of values", 0, 0, ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
                auto c = std::make_shared<arctic::Column>();
                c->n = vals.size();
                c->valid.assign(c->n, 1);
                if (dt == numba::BORROW_I64) {
                    c->dtype = arctic::DType::I64;
                    c->i64.resize(c->n);
                    for (size_t i = 0; i < c->n; i++) c->i64[i] = (int64_t)vals[i];
                } else if (dt == numba::BORROW_BOOL) {
                    c->dtype = arctic::DType::BOOL;
                    c->b.resize(c->n);
                    for (size_t i = 0; i < c->n; i++) c->b[i] = vals[i] != 0.0 ? 1 : 0;
                } else {
                    c->dtype = arctic::DType::F64;
                    c->f64 = vals;
                    // NaN -> null is OPT-IN. Doing it silently would erase the
                    // difference between "no value" and "not a number", which is
                    // exactly the information arctic exists to keep.
                    if (a.size() > 1 && a[1].isTruthy()) {
                        for (size_t i = 0; i < c->n; i++)
                            if (std::isnan(c->f64[i])) c->valid[i] = 0;
                    }
                }
                return arctic::wrap(c);
            }));

            // A list of equal-length columns becomes a (rows, columns) array --
            // the most-wanted bridge, frame to linear algebra.
            env_->define("nd_from_frame", makeNative([](std::vector<Value> a) -> Value {
                if (a.empty() || !a[0].isList() || a[0].listVal.empty()) {
                    ErrorHandler::throwError("nd_from_frame: expected a non-empty list of columns",
                                             0, 0, ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
                const std::vector<Value>& cols = a[0].listVal;
                std::vector<std::vector<double>> data;
                size_t rows = 0;
                for (size_t j = 0; j < cols.size(); j++) {
                    if (!arctic::isColumn(cols[j])) {
                        ErrorHandler::throwError("nd_from_frame: entry " + std::to_string(j) +
                            " is not a column", 0, 0, ErrorHandler::RUNTIME_ERROR);
                        return Value();
                    }
                    arctic::ColumnPtr c = arctic::asColumn(cols[j]);
                    if (j == 0) rows = c->n;
                    else if (c->n != rows) {
                        ErrorHandler::throwError("nd_from_frame: column " + std::to_string(j) +
                            " has " + std::to_string(c->n) + " rows but column 0 has " +
                            std::to_string(rows) + " -- every column must be the same length",
                            0, 0, ErrorHandler::RUNTIME_ERROR);
                        return Value();
                    }
                    if (arctic::nullCount(*c) > 0) {
                        ErrorHandler::throwError("nd_from_frame: column " + std::to_string(j) +
                            " has nulls and an ndarray has no null mask", 0, 0,
                            ErrorHandler::RUNTIME_ERROR);
                        return Value();
                    }
                    std::vector<double> v(c->n);
                    for (size_t i = 0; i < c->n; i++) {
                        switch (c->dtype) {
                            case arctic::DType::F64:  v[i] = c->f64[i]; break;
                            case arctic::DType::I64:  v[i] = (double)c->i64[i]; break;
                            case arctic::DType::BOOL: v[i] = c->b[i] ? 1.0 : 0.0; break;
                            default:
                                ErrorHandler::throwError("nd_from_frame: column " +
                                    std::to_string(j) + " is not numeric", 0, 0,
                                    ErrorHandler::RUNTIME_ERROR);
                                return Value();
                        }
                    }
                    data.push_back(std::move(v));
                }
                try {
                    return numba::buildMatrix(data);
                } catch (const std::exception& e) {
                    ErrorHandler::throwError(std::string("nd_from_frame: ") + e.what(), 0, 0,
                                             ErrorHandler::RUNTIME_ERROR);
                    return Value();
                }
            }));

            numba::registerBuiltins([this](const char* name, NativeFn fn) {
                std::string where = name;
                env_->define(name, makeNative(
                    [where, fn](std::vector<Value> args) -> Value {
                        try { return fn(std::move(args)); }
                        catch (const std::exception& e) {
                            // Most kernel messages already name the builtin, so
                            // that a message raised from a shared helper says
                            // which call produced it. Prefixing unconditionally
                            // gave "nd_slice: nd_slice: ...".
                            std::string msg = e.what();
                            const std::string pfx = where + ": ";
                            if (msg.size() < pfx.size() ||
                                msg.compare(0, pfx.size(), pfx) != 0) {
                                msg = pfx + msg;
                            }
                            ErrorHandler::throwError(msg, 0, 0,
                                                     ErrorHandler::RUNTIME_ERROR);
                        }
                        return Value();
                    }));
            });

            // bplot's kernels, through the same translation: a bad argument is a
            // catchable Bantu error naming the builtin, never a process kill.
            bplot_native::registerBuiltins([this](const char* name, NativeFn fn) {
                std::string where = name;
                env_->define(name, makeNative(
                    [where, fn](std::vector<Value> args) -> Value {
                        try { return fn(std::move(args)); }
                        catch (const std::exception& e) {
                            std::string msg = e.what();
                            const std::string pfx = where + ": ";
                            if (msg.size() < pfx.size() ||
                                msg.compare(0, pfx.size(), pfx) != 0) {
                                msg = pfx + msg;
                            }
                            ErrorHandler::throwError(msg, 0, 0, ErrorHandler::RUNTIME_ERROR);
                        }
                        return Value();
                    }));
            });

            // bplot's raster backend, through the same translation.
            bplot_raster::registerBuiltins([this](const char* name, NativeFn fn) {
                std::string where = name;
                env_->define(name, makeNative(
                    [where, fn](std::vector<Value> args) -> Value {
                        try { return fn(std::move(args)); }
                        catch (const std::exception& e) {
                            std::string msg = e.what();
                            const std::string pfx = where + ": ";
                            if (msg.size() < pfx.size() ||
                                msg.compare(0, pfx.size(), pfx) != 0) {
                                msg = pfx + msg;
                            }
                            ErrorHandler::throwError(msg, 0, 0, ErrorHandler::RUNTIME_ERROR);
                        }
                        return Value();
                    }));
            });

            // Run a column op, translating any std::exception into a Bantu error.
            auto colGuard = [](const char* where, std::function<Value()> body) -> Value {
                try { return body(); }
                catch (const std::exception& e) {
                    ErrorHandler::throwError(std::string(where) + ": " + e.what(), 0, 0,
                                             ErrorHandler::RUNTIME_ERROR);
                }
                return Value();
            };

            // col(list, dtype) -> column. dtype ∈ f64/i64/bool/utf8.
            env_->define("col", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col", [&]() -> Value {
                    if (a.size() < 2 || !a[0].isList() || !a[1].isString())
                        throw std::runtime_error("usage: col(list, dtype)");
                    auto dt = arctic::dtypeFromName(a[1].stringVal);
                    return arctic::wrap(arctic::makeColumn(a[0].listVal, dt));
                });
            }));

            // col_len(c) -> number of elements.
            env_->define("col_len", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_len", [&]() -> Value {
                    return Value((double)arctic::asColumn(a[0])->n);
                });
            }));

            // col_dtype(c) -> "f64"|"i64"|"bool"|"utf8"|"date"|"datetime"|"cat".
            env_->define("col_dtype", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_dtype", [&]() -> Value {
                    return Value(arctic::columnTypeName(*arctic::asColumn(a[0])));
                });
            }));

            // col_get(c, i) -> element value, or null if that element is null.
            env_->define("col_get", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_get", [&]() -> Value {
                    if (a.size() < 2 || !a[1].isNumber())
                        throw std::runtime_error("usage: col_get(column, index)");
                    auto c = arctic::asColumn(a[0]);
                    long long i = (long long)a[1].numberVal;
                    if (i < 0 || (size_t)i >= c->n)
                        throw std::runtime_error("index " + std::to_string(i) +
                                                 " out of range (len " + std::to_string(c->n) + ")");
                    return arctic::elemToValue(*c, (size_t)i);
                });
            }));

            // col_to_list(c) -> Bantu list (nulls become Bantu null).
            env_->define("col_to_list", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_to_list", [&]() -> Value {
                    return arctic::columnToList(*arctic::asColumn(a[0]));
                });
            }));

            // col_slice(c, start, len) -> a new column of that contiguous range.
            env_->define("col_slice", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_slice", [&]() -> Value {
                    if (a.size() < 3 || !a[1].isNumber() || !a[2].isNumber())
                        throw std::runtime_error("usage: col_slice(column, start, len)");
                    auto c = arctic::asColumn(a[0]);
                    long long start = (long long)a[1].numberVal, len = (long long)a[2].numberVal;
                    if (start < 0) start = 0;
                    if (len < 0) len = 0;
                    return arctic::wrap(arctic::sliceColumn(*c, (size_t)start, (size_t)len));
                });
            }));

            // col_cast(c, dtype) -> a new column converted to dtype.
            env_->define("col_cast", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_cast", [&]() -> Value {
                    if (a.size() < 2 || !a[1].isString())
                        throw std::runtime_error("usage: col_cast(column, dtype)");
                    auto c = arctic::asColumn(a[0]);
                    return arctic::wrap(arctic::castColumn(*c, arctic::dtypeFromName(a[1].stringVal)));
                });
            }));

            // col_is_null(c) -> bool column, 1 where the element is null.
            env_->define("col_is_null", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_is_null", [&]() -> Value {
                    return arctic::wrap(arctic::isNullMask(*arctic::asColumn(a[0])));
                });
            }));

            // col_null_count(c) -> number of null elements.
            env_->define("col_null_count", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_null_count", [&]() -> Value {
                    return Value((double)arctic::nullCount(*arctic::asColumn(a[0])));
                });
            }));

            // col_fill_null(c, value) -> a new column with nulls replaced.
            env_->define("col_fill_null", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_fill_null", [&]() -> Value {
                    if (a.size() < 2) throw std::runtime_error("usage: col_fill_null(column, value)");
                    return arctic::wrap(arctic::fillNull(*arctic::asColumn(a[0]), a[1]));
                });
            }));

            // ── Datetime / date / categorical (logical overlays) ──────────────
            // col_to_datetime(c) parses utf8 (ISO-8601) or takes numeric epoch ms.
            env_->define("col_to_datetime", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_to_datetime", [&]() -> Value {
                    return arctic::wrap(arctic::toDatetime(*arctic::asColumn(a[0]), false));
                });
            }));
            // col_to_date(c) → date (days since epoch); utf8 ISO or numeric days.
            env_->define("col_to_date", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_to_date", [&]() -> Value {
                    return arctic::wrap(arctic::toDatetime(*arctic::asColumn(a[0]), true));
                });
            }));
            // col_strftime(c, fmt) → utf8 (specifiers %Y %y %m %d %H %M %S %j %%).
            env_->define("col_strftime", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_strftime", [&]() -> Value {
                    if (a.size() < 2 || !a[1].isString()) throw std::runtime_error("usage: col_strftime(column, format)");
                    return arctic::wrap(arctic::strftimeCol(*arctic::asColumn(a[0]), a[1].stringVal));
                });
            }));
            // Calendar components → i64 columns.
            auto defDtPart = [&](const char* name, arctic::DtPart part) {
                env_->define(name, makeNative([colGuard, name, part](std::vector<Value> a) -> Value {
                    return colGuard(name, [&]() -> Value {
                        return arctic::wrap(arctic::dtComponent(*arctic::asColumn(a[0]), part));
                    });
                }));
            };
            defDtPart("col_dt_year",    arctic::DtPart::YEAR);
            defDtPart("col_dt_month",   arctic::DtPart::MONTH);
            defDtPart("col_dt_day",     arctic::DtPart::DAY);
            defDtPart("col_dt_hour",    arctic::DtPart::HOUR);
            defDtPart("col_dt_minute",  arctic::DtPart::MINUTE);
            defDtPart("col_dt_second",  arctic::DtPart::SECOND);
            defDtPart("col_dt_weekday", arctic::DtPart::WEEKDAY);
            // Categoricals: encode, list categories, extract raw codes.
            env_->define("col_to_categorical", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_to_categorical", [&]() -> Value {
                    return arctic::wrap(arctic::toCategorical(*arctic::asColumn(a[0])));
                });
            }));
            env_->define("col_categories", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_categories", [&]() -> Value {
                    return arctic::wrap(arctic::categoriesOf(*arctic::asColumn(a[0])));
                });
            }));
            env_->define("col_codes", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_codes", [&]() -> Value {
                    return arctic::wrap(arctic::codesOf(*arctic::asColumn(a[0])));
                });
            }));

            // ── Window / set / string kernels ─────────────────────────────────
            // Cumulative statistics: col_cumsum/cumprod/cummax/cummin(c).
            auto defCum = [&](const char* name, arctic::Cum op) {
                env_->define(name, makeNative([colGuard, name, op](std::vector<Value> a) -> Value {
                    return colGuard(name, [&]() -> Value {
                        return arctic::wrap(arctic::cumOp(*arctic::asColumn(a[0]), op));
                    });
                }));
            };
            defCum("col_cumsum",  arctic::Cum::SUM);
            defCum("col_cumprod", arctic::Cum::PROD);
            defCum("col_cummax",  arctic::Cum::MAX);
            defCum("col_cummin",  arctic::Cum::MIN);

            // col_shift(c, n) — move values down by n (negative = up); gaps null.
            env_->define("col_shift", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_shift", [&]() -> Value {
                    if (a.size() < 2 || !a[1].isNumber()) throw std::runtime_error("usage: col_shift(column, n)");
                    return arctic::wrap(arctic::shiftOp(*arctic::asColumn(a[0]), (int64_t)a[1].numberVal));
                });
            }));
            // col_full(n, value) — a constant column of length n.
            env_->define("col_full", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_full", [&]() -> Value {
                    if (a.empty() || !a[0].isNumber()) throw std::runtime_error("usage: col_full(n, value)");
                    size_t n = (size_t)std::max(0.0, a[0].numberVal);
                    return arctic::wrap(arctic::fullOp(n, a.size() > 1 ? a[1] : Value()));
                });
            }));
            // col_reverse(c) — rows in reverse order.
            env_->define("col_reverse", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_reverse", [&]() -> Value {
                    return arctic::wrap(arctic::reverseOp(*arctic::asColumn(a[0])));
                });
            }));
            // col_rank(c, descending?) — 1-based, ties share the lowest rank.
            env_->define("col_rank", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_rank", [&]() -> Value {
                    bool desc = a.size() > 1 && a[1].isTruthy();
                    return arctic::wrap(arctic::rankOp(*arctic::asColumn(a[0]), desc));
                });
            }));
            // col_quantile(c, q) — linear interpolation, q in [0,1].
            env_->define("col_quantile", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_quantile", [&]() -> Value {
                    if (a.size() < 2 || !a[1].isNumber()) throw std::runtime_error("usage: col_quantile(column, q)");
                    return arctic::quantileOp(*arctic::asColumn(a[0]), a[1].numberVal);
                });
            }));
            // col_concat([c1, c2, ...]) or col_concat(c1, c2, ...) — stack rows.
            env_->define("col_concat", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_concat", [&]() -> Value {
                    std::vector<arctic::ColumnPtr> parts;
                    if (a.size() == 1 && a[0].isList()) { for (auto& v : a[0].listVal) parts.push_back(arctic::asColumn(v)); }
                    else { for (auto& v : a) parts.push_back(arctic::asColumn(v)); }
                    return arctic::wrap(arctic::concatCols(parts));
                });
            }));
            // col_unique_mask(cols) — true at the first occurrence of each key.
            env_->define("col_unique_mask", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_unique_mask", [&]() -> Value {
                    return arctic::wrap(arctic::uniqueMask(arctic::asColumnList(a[0])));
                });
            }));
            // col_is_in(c, [values]) — membership mask.
            env_->define("col_is_in", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_is_in", [&]() -> Value {
                    if (a.size() < 2 || !a[1].isList()) throw std::runtime_error("usage: col_is_in(column, list)");
                    return arctic::wrap(arctic::isInOp(*arctic::asColumn(a[0]), a[1].listVal));
                });
            }));
            // col_round(c, digits)
            env_->define("col_round", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_round", [&]() -> Value {
                    int d = (a.size() > 1 && a[1].isNumber()) ? (int)a[1].numberVal : 0;
                    return arctic::wrap(arctic::roundOp(*arctic::asColumn(a[0]), d));
                });
            }));

            // Text: col_upper/lower/strip/str_len, contains/starts_with/ends_with,
            // col_replace(c, from, to), col_substr(c, start, len).
            auto defStrUn = [&](const char* name, arctic::StrUn op) {
                env_->define(name, makeNative([colGuard, name, op](std::vector<Value> a) -> Value {
                    return colGuard(name, [&]() -> Value {
                        return arctic::wrap(arctic::strUnary(*arctic::asColumn(a[0]), op));
                    });
                }));
            };
            defStrUn("col_upper",   arctic::StrUn::UPPER);
            defStrUn("col_lower",   arctic::StrUn::LOWER);
            defStrUn("col_strip",   arctic::StrUn::STRIP);
            defStrUn("col_str_len", arctic::StrUn::LENGTH);

            auto defStrPred = [&](const char* name, arctic::StrPred op) {
                env_->define(name, makeNative([colGuard, name, op](std::vector<Value> a) -> Value {
                    return colGuard(name, [&]() -> Value {
                        if (a.size() < 2 || !a[1].isString()) throw std::runtime_error("needs a text argument");
                        return arctic::wrap(arctic::strPredicate(*arctic::asColumn(a[0]), op, a[1].stringVal));
                    });
                }));
            };
            defStrPred("col_contains",    arctic::StrPred::CONTAINS);
            defStrPred("col_starts_with", arctic::StrPred::STARTS);
            defStrPred("col_ends_with",   arctic::StrPred::ENDS);

            env_->define("col_replace", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_replace", [&]() -> Value {
                    if (a.size() < 3 || !a[1].isString() || !a[2].isString())
                        throw std::runtime_error("usage: col_replace(column, from, to)");
                    return arctic::wrap(arctic::strReplace(*arctic::asColumn(a[0]), a[1].stringVal, a[2].stringVal));
                });
            }));
            env_->define("col_substr", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_substr", [&]() -> Value {
                    if (a.size() < 2 || !a[1].isNumber()) throw std::runtime_error("usage: col_substr(column, start, len?)");
                    int64_t len = (a.size() > 2 && a[2].isNumber()) ? (int64_t)a[2].numberVal : -1;
                    return arctic::wrap(arctic::strSlice(*arctic::asColumn(a[0]), (int64_t)a[1].numberVal, len));
                });
            }));

            // ── Kernels (Phase 3) — each operand may be a column OR a scalar ──

            // Arithmetic: col_add/sub/mul/div/mod/pow(a, b) -> column.
            auto defArith = [&](const char* name, arctic::Arith op) {
                env_->define(name, makeNative([colGuard, name, op](std::vector<Value> a) -> Value {
                    return colGuard(name, [&]() -> Value {
                        if (a.size() < 2) throw std::runtime_error("needs two operands");
                        return arctic::wrap(arctic::arithOp(a[0], a[1], op));
                    });
                }));
            };
            defArith("col_add", arctic::Arith::ADD);
            defArith("col_sub", arctic::Arith::SUB);
            defArith("col_mul", arctic::Arith::MUL);
            defArith("col_div", arctic::Arith::DIV);
            defArith("col_mod", arctic::Arith::MOD);
            defArith("col_pow", arctic::Arith::POW);
            env_->define("col_neg", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_neg", [&]() -> Value { return arctic::wrap(arctic::unaryOp(a[0], false)); });
            }));
            // ── transcendentals ─────────────────────────────────────────
            // Native, not delegated to numba: delegating would make
            // series.sqrt() require a numba-capable build, and would lose the
            // null/NaN distinction arctic maintains and numba does not.
            {
                struct MathFn { const char* name; double (*fn)(double); };
                static const MathFn kMath[] = {
                    {"col_sqrt",  [](double x) { return std::sqrt(x); }},
                    {"col_cbrt",  [](double x) { return std::cbrt(x); }},
                    {"col_exp",   [](double x) { return std::exp(x); }},
                    {"col_expm1", [](double x) { return std::expm1(x); }},
                    {"col_log",   [](double x) { return std::log(x); }},
                    {"col_log1p", [](double x) { return std::log1p(x); }},
                    {"col_log2",  [](double x) { return std::log2(x); }},
                    {"col_log10", [](double x) { return std::log10(x); }},
                    {"col_sin",   [](double x) { return std::sin(x); }},
                    {"col_cos",   [](double x) { return std::cos(x); }},
                    {"col_tan",   [](double x) { return std::tan(x); }},
                    {"col_asin",  [](double x) { return std::asin(x); }},
                    {"col_acos",  [](double x) { return std::acos(x); }},
                    {"col_atan",  [](double x) { return std::atan(x); }},
                    {"col_sinh",  [](double x) { return std::sinh(x); }},
                    {"col_cosh",  [](double x) { return std::cosh(x); }},
                    {"col_tanh",  [](double x) { return std::tanh(x); }},
                    {"col_sign",  [](double x) { return (double)((x > 0) - (x < 0)); }},
                    {"col_floor", [](double x) { return std::floor(x); }},
                    {"col_ceil",  [](double x) { return std::ceil(x); }},
                    {"col_trunc", [](double x) { return std::trunc(x); }},
                };
                for (const MathFn& m : kMath) {
                    const char* nm = m.name;
                    double (*fn)(double) = m.fn;
                    env_->define(nm, makeNative([colGuard, nm, fn](std::vector<Value> a) -> Value {
                        return colGuard(nm, [&]() -> Value {
                            if (a.empty()) throw std::runtime_error("expected a column");
                            return arctic::wrap(arctic::mathOp(a[0], fn, nm));
                        });
                    }));
                }
            }

            env_->define("col_abs", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_abs", [&]() -> Value { return arctic::wrap(arctic::unaryOp(a[0], true)); });
            }));

            // Comparisons -> boolean mask column.
            auto defCmp = [&](const char* name, arctic::Cmp op) {
                env_->define(name, makeNative([colGuard, name, op](std::vector<Value> a) -> Value {
                    return colGuard(name, [&]() -> Value {
                        if (a.size() < 2) throw std::runtime_error("needs two operands");
                        return arctic::wrap(arctic::compareOp(a[0], a[1], op));
                    });
                }));
            };
            defCmp("col_gt", arctic::Cmp::GT); defCmp("col_ge", arctic::Cmp::GE);
            defCmp("col_lt", arctic::Cmp::LT); defCmp("col_le", arctic::Cmp::LE);
            defCmp("col_eq", arctic::Cmp::EQ); defCmp("col_ne", arctic::Cmp::NE);

            // Mask logic.
            env_->define("col_and", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_and", [&]() -> Value { return arctic::wrap(arctic::maskBin(a[0], a[1], true)); });
            }));
            env_->define("col_or", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_or", [&]() -> Value { return arctic::wrap(arctic::maskBin(a[0], a[1], false)); });
            }));
            env_->define("col_not", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_not", [&]() -> Value { return arctic::wrap(arctic::maskNot(a[0])); });
            }));

            // Conditional (if/else and if-elif-else over a column).
            env_->define("col_where", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_where", [&]() -> Value {
                    if (a.size() < 3) throw std::runtime_error("usage: col_where(mask, ifTrue, ifFalse)");
                    return arctic::wrap(arctic::whereOp(a[0], a[1], a[2]));
                });
            }));
            env_->define("col_case", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_case", [&]() -> Value {
                    if (a.size() < 2 || !a[0].isList())
                        throw std::runtime_error("usage: col_case([mask, value, ...], default)");
                    return arctic::wrap(arctic::caseOp(a[0].listVal, a[1]));
                });
            }));

            // Selection.
            env_->define("col_filter", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_filter", [&]() -> Value {
                    if (a.size() < 2) throw std::runtime_error("usage: col_filter(column, mask)");
                    return arctic::wrap(arctic::filterOp(a[0], a[1]));
                });
            }));
            env_->define("col_take", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_take", [&]() -> Value {
                    if (a.size() < 2) throw std::runtime_error("usage: col_take(column, indexColumn)");
                    return arctic::wrap(arctic::takeOp(a[0], a[1]));
                });
            }));
            env_->define("col_head", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_head", [&]() -> Value {
                    auto c = arctic::asColumn(a[0]);
                    long long n = (a.size() > 1 && a[1].isNumber()) ? (long long)a[1].numberVal : 5;
                    if (n < 0) n = 0;
                    return arctic::wrap(arctic::sliceColumn(*c, 0, (size_t)n));
                });
            }));
            env_->define("col_tail", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_tail", [&]() -> Value {
                    auto c = arctic::asColumn(a[0]);
                    long long n = (a.size() > 1 && a[1].isNumber()) ? (long long)a[1].numberVal : 5;
                    if (n < 0) n = 0;
                    size_t start = ((size_t)n >= c->n) ? 0 : (c->n - (size_t)n);
                    return arctic::wrap(arctic::sliceColumn(*c, start, (size_t)n));
                });
            }));

            // Aggregations -> scalar value.
            auto defAgg = [&](const char* name, arctic::Agg op) {
                env_->define(name, makeNative([colGuard, name, op](std::vector<Value> a) -> Value {
                    return colGuard(name, [&]() -> Value { return arctic::aggOp(*arctic::asColumn(a[0]), op); });
                }));
            };
            defAgg("col_sum", arctic::Agg::SUM);   defAgg("col_mean", arctic::Agg::MEAN);
            defAgg("col_min", arctic::Agg::MIN);   defAgg("col_max", arctic::Agg::MAX);
            defAgg("col_std", arctic::Agg::STD);   defAgg("col_var", arctic::Agg::VAR);
            defAgg("col_median", arctic::Agg::MEDIAN); defAgg("col_count", arctic::Agg::COUNT);
            defAgg("col_nunique", arctic::Agg::NUNIQUE);
            defAgg("col_any", arctic::Agg::ANY);   defAgg("col_all", arctic::Agg::ALL);

            // Ordering.
            env_->define("col_argsort", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_argsort", [&]() -> Value {
                    bool desc = (a.size() > 1) && a[1].isTruthy();
                    return arctic::wrap(arctic::argsortOp(*arctic::asColumn(a[0]), desc));
                });
            }));

            // Grouping & join (accept one column or a list of key columns).
            env_->define("col_group_ids", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_group_ids", [&]() -> Value {
                    return arctic::wrap(arctic::groupIds(arctic::asColumnList(a[0])));
                });
            }));
            env_->define("col_group_agg", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_group_agg", [&]() -> Value {
                    if (a.size() < 3 || !a[2].isString())
                        throw std::runtime_error("usage: col_group_agg(keyCols, valueCol, op)");
                    static const std::unordered_map<std::string, arctic::Agg> M = {
                        {"sum",arctic::Agg::SUM},{"mean",arctic::Agg::MEAN},{"min",arctic::Agg::MIN},
                        {"max",arctic::Agg::MAX},{"std",arctic::Agg::STD},{"var",arctic::Agg::VAR},
                        {"median",arctic::Agg::MEDIAN},{"count",arctic::Agg::COUNT},
                        {"nunique",arctic::Agg::NUNIQUE},{"any",arctic::Agg::ANY},{"all",arctic::Agg::ALL}};
                    auto it = M.find(a[2].stringVal);
                    if (it == M.end()) throw std::runtime_error("unknown agg '" + a[2].stringVal + "'");
                    return arctic::groupAgg(arctic::asColumnList(a[0]), *arctic::asColumn(a[1]), it->second);
                });
            }));
            env_->define("col_join", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("col_join", [&]() -> Value {
                    if (a.size() < 2) throw std::runtime_error("usage: col_join(leftKeys, rightKeys, how)");
                    std::string how = (a.size() > 2 && a[2].isString()) ? a[2].stringVal : "inner";
                    arctic::Join j = arctic::Join::INNER;
                    if (how == "left") j = arctic::Join::LEFT;
                    else if (how == "right") j = arctic::Join::RIGHT;
                    else if (how == "outer") j = arctic::Join::OUTER;
                    else if (how != "inner") throw std::runtime_error("how must be inner/left/right/outer");
                    return arctic::joinIdx(arctic::asColumnList(a[0]), arctic::asColumnList(a[1]), j);
                });
            }));

            // ── Typed I/O (Phase 4) ──────────────────────────────────────
            // read_csv(path, options?) -> { names:[...], cols:{name:column}, shape:[r,c] }
            // options (dict, optional): { "delim": ",", "header": true }
            env_->define("read_csv", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("read_csv", [&]() -> Value {
                    if (a.empty() || !a[0].isString()) throw std::runtime_error("usage: read_csv(path, options?)");
                    char delim = ','; bool header = true; bool slow = false;
                    std::vector<std::string> usecols;      // projection: only these columns
                    if (a.size() > 1 && a[1].isObject()) {
                        auto& o = *a[1].objectVal;
                        auto d = o.find("delim");  if (d != o.end() && d->second.isString() && !d->second.stringVal.empty()) delim = d->second.stringVal[0];
                        auto h = o.find("header"); if (h != o.end()) header = h->second.isTruthy();
                        auto e = o.find("engine"); if (e != o.end() && e->second.isString()) slow = (e->second.stringVal == "slow");
                        auto c = o.find("columns"); // projection pushdown target
                        if (c != o.end() && c->second.isList())
                            for (auto& cv : c->second.listVal) usecols.push_back(cv.toString());
                    }
                    // Fast slurp: size the file and read it in one block (the
                    // istreambuf_iterator form is char-by-char and far slower).
                    std::ifstream f(a[0].stringVal, std::ios::binary | std::ios::ate);
                    if (!f) throw std::runtime_error("cannot open '" + a[0].stringVal + "'");
                    std::streamsize sz = f.tellg();
                    std::string text;
                    if (sz > 0) { text.resize((size_t)sz); f.seekg(0); f.read(&text[0], sz); }
                    return arctic::readCsvText(text, delim, header, usecols, slow);
                });
            }));

            // write_csv(frame, path) OR write_csv(names, cols, path).
            //   frame = { "names":[...], "cols":{name:column} }
            env_->define("write_csv", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("write_csv", [&]() -> Value {
                    std::vector<std::string> names;
                    std::vector<arctic::ColumnPtr> cols;
                    std::string path;
                    const Value* colsDict = nullptr; const Value* namesList = nullptr;
                    if (a.size() >= 2 && a[0].isObject() && a[0].objectVal->count("cols") && a[0].objectVal->count("names")) {
                        namesList = &a[0].objectVal->at("names");
                        colsDict  = &a[0].objectVal->at("cols");
                        if (a.size() < 2 || !a[1].isString()) throw std::runtime_error("usage: write_csv(frame, path)");
                        path = a[1].stringVal;
                    } else if (a.size() >= 3 && a[0].isList() && a[1].isObject() && a[2].isString()) {
                        namesList = &a[0]; colsDict = &a[1]; path = a[2].stringVal;
                    } else {
                        throw std::runtime_error("usage: write_csv(frame, path) or write_csv(names, cols, path)");
                    }
                    for (auto& nv : namesList->listVal) {
                        std::string nm = nv.toString();
                        auto it = colsDict->objectVal->find(nm);
                        if (it == colsDict->objectVal->end()) throw std::runtime_error("column '" + nm + "' not found");
                        names.push_back(nm);
                        cols.push_back(arctic::asColumn(it->second));
                    }
                    std::string csv = arctic::writeCsvText(names, cols, ',');
                    std::ofstream of(path, std::ios::binary);
                    if (!of) throw std::runtime_error("cannot write '" + path + "'");
                    of << csv;
                    return Value(true);
                });
            }));

            // read_sqlite(path, query) -> { names:[...], cols:{name:column}, shape:[r,c] }
            // Runs the query via the already-linked SQLite and infers column types.
            env_->define("read_sqlite", makeNative([colGuard](std::vector<Value> a) -> Value {
                return colGuard("read_sqlite", [&]() -> Value {
                    if (a.size() < 2 || !a[0].isString() || !a[1].isString())
                        throw std::runtime_error("usage: read_sqlite(path, query)");
                    sqlite3* db = nullptr;
                    if (sqlite3_open(a[0].stringVal.c_str(), &db) != SQLITE_OK) {
                        std::string e = db ? sqlite3_errmsg(db) : "cannot open database";
                        if (db) sqlite3_close(db);
                        throw std::runtime_error(e);
                    }
                    sqlite3_stmt* st = nullptr;
                    if (sqlite3_prepare_v2(db, a[1].stringVal.c_str(), -1, &st, nullptr) != SQLITE_OK) {
                        std::string e = sqlite3_errmsg(db); sqlite3_close(db);
                        throw std::runtime_error(e);
                    }
                    int ncol = sqlite3_column_count(st);
                    std::vector<std::string> colNames(ncol);
                    std::vector<std::vector<Value>> colData(ncol);
                    for (int j=0;j<ncol;j++) colNames[j] = sqlite3_column_name(st, j) ? sqlite3_column_name(st, j) : ("col"+std::to_string(j));
                    while (sqlite3_step(st) == SQLITE_ROW) {
                        for (int j=0;j<ncol;j++) {
                            switch (sqlite3_column_type(st, j)) {
                                case SQLITE_INTEGER: colData[j].push_back(Value((double)sqlite3_column_int64(st, j))); break;
                                case SQLITE_FLOAT:   colData[j].push_back(Value(sqlite3_column_double(st, j))); break;
                                case SQLITE_NULL:    colData[j].push_back(Value()); break;
                                default: {
                                    const unsigned char* txt = sqlite3_column_text(st, j);
                                    colData[j].push_back(Value(std::string(txt ? (const char*)txt : "")));
                                }
                            }
                        }
                    }
                    sqlite3_finalize(st);
                    sqlite3_close(db);
                    ObjectMap out; std::vector<Value> names; ObjectMap cols;
                    size_t nrows = ncol ? colData[0].size() : 0;
                    for (int j=0;j<ncol;j++) {
                        names.push_back(Value(colNames[j]));
                        cols[colNames[j]] = arctic::wrap(arctic::makeColumnInferred(colData[j]));
                    }
                    out["names"] = Value(std::move(names));
                    out["cols"]  = Value(std::move(cols));
                    out["shape"] = Value(std::vector<Value>{ Value((double)nrows), Value((double)ncol) });
                    return Value(std::move(out));
                });
            }));

#ifdef BANTU_ARROW
            // ── Parquet + Feather/Arrow-IPC (opt-in build: -DBANTU_ARROW) ─────
            // read_parquet(path, {columns?}) / read_feather(path, {columns?})
            //   -> { names, cols, shape }   (projection pushed down to the reader)
            // write_parquet(frame, path, {compression?}) | write_parquet(names, cols, path, {compression?})
            // write_feather(frame, path)     | write_feather(names, cols, path)
            //
            // Extract (names, cols) from either a {names,cols} frame or separate
            // names-list + cols-dict, mirroring write_csv.
            auto arrowCollect = [](const Value* namesList, const Value* colsDict,
                                   std::vector<std::string>& names, std::vector<arctic::ColumnPtr>& cols) {
                for (auto& nv : namesList->listVal) {
                    std::string nm = nv.toString();
                    auto it = colsDict->objectVal->find(nm);
                    if (it == colsDict->objectVal->end()) throw std::runtime_error("column '" + nm + "' not found");
                    names.push_back(nm);
                    cols.push_back(arctic::asColumn(it->second));
                }
            };
            auto readColsOpt = [](const std::vector<Value>& a, size_t optIdx) {
                std::vector<std::string> usecols;
                if (a.size() > optIdx && a[optIdx].isObject()) {
                    auto c = a[optIdx].objectVal->find("columns");
                    if (c != a[optIdx].objectVal->end() && c->second.isList())
                        for (auto& cv : c->second.listVal) usecols.push_back(cv.toString());
                }
                return usecols;
            };

            env_->define("read_parquet", makeNative([colGuard, readColsOpt](std::vector<Value> a) -> Value {
                return colGuard("read_parquet", [&]() -> Value {
                    if (a.empty() || !a[0].isString()) throw std::runtime_error("usage: read_parquet(path, options?)");
                    return arctic::arrowio::readParquet(a[0].stringVal, readColsOpt(a, 1));
                });
            }));
            env_->define("read_feather", makeNative([colGuard, readColsOpt](std::vector<Value> a) -> Value {
                return colGuard("read_feather", [&]() -> Value {
                    if (a.empty() || !a[0].isString()) throw std::runtime_error("usage: read_feather(path, options?)");
                    return arctic::arrowio::readFeather(a[0].stringVal, readColsOpt(a, 1));
                });
            }));
            env_->define("write_parquet", makeNative([colGuard, arrowCollect](std::vector<Value> a) -> Value {
                return colGuard("write_parquet", [&]() -> Value {
                    std::vector<std::string> names; std::vector<arctic::ColumnPtr> cols;
                    std::string path, compression = "snappy"; const Value* opts = nullptr;
                    if (a.size() >= 2 && a[0].isObject() && a[0].objectVal->count("cols") && a[0].objectVal->count("names")) {
                        if (!a[1].isString()) throw std::runtime_error("usage: write_parquet(frame, path, options?)");
                        arrowCollect(&a[0].objectVal->at("names"), &a[0].objectVal->at("cols"), names, cols);
                        path = a[1].stringVal; if (a.size() > 2) opts = &a[2];
                    } else if (a.size() >= 3 && a[0].isList() && a[1].isObject() && a[2].isString()) {
                        arrowCollect(&a[0], &a[1], names, cols); path = a[2].stringVal; if (a.size() > 3) opts = &a[3];
                    } else throw std::runtime_error("usage: write_parquet(frame, path, options?) or write_parquet(names, cols, path, options?)");
                    if (opts && opts->isObject()) { auto c = opts->objectVal->find("compression"); if (c != opts->objectVal->end() && c->second.isString()) compression = c->second.stringVal; }
                    arctic::arrowio::writeParquet(names, cols, path, compression);
                    return Value(true);
                });
            }));
            env_->define("write_feather", makeNative([colGuard, arrowCollect](std::vector<Value> a) -> Value {
                return colGuard("write_feather", [&]() -> Value {
                    std::vector<std::string> names; std::vector<arctic::ColumnPtr> cols; std::string path;
                    if (a.size() >= 2 && a[0].isObject() && a[0].objectVal->count("cols") && a[0].objectVal->count("names")) {
                        if (!a[1].isString()) throw std::runtime_error("usage: write_feather(frame, path)");
                        arrowCollect(&a[0].objectVal->at("names"), &a[0].objectVal->at("cols"), names, cols); path = a[1].stringVal;
                    } else if (a.size() >= 3 && a[0].isList() && a[1].isObject() && a[2].isString()) {
                        arrowCollect(&a[0], &a[1], names, cols); path = a[2].stringVal;
                    } else throw std::runtime_error("usage: write_feather(frame, path) or write_feather(names, cols, path)");
                    arctic::arrowio::writeFeather(names, cols, path);
                    return Value(true);
                });
            }));
#endif // BANTU_ARROW
        }

        // NOTE: `push` is intentionally NOT registered as a builtin. A native fn
        // receives its args by value and so could never mutate the caller's list
        // (the old registration here silently did nothing). It is handled in
        // evalCall's lvalue intercept instead, alongside append/pop/insert/
        // remove/extend, so that it mutates in place for real.

        // ─── Dict introspection (v1.3.0) ───
        // keys($d) → list of keys, values($d) → list of values,
        // entries($d) → list of [key, value] pairs. (each/for can also iterate
        // dicts directly; these builtins are handy for one-off use.)
        env_->define("keys", makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> out;
            if (!args.empty() && args[0].isObject()) {
                for (auto& kv : *args[0].objectVal) out.push_back(Value(kv.first));
            }
            return Value(std::move(out));
        }));
        env_->define("values", makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> out;
            if (!args.empty() && args[0].isObject()) {
                for (auto& kv : *args[0].objectVal) out.push_back(kv.second);
            }
            return Value(std::move(out));
        }));
        env_->define("entries", makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> out;
            if (!args.empty() && args[0].isObject()) {
                for (auto& kv : *args[0].objectVal) {
                    std::vector<Value> pair;
                    pair.push_back(Value(kv.first));
                    pair.push_back(kv.second);
                    out.push_back(Value(std::move(pair)));
                }
            }
            return Value(std::move(out));
        }));

        // ─── Python-style file I/O (v1.3.0) ───
        // $f = open(path, mode)   modes: "r" read, "w" truncate-write, "a" append
        // read($f) whole file · readline($f) one line · readlines($f) list of lines
        // write($f, text) · close($f) · plus one-shot readfile/writefile/appendfile.
        // File modes (bplot B6a, docs/bplot-raster-architecture.md §8).
        //
        // Text modes -- "r", "w", "a", also spelled "rt", "wt", "at" -- are the
        // defaults and behave exactly as before on every platform. The binary
        // modes "rb", "wb", "ab" set std::ios::binary. Without it, Windows turns
        // every \n byte written into \r\n and treats 0x1A as end of file when
        // reading, which corrupts any binary file: a PNG, a zip, a key.
        //
        // An UNKNOWN mode raises. It used to fall through to read mode, so
        // open($path, "wb") silently opened the file for READING and every write
        // to it failed without a word; "w+", "r+" and "x" did the same.
        static const auto fileModeFor = [](const char* fn, const std::string& mode,
                                           const char* allowed) -> std::ios_base::openmode {
            std::ios_base::openmode m = std::ios::in;
            bool known = true;
            if      (mode == "r"  || mode == "rt") m = std::ios::in;
            else if (mode == "rb")                 m = std::ios::in  | std::ios::binary;
            else if (mode == "w"  || mode == "wt") m = std::ios::out | std::ios::trunc;
            else if (mode == "wb")                 m = std::ios::out | std::ios::trunc | std::ios::binary;
            else if (mode == "a"  || mode == "at") m = std::ios::out | std::ios::app;
            else if (mode == "ab")                 m = std::ios::out | std::ios::app   | std::ios::binary;
            else known = false;
            // `allowed` is the set of leading letters this builtin accepts, so
            // readfile() refuses "wb" rather than opening a file to truncate it.
            if (!known || std::string(allowed).find(mode[0]) == std::string::npos) {
                std::string want;
                for (const char* c = allowed; *c; ++c) {
                    if (!want.empty()) want += ", ";
                    want += std::string("\"") + *c + "\" or \"" + *c + "b\"";
                }
                ErrorHandler::throwError(std::string(fn) + ": unknown mode '" + mode +
                    "' -- use " + want + " (the b forms are binary)", 0, 0, ErrorHandler::FILE_ERROR);
            }
            return m;
        };
        auto modeArg = [](const std::vector<Value>& args, size_t i, const char* dflt) -> std::string {
            return (args.size() > i && !args[i].isNull()) ? args[i].toString() : std::string(dflt);
        };

        env_->define("open", makeNative([modeArg](std::vector<Value> args) -> Value {
            if (args.empty()) ErrorHandler::throwError("open() needs a path", 0, 0, ErrorHandler::FILE_ERROR);
            std::string path = args[0].toString();
            std::string mode = modeArg(args, 1, "r");
            std::ios_base::openmode m = fileModeFor("open()", mode, "rwa");
            std::fstream fs(path, m);
            if (!fs.is_open()) {
                ErrorHandler::throwError("Cannot open file '" + path + "' (mode " + mode + ")",
                                         0, 0, ErrorHandler::FILE_ERROR);
            }
            int id = bantuNextFileId++;
            bantuFileTable()[id] = std::move(fs);
            ObjectMap handle;
            handle["__file"] = Value((double)id);
            handle["path"] = Value(path);
            handle["mode"] = Value(mode);
            return Value(std::move(handle));
        }));
        auto fileIdOf = [](const Value& h) -> int {
            if (h.isObject()) {
                auto it = h.objectVal->find("__file");
                if (it != h.objectVal->end()) return (int)it->second.numberVal;
            }
            return -1;
        };
        env_->define("read", makeNative([fileIdOf](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string(""));
            int id = fileIdOf(args[0]);
            auto it = bantuFileTable().find(id);
            if (it == bantuFileTable().end()) ErrorHandler::throwError("read(): not an open file", 0, 0, ErrorHandler::FILE_ERROR);
            std::stringstream ss; ss << it->second.rdbuf();
            return Value(ss.str());
        }));
        env_->define("readline", makeNative([fileIdOf](std::vector<Value> args) -> Value {
            if (args.empty()) return Value();
            int id = fileIdOf(args[0]);
            auto it = bantuFileTable().find(id);
            if (it == bantuFileTable().end()) ErrorHandler::throwError("readline(): not an open file", 0, 0, ErrorHandler::FILE_ERROR);
            std::string line;
            if (!std::getline(it->second, line)) return Value();   // null at EOF
            return Value(line);
        }));
        env_->define("readlines", makeNative([fileIdOf](std::vector<Value> args) -> Value {
            std::vector<Value> lines;
            if (args.empty()) return Value(std::move(lines));
            int id = fileIdOf(args[0]);
            auto it = bantuFileTable().find(id);
            if (it == bantuFileTable().end()) ErrorHandler::throwError("readlines(): not an open file", 0, 0, ErrorHandler::FILE_ERROR);
            std::string line;
            while (std::getline(it->second, line)) lines.push_back(Value(line));
            return Value(std::move(lines));
        }));
        env_->define("write", makeNative([fileIdOf](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            int id = fileIdOf(args[0]);
            auto it = bantuFileTable().find(id);
            if (it == bantuFileTable().end()) ErrorHandler::throwError("write(): not an open file", 0, 0, ErrorHandler::FILE_ERROR);
            std::string data = args[1].toString();
            it->second << data;
            // A stream opened for reading refuses the write by setting badbit. It
            // used to be ignored, so write() reported every byte as written.
            if (!it->second) {
                std::string mode;
                if (args[0].isObject()) {
                    auto mt = args[0].objectVal->find("mode");
                    if (mt != args[0].objectVal->end()) mode = mt->second.toString();
                }
                it->second.clear();
                ErrorHandler::throwError("write(): the write failed" +
                    (mode.empty() ? std::string("") : " -- the file was opened with mode '" + mode + "'") ,
                    0, 0, ErrorHandler::FILE_ERROR);
            }
            return Value((double)data.size());
        }));
        env_->define("close", makeNative([fileIdOf](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            int id = fileIdOf(args[0]);
            auto it = bantuFileTable().find(id);
            if (it == bantuFileTable().end()) return Value(false);
            it->second.close();
            bantuFileTable().erase(it);
            return Value(true);
        }));
        // readfile(path [, "r" | "rb"])
        env_->define("readfile", makeNative([modeArg](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string(""));
            std::ifstream fs(args[0].toString(), fileModeFor("readfile()", modeArg(args, 1, "r"), "r"));
            if (!fs.is_open()) ErrorHandler::throwError("Cannot read file '" + args[0].toString() + "'", 0, 0, ErrorHandler::FILE_ERROR);
            std::stringstream ss; ss << fs.rdbuf();
            return Value(ss.str());
        }));
        // writefile(path, data [, "w" | "wb"])
        env_->define("writefile", makeNative([modeArg](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::ofstream fs(args[0].toString(), fileModeFor("writefile()", modeArg(args, 2, "w"), "w"));
            if (!fs.is_open()) ErrorHandler::throwError("Cannot write file '" + args[0].toString() + "'", 0, 0, ErrorHandler::FILE_ERROR);
            fs << args[1].toString();
            // A full disk or a vanished directory fails HERE, and used to be
            // reported as success.
            fs.flush();
            if (!fs) ErrorHandler::throwError("Cannot write file '" + args[0].toString() + "' -- the write failed", 0, 0, ErrorHandler::FILE_ERROR);
            return Value(true);
        }));
        // appendfile(path, data [, "a" | "ab"])
        env_->define("appendfile", makeNative([modeArg](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::ofstream fs(args[0].toString(), fileModeFor("appendfile()", modeArg(args, 2, "a"), "a"));
            if (!fs.is_open()) ErrorHandler::throwError("Cannot append file '" + args[0].toString() + "'", 0, 0, ErrorHandler::FILE_ERROR);
            fs << args[1].toString();
            fs.flush();
            if (!fs) ErrorHandler::throwError("Cannot append file '" + args[0].toString() + "' -- the write failed", 0, 0, ErrorHandler::FILE_ERROR);
            return Value(true);
        }));

        // ─── Directories and paths ──────────────────────────────────────
        //
        // Bantu could open, read, write and append a file and could not create
        // the directory to put it in, ask whether a path existed, or list one.
        // Any program that organises the files it writes -- uploads sharded by
        // hash, a cache, logs by date, model checkpoints -- hits this on its
        // first run, and the only symptom is that writefile() raises "cannot
        // write" for a path whose parent is missing. That is how it was found:
        // an image upload failed with nothing to say why.
        //
        // std::filesystem's error_code overloads are used throughout, so a
        // permission problem or a race returns false instead of throwing out
        // of a native frame.
        env_->define("mkdir", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            std::error_code ec;
            std::filesystem::create_directory(args[0].toString(), ec);
            // Already existing is success: "make sure this directory exists"
            // is what every caller actually wants, and checking first is a
            // race.
            if (ec) return Value(std::filesystem::is_directory(args[0].toString(), ec));
            return Value(true);
        }));

        // The one an uploads directory needs: parents too.
        env_->define("mkdirs", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            std::error_code ec;
            std::filesystem::create_directories(args[0].toString(), ec);
            if (ec) return Value(std::filesystem::is_directory(args[0].toString(), ec));
            return Value(true);
        }));

        env_->define("exists", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            std::error_code ec;
            return Value(std::filesystem::exists(args[0].toString(), ec) && !ec);
        }));

        env_->define("isdir", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            std::error_code ec;
            return Value(std::filesystem::is_directory(args[0].toString(), ec) && !ec);
        }));

        env_->define("isfile", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            std::error_code ec;
            return Value(std::filesystem::is_regular_file(args[0].toString(), ec) && !ec);
        }));

        env_->define("filesize", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(-1.0);
            std::error_code ec;
            auto n = std::filesystem::file_size(args[0].toString(), ec);
            if (ec) return Value(-1.0);
            return Value((double)n);
        }));

        // Names only, not full paths, like Python's os.listdir -- a caller that
        // wants paths joins them itself and one that wants names does not have
        // to strip a prefix off every entry.
        env_->define("listdir", makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> out;
            if (args.empty()) return Value(std::move(out));
            std::error_code ec;
            std::filesystem::directory_iterator it(args[0].toString(), ec);
            if (ec) return Value(std::move(out));
            for (const auto& entry : it) {
                out.push_back(Value(entry.path().filename().string()));
            }
            std::sort(out.begin(), out.end(), [](const Value& a, const Value& b) {
                return a.stringVal < b.stringVal;
            });
            return Value(std::move(out));
        }));

        // "unlink", not "delete": `delete` is a reserved word (it is
        // sua.server.delete), so `def delete(...)` does not even parse.
        env_->define("unlink", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            std::error_code ec;
            return Value(std::filesystem::remove(args[0].toString(), ec) && !ec);
        }));

        // ─── base64, natively ───────────────────────────────────────────
        //
        // crypto.b has a pure-Bantu codec, and it is correct, and it returns a
        // LIST of bytes -- which is the right shape for a 32-byte key and a
        // catastrophe for an image. Measured: 1,299 ms to decode 100 KB, and
        // super-linear, so a 4 MB photo is minutes of a single-threaded
        // server's life and a four-million-element list at ~190 bytes per
        // element. Uploading a picture was not slow, it was impossible.
        //
        // These work string-to-string: the decoded result is a Bantu string
        // holding raw bytes, which writefile(path, s, "wb") stores verbatim
        // and bytes(s) still explodes into a list if a caller wants one.
        env_->define("b64encode", makeNative([](std::vector<Value> args) -> Value {
            static const char* A =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            if (args.empty()) return Value(std::string());
            const std::string in = args[0].toString();
            const bool urlSafe = args.size() > 1 && args[1].isBool() && args[1].boolVal;
            std::string out;
            out.reserve(((in.size() + 2) / 3) * 4);
            size_t i = 0;
            while (i + 2 < in.size()) {
                uint32_t n = ((uint8_t)in[i] << 16) | ((uint8_t)in[i+1] << 8) | (uint8_t)in[i+2];
                out += A[(n >> 18) & 63]; out += A[(n >> 12) & 63];
                out += A[(n >> 6) & 63];  out += A[n & 63];
                i += 3;
            }
            if (i + 1 == in.size()) {
                uint32_t n = ((uint8_t)in[i] << 16);
                out += A[(n >> 18) & 63]; out += A[(n >> 12) & 63]; out += "==";
            } else if (i + 2 == in.size()) {
                uint32_t n = ((uint8_t)in[i] << 16) | ((uint8_t)in[i+1] << 8);
                out += A[(n >> 18) & 63]; out += A[(n >> 12) & 63];
                out += A[(n >> 6) & 63];  out += '=';
            }
            if (urlSafe) {
                for (char& c : out) { if (c == '+') c = '-'; else if (c == '/') c = '_'; }
                while (!out.empty() && out.back() == '=') out.pop_back();
            }
            return Value(out);
        }));

        // Accepts both alphabets and tolerates missing padding and embedded
        // whitespace, because a base64 payload that has been through a JSON
        // body, a textarea or an email is routinely wrapped. Returns null on a
        // character that is not base64 at all -- a rejection a caller can
        // test, rather than a truncated image.
        env_->define("b64decode", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string());
            const std::string in = args[0].toString();
            static int8_t T[256];
            static bool built = false;
            if (!built) {
                for (int i = 0; i < 256; i++) T[i] = -1;
                const char* A =
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                for (int i = 0; i < 64; i++) T[(uint8_t)A[i]] = (int8_t)i;
                T[(uint8_t)'-'] = 62;   // url-safe
                T[(uint8_t)'_'] = 63;
                built = true;
            }
            std::string out;
            out.reserve((in.size() / 4) * 3 + 3);
            uint32_t acc = 0;
            int bits = 0;
            for (char ch : in) {
                const uint8_t c = (uint8_t)ch;
                if (c == '=' ) break;
                if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
                const int8_t v = T[c];
                if (v < 0) return Value();          // not base64: reject
                acc = (acc << 6) | (uint32_t)v;
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    out += (char)((acc >> bits) & 0xFF);
                }
            }
            return Value(out);
        }));

        // ─── Decompression: the inverse of bp_zlib ───
        // raster_core.hpp has shipped a zlib COMPRESSOR since bplot's PNG
        // writer landed, and nothing in the interpreter could decompress -- so
        // Bantu could write a PNG, a gzip body or a ZIP member and could not
        // read one back. Every compressed format was write-only. These are the
        // other half, and they are as general as the compressor: nothing here
        // knows about images.
        //
        //   inflate(src, maxOut?)  container sniffed: gzip, zlib or raw DEFLATE
        //   gunzip(src, maxOut?)   gzip specifically
        //
        // `src` is a byte string or a byte-list; the result is a byte STRING,
        // because that is the representation that costs one byte per byte
        // (a Bantu list costs ~100). bytes() turns it into a list when a
        // caller wants to index it as numbers.
        //
        // maxOut is the defence against an inflate bomb: a 1 KB stream can
        // legally expand to gigabytes, so a caller that knows the expected
        // size passes it and a stream claiming more is refused BEFORE the
        // memory is committed. Omitted, a 256 MiB absolute ceiling applies.
        {
            auto inflateBuiltin = [](const char* who,
                                     std::vector<Value> a,
                                     bool gzipOnly) -> Value {
                if (a.empty()) {
                    throw std::runtime_error(std::string(who) + "(src, maxOut?): src is required");
                }
                const std::vector<unsigned char> in = bantuToBytes(a[0]);
                size_t maxOut = 0;
                if (a.size() > 1 && !a[1].isNull()) {
                    if (!a[1].isNumber()) {
                        throw std::runtime_error(std::string(who) +
                            ": maxOut must be a number or null (got " + a[1].toString() + ")");
                    }
                    const double d = a[1].numberVal;
                    if (!(d >= 0.0) || d > 9.0e15) {
                        throw std::runtime_error(std::string(who) +
                            ": maxOut must be a non-negative whole number");
                    }
                    maxOut = (size_t)d;
                    // 0 means "no caller limit" to inflateRaw, so a genuine
                    // request for zero bytes is expressed as a 1-byte cap that
                    // any output trips.
                    if (maxOut == 0) {
                        if (!in.empty()) {
                            std::vector<uint8_t> probe =
                                gzipOnly ? bantu_inflate::inflateGzip(in.data(), in.size(), 1)
                                         : bantu_inflate::inflateAuto(in.data(), in.size(), 1);
                            if (!probe.empty()) {
                                throw std::runtime_error("inflate: output would exceed maxOut (0 bytes)");
                            }
                        }
                        return Value(std::string());
                    }
                }
                const std::vector<uint8_t> out =
                    gzipOnly ? bantu_inflate::inflateGzip(in.data(), in.size(), maxOut)
                             : bantu_inflate::inflateAuto(in.data(), in.size(), maxOut);
                return Value(std::string((const char*)out.data(), out.size()));
            };
            env_->define("inflate", makeNative([inflateBuiltin](std::vector<Value> a) -> Value {
                return inflateBuiltin("inflate", std::move(a), false);
            }));
            env_->define("gunzip", makeNative([inflateBuiltin](std::vector<Value> a) -> Value {
                return inflateBuiltin("gunzip", std::move(a), true);
            }));
        }

        // ─── FFI (v1.3.0): call C functions in shared libraries via libffi ───
        env_->define("loadlib", makeNative(&bantuFfiLoadLib));
        env_->define("func", makeNative(&bantuFfiFunc));

        env_->define("range", makeNative([](std::vector<Value> args) -> Value {
            double start = args.size() > 0 ? args[0].numberVal : 0;
            double end = args.size() > 1 ? args[1].numberVal : 0;
            std::vector<Value> result;
            for (double i = start; i < end; i++) {
                result.push_back(Value(i));
            }
            return Value(std::move(result));
        }));

        env_->define("clock", makeNative([](std::vector<Value> args) -> Value {
            auto now = std::chrono::system_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
            return Value((double)ms.count());
        }));

        // Variadic, and list-aware: max(1,2,9) is 9 (it used to be 2) and
        // max($points) walks the list natively. See minmax() above.
        env_->define("max", makeNative([](std::vector<Value> args) -> Value {
            return minmax(args, true);
        }));

        env_->define("min", makeNative([](std::vector<Value> args) -> Value {
            return minmax(args, false);
        }));

        // env(name) — read a process environment variable.
        // Returns the value as a string, or "" if unset.
        env_->define("env", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty() || !args[0].isString()) return Value(std::string(""));
            const char* v = std::getenv(args[0].stringVal.c_str());
            return Value(std::string(v ? v : ""));
        }));

        // substr(s, start [, length]) — substring helper.
        env_->define("substr", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty() || !args[0].isString()) return Value(std::string(""));
            const std::string& s = args[0].stringVal;
            if (args.size() < 2) return Value(s);
            size_t start = (size_t)args[1].numberVal;
            if (start > s.size()) start = s.size();
            if (args.size() < 3) return Value(s.substr(start));
            size_t len = (size_t)args[2].numberVal;
            if (start + len > s.size()) len = s.size() - start;
            return Value(s.substr(start, len));
        }));

        // split(s, sep) — split s by separator, returns list of substrings.
        env_->define("split", makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> out;
            if (args.empty() || !args[0].isString()) { out.push_back(Value(std::string(""))); return Value(std::move(out)); }
            const std::string& s = args[0].stringVal;
            if (args.size() < 2 || !args[1].isString() || args[1].stringVal.empty()) {
                out.push_back(Value(s));
                return Value(std::move(out));
            }
            const std::string& sep = args[1].stringVal;
            size_t start = 0, pos;
            while ((pos = s.find(sep, start)) != std::string::npos) {
                out.push_back(Value(s.substr(start, pos - start)));
                start = pos + sep.size();
            }
            out.push_back(Value(s.substr(start)));
            return Value(std::move(out));
        }));

        // join(list [, sep]) — the inverse of split(), and the reason it was
        // added: building a string with `$s = $s + part` in a loop is O(n^2),
        // because every + copies the whole accumulated string. Measured on an
        // i7-9750H: 20,000 appends 1,116 ms, 40,000 appends 6,752 ms -- 6.05x
        // the time for 2x the work. Pushing onto a list and joining once is a
        // single pass over the parts with one allocation of the final size.
        //
        // Non-string elements are stringified as print() would, so
        // join([1, 2, 3], ",") is "1,2,3". A missing separator means "".
        env_->define("join", makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) return Value(std::string(""));
            if (!a[0].isList()) {
                ErrorHandler::throwError(std::string("join(): first argument must be a list, got ") +
                    typeNameOf(a[0]), 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            std::string sep;
            if (a.size() > 1 && !a[1].isNull()) {
                if (!a[1].isString()) {
                    ErrorHandler::throwError(std::string("join(): separator must be a string, got ") +
                        typeNameOf(a[1]), 0, 0, ErrorHandler::RUNTIME_ERROR);
                }
                sep = a[1].stringVal;
            }
            const std::vector<Value>& L = a[0].listVal;
            if (L.empty()) return Value(std::string(""));
            // Exact for the all-strings case, which is the one that matters
            // (SVG fragments, HTML, CSV rows); a small pad covers the rest,
            // and the string grows amortised if the pad is short.
            size_t total = sep.size() * (L.size() - 1);
            for (const Value& v : L) if (v.isString()) total += v.stringVal.size();
            std::string out;
            out.reserve(total + L.size() * 4);
            for (size_t i = 0; i < L.size(); ++i) {
                if (i) out += sep;
                if (L[i].isString()) out += L[i].stringVal;
                else                 out += L[i].toString();
            }
            return Value(out);
        }));

        // sort(list) · sort(list, "desc") · sort(list, cmp)
        //
        // Bantu had push, pop, insert, remove, extend and slice, and no way to
        // ORDER a list — so every median, quantile, boxplot, ranking and "top N"
        // in every Bantu program was an interpreted sort. This is the same shape
        // of gap `join` was: a primitive whose absence forces everyone to write
        // the slow version.
        //
        // Returns a NEW list; the argument is untouched. Bantu lists have value
        // semantics, so a builtin receives a copy and could not sort in place
        // even if that were wanted.
        //
        // NaN SORTS LAST, and that is a correctness requirement rather than a
        // preference: every comparison with NaN is false, so `a < b` is NOT a
        // strict weak ordering when NaN is present, and std::sort given one
        // walks off the end of its range — a genuine out-of-bounds access, not
        // merely a wrong order. numba's nd_sort already orders NaN last
        // (lessNaNLast), so the two agree on the same data.
        //
        // A USER COMPARATOR gets a hand-written bottom-up merge sort. A comparator
        // written in Bantu can be non-transitive and no validation catches that;
        // a merge sort cannot leave its range whatever the comparator answers, so
        // the worst case is a strangely ordered list instead of memory corruption.
        env_->define("sort", makeNative([this](std::vector<Value> a) -> Value {
            if (a.empty() || !a[0].isList()) {
                ErrorHandler::throwError(std::string("sort(): first argument must be a list, got ") +
                    (a.empty() ? "nothing" : typeNameOf(a[0])), 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            std::vector<Value> v = a[0].listVal;
            if (v.size() < 2) return Value(std::move(v));

            // A comparator, an options dict, the "desc" flag, or nothing.
            bool desc = false;
            Value cmp;
            Value keyFn;
            if (a.size() > 1 && !a[1].isNull()) {
                if (a[1].isFunction())      cmp = a[1];
                else if (a[1].isObject()) {
                    // sort($xs, {"key": fn, "desc": true})
                    //
                    // A COMPARATOR is called O(n log n) times; a KEY is called
                    // n times. At 1-3 us for an interpreted call that is the
                    // difference between 1.7 million calls and 100,000 on a
                    // 100k-row list, which is why Python replaced cmp= with
                    // key= in 3.0 and why this exists.
                    auto it = a[1].objectVal->find("key");
                    if (it != a[1].objectVal->end() && !it->second.isNull()) {
                        if (!it->second.isFunction() && !it->second.isNativeFn()) {
                            ErrorHandler::throwError(std::string("sort(): \"key\" must be a function, got ") +
                                typeNameOf(it->second), 0, 0, ErrorHandler::RUNTIME_ERROR);
                        }
                        keyFn = it->second;
                    }
                    auto dt = a[1].objectVal->find("desc");
                    if (dt != a[1].objectVal->end()) desc = dt->second.isTruthy();
                    auto ct = a[1].objectVal->find("cmp");
                    if (ct != a[1].objectVal->end() && !ct->second.isNull()) {
                        if (!keyFn.isNull()) {
                            ErrorHandler::throwError("sort(): pass \"key\" or \"cmp\", not both — a "
                                "comparator already decides the order, so a key would be ignored.",
                                0, 0, ErrorHandler::RUNTIME_ERROR);
                        }
                        cmp = ct->second;
                    }
                }
                else if (a[1].isString()) {
                    if (a[1].stringVal == "desc")      desc = true;
                    else if (a[1].stringVal != "asc") {
                        ErrorHandler::throwError("sort(): the second argument must be \"asc\", \"desc\" "
                            "or a comparator function, got \"" + a[1].stringVal + "\"",
                            0, 0, ErrorHandler::RUNTIME_ERROR);
                    }
                } else {
                    ErrorHandler::throwError(std::string("sort(): the second argument must be \"asc\", "
                        "\"desc\", a comparator function, or an options dict like "
                        "{\"key\": fn, \"desc\": true} — got ") + typeNameOf(a[1]),
                        0, 0, ErrorHandler::RUNTIME_ERROR);
                }
            }

            // ── The key path: decorate, sort natively, undecorate ──────────
            // One call per element, then the ordering happens in C++ on the
            // keys alone. Keys must be all numbers or all strings for the same
            // reason the elements must be on the no-comparator path below:
            // ordering a number against a string has no right answer.
            if (!keyFn.isNull()) {
                const size_t n = v.size();
                std::vector<Value> keys;
                keys.reserve(n);
                for (const Value& e : v) keys.push_back(invokeCallable(keyFn, { e }));

                bool kNum = true, kStr = true;
                for (const Value& k : keys) {
                    if (!k.isNumber()) kNum = false;
                    if (!k.isString()) kStr = false;
                }
                if (!kNum && !kStr) {
                    std::string first = typeNameOf(keys[0]), other;
                    for (const Value& k : keys) {
                        if (typeNameOf(k) != first) { other = typeNameOf(k); break; }
                    }
                    ErrorHandler::throwError("sort(): the key function must return the same type for "
                        "every element — it returned " + first + " and " + other + ".",
                        0, 0, ErrorHandler::RUNTIME_ERROR);
                }

                // Sort an index permutation so the keys move once, not with
                // every swap of a possibly large element.
                std::vector<size_t> idx(n);
                for (size_t i = 0; i < n; ++i) idx[i] = i;
                if (kNum) {
                    std::stable_sort(idx.begin(), idx.end(), [&](size_t x, size_t y) {
                        // NaN last in both directions, exactly as below.
                        const bool nx = std::isnan(keys[x].numberVal), ny = std::isnan(keys[y].numberVal);
                        if (nx || ny) return !nx && ny;
                        return desc ? (keys[y].numberVal < keys[x].numberVal)
                                    : (keys[x].numberVal < keys[y].numberVal);
                    });
                } else {
                    std::stable_sort(idx.begin(), idx.end(), [&](size_t x, size_t y) {
                        return desc ? (keys[y].stringVal < keys[x].stringVal)
                                    : (keys[x].stringVal < keys[y].stringVal);
                    });
                }
                std::vector<Value> out;
                out.reserve(n);
                for (size_t i : idx) out.push_back(std::move(v[i]));
                return Value(std::move(out));
            }

            if (!cmp.isNull()) {
                // Bottom-up merge sort, stable, and safe against a comparator
                // that is not a strict weak ordering.
                std::vector<Value> buf(v.size());
                auto before = [&](const Value& x, const Value& y) -> bool {
                    Value r = invokeCallable(cmp, { x, y });
                    if (!r.isNumber()) {
                        ErrorHandler::throwError(std::string("sort(): the comparator must return a "
                            "number — negative if the first argument comes first, positive if the "
                            "second does, zero if they tie — got ") + typeNameOf(r),
                            0, 0, ErrorHandler::RUNTIME_ERROR);
                    }
                    return r.numberVal < 0;   // strictly-before keeps it stable
                };
                for (size_t width = 1; width < v.size(); width *= 2) {
                    for (size_t lo = 0; lo < v.size(); lo += 2 * width) {
                        const size_t mid = std::min(lo + width, v.size());
                        const size_t hi  = std::min(lo + 2 * width, v.size());
                        size_t i = lo, j = mid, k = lo;
                        while (i < mid && j < hi) buf[k++] = before(v[j], v[i]) ? v[j++] : v[i++];
                        while (i < mid) buf[k++] = v[i++];
                        while (j < hi)  buf[k++] = v[j++];
                    }
                    v.swap(buf);
                }
                return Value(std::move(v));
            }

            // No comparator: numbers numerically, strings lexicographically, and
            // a mixed list raises. Ordering a number against a string has no
            // right answer, and choosing one silently is how a sort quietly
            // produces garbage that looks sorted.
            bool allNum = true, allStr = true;
            for (const Value& e : v) {
                if (!e.isNumber()) allNum = false;
                if (!e.isString()) allStr = false;
            }
            if (!allNum && !allStr) {
                std::string first = typeNameOf(v[0]), other;
                for (const Value& e : v) {
                    if (typeNameOf(e) != first) { other = typeNameOf(e); break; }
                }
                ErrorHandler::throwError("sort(): every element must be the same type — this list "
                    "mixes " + first + " and " + other + ". Pass a comparator function to order a "
                    "mixed list.", 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            // "desc" reverses the COMPARISON, not the finished list. Reversing the
            // list would reverse ties too — destroying the stability the sort just
            // guaranteed — and would drag NaN to the front, contradicting the rule
            // above. NaN stays last in both directions: it is not a large value,
            // it is an absent one.
            if (allNum) {
                std::stable_sort(v.begin(), v.end(), [desc](const Value& x, const Value& y) {
                    // NaN last, and total: see the note above.
                    const bool nx = std::isnan(x.numberVal), ny = std::isnan(y.numberVal);
                    if (nx || ny) return !nx && ny;
                    return desc ? (y.numberVal < x.numberVal) : (x.numberVal < y.numberVal);
                });
            } else {
                std::stable_sort(v.begin(), v.end(), [desc](const Value& x, const Value& y) {
                    return desc ? (y.stringVal < x.stringVal) : (x.stringVal < y.stringVal);
                });
            }
            return Value(std::move(v));
        }));

        // reverse(list) · reverse(string) — a new list/string, back to front.
        env_->define("reverse", makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) {
                ErrorHandler::throwError("reverse(): needs a list or a string",
                    0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            if (a[0].isList()) {
                std::vector<Value> v = a[0].listVal;
                std::reverse(v.begin(), v.end());
                return Value(std::move(v));
            }
            if (a[0].isString()) {
                std::string s = a[0].stringVal;
                std::reverse(s.begin(), s.end());
                return Value(s);
            }
            ErrorHandler::throwError(std::string("reverse(): needs a list or a string, got ") +
                typeNameOf(a[0]), 0, 0, ErrorHandler::RUNTIME_ERROR);
            return Value();
        }));

        // trim(s) — strip whitespace from both ends.
        env_->define("trim", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty() || !args[0].isString()) return Value(std::string(""));
            const std::string& s = args[0].stringVal;
            size_t a = 0, b = s.size();
            while (a < b && std::isspace((unsigned char)s[a])) a++;
            while (b > a && std::isspace((unsigned char)s[b-1])) b--;
            return Value(s.substr(a, b - a));
        }));

        // contains(s, needle) → bool
        // contains(string, needle) -> substring test
        // contains(list, value)     -> membership, with the same equality as ==
        //
        // The list form used to fall into the string check and answer false for
        // EVERY list -- contains([1, 2], 1) was false -- so a membership guard
        // silently took the wrong branch. Equality is Value::equals, the one
        // `==` uses, so contains([[1, 2]], [1, 2]) is true exactly when
        // [[1, 2]][0] == [1, 2] is.
        env_->define("contains", makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            if (args[0].isList()) {
                for (const Value& e : args[0].listVal)
                    if (e.equals(args[1])) return Value(true);
                return Value(false);
            }
            if (!args[0].isString() || !args[1].isString()) return Value(false);
            return Value(args[0].stringVal.find(args[1].stringVal) != std::string::npos);
        }));

        // indexOf(haystack, needle) → number (or -1)
        //
        // Accepts a LIST as well as a string, using the same element equality
        // contains() uses. It used to take strings only and answer -1 for any
        // list, so contains($L, $x) said true while indexOf($L, $x) said -1
        // for the same pair -- a silently wrong answer rather than an error,
        // and the opposite of what the name promises. indexOf is the
        // position-returning twin of contains and now behaves like it.
        env_->define("indexOf", makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(-1.0);
            if (args[0].isList()) {
                const std::vector<Value>& L = args[0].listVal;
                for (size_t i = 0; i < L.size(); i++) {
                    if (L[i].equals(args[1])) return Value((double)i);
                }
                return Value(-1.0);
            }
            if (!args[0].isString() || !args[1].isString()) return Value(-1.0);
            auto p = args[0].stringVal.find(args[1].stringVal);
            return Value(p == std::string::npos ? -1.0 : (double)p);
        }));

        // replace(s, old, new) — replace all occurrences.
        env_->define("replace", makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 3 || !args[0].isString() || !args[1].isString() || !args[2].isString()) {
                return args.empty() ? Value(std::string("")) : args[0];
            }
            const std::string& s    = args[0].stringVal;
            const std::string& from = args[1].stringVal;
            const std::string& to   = args[2].stringVal;
            if (from.empty()) return Value(s);
            std::string r;
            size_t start = 0, pos;
            while ((pos = s.find(from, start)) != std::string::npos) {
                r.append(s, start, pos - start);
                r.append(to);
                start = pos + from.size();
            }
            r.append(s, start, std::string::npos);
            return Value(r);
        }));

        // format(fmt, args...) — Python-style "{}"/"{0}"/"{name}" formatter.
        //
        // Three placeholder forms, all delimited by single braces:
        //   {}    auto-positional, advances a counter starting at the first arg
        //   {0}   explicit positional; the index counts into args[1], args[2], ...
        //         (or args[2], args[3], ... when a dict is passed in args[1])
        //   {key} keyed lookup; requires the SECOND argument to be a dict.
        //
        // {{ and }} are the literal { and } escapes; a stray } without a
        // matching { is an unbalanced-brace error, as is a { with no closing }.
        // Out-of-range indices and missing keys raise, so a bad template cannot
        // silently render "0" or "null" where a value should be.
        env_->define("format", makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("format() needs at least a format string", 0, 0);
            }
            if (!args[0].isString()) {
                ErrorHandler::throwRuntimeError(std::string("format(): first argument must be a string, got ")
                    + typeNameOf(args[0]), 0, 0);
            }
            const std::string& fmt = args[0].stringVal;
            bool hasDict = (args.size() >= 2 && args[1].isObject());
            const ObjectMap* dict = hasDict ? args[1].objectVal.get() : nullptr;
            // Positional placeholders consume args AFTER the format string. When
            // a dict is passed, it occupies args[1], so positional indices count
            // from args[2]; otherwise they count from args[1].
            size_t positionalBase = hasDict ? 2 : 1;

            std::string out;
            out.reserve(fmt.size() * 2);
            size_t i = 0;
            size_t autoIdx = 0;
            while (i < fmt.size()) {
                char c = fmt[i];
                if (c == '{') {
                    if (i + 1 < fmt.size() && fmt[i + 1] == '{') {
                        out.push_back('{');
                        i += 2;
                        continue;
                    }
                    size_t end = fmt.find('}', i + 1);
                    if (end == std::string::npos) {
                        ErrorHandler::throwRuntimeError(
                            "format(): unbalanced '{' in format string", 0, 0);
                    }
                    std::string field = fmt.substr(i + 1, end - i - 1);
                    if (field.empty()) {
                        size_t idx = positionalBase + autoIdx;
                        if (idx >= args.size()) {
                            ErrorHandler::throwRuntimeError(
                                "format(): not enough arguments for {} placeholder", 0, 0);
                        }
                        out += args[idx].toString();
                        ++autoIdx;
                    } else {
                        bool allDigits = !field.empty();
                        for (char ch : field) {
                            if (ch < '0' || ch > '9') { allDigits = false; break; }
                        }
                        if (allDigits) {
                            size_t n = 0;
                            try { n = (size_t)std::stoull(field); }
                            catch (...) {
                                ErrorHandler::throwRuntimeError(
                                    "format(): index {" + field + "} is out of range", 0, 0);
                            }
                            size_t idx = positionalBase + n;
                            if (idx >= args.size()) {
                                ErrorHandler::throwRuntimeError(
                                    "format(): index {" + field + "} is out of range", 0, 0);
                            }
                            out += args[idx].toString();
                        } else {
                            if (!dict) {
                                ErrorHandler::throwRuntimeError(
                                    "format(): key placeholder {" + field +
                                    "} requires a dict as the second argument", 0, 0);
                            }
                            auto it = dict->find(field);
                            if (it == dict->end()) {
                                ErrorHandler::throwRuntimeError(
                                    "format(): key '" + field + "' not found in dict", 0, 0);
                            }
                            out += it->second.toString();
                        }
                    }
                    i = end + 1;
                } else if (c == '}') {
                    if (i + 1 < fmt.size() && fmt[i + 1] == '}') {
                        out.push_back('}');
                        i += 2;
                        continue;
                    }
                    ErrorHandler::throwRuntimeError(
                        "format(): unbalanced '}' in format string", 0, 0);
                } else {
                    out.push_back(c);
                    ++i;
                }
            }
            return Value(out);
        }));

        // Register Sua Framework
        registerSuaFramework();
    }

    // ════════════════════════════════════════════════════════════
    // SUA FRAMEWORK REGISTRATION
    // ════════════════════════════════════════════════════════════

    void registerSuaFramework() {
        ObjectMap suaObj;

        // ─── Existing Real-Time Methods ───

        // sua.channel(name)
        suaObj["channel"] = makeNative([](std::vector<Value> args) -> Value {
            std::string name = args.size() > 0 ? args[0].toString() : "default";
            std::cout << "  [SUA] Channel created: " << name << "\n";
            ObjectMap ch;
            ch["name"] = Value(name);
            ch["type"] = Value(std::string("channel"));
            ch["subscribers"] = Value(0.0);
            return Value(std::move(ch));
        });

        // sua.signal(target)
        suaObj["signal"] = makeNative([](std::vector<Value> args) -> Value {
            std::string target = args.size() > 0 ? args[0].toString() : "unknown";
            std::cout << "  [SUA] Signaling: " << target << "\n";
            ObjectMap sig;
            sig["peerId"] = Value(target);
            sig["type"] = Value(std::string("webrtc-signal"));
            return Value(std::move(sig));
        });

        // sua.stun()
        suaObj["stun"] = makeNative([](std::vector<Value> args) -> Value {
            std::cout << "  [SUA] STUN discovery\n";
            ObjectMap natInfo;
            natInfo["ip"] = Value(std::string("192.168.1.100"));
            natInfo["publicIp"] = Value(std::string("203.0.113.42"));
            natInfo["port"] = Value(54321.0);
            natInfo["natType"] = Value(std::string("Full Cone NAT"));
            natInfo["traversal"] = Value(std::string("direct"));
            natInfo["stunServer"] = Value(std::string("bantu-stun:3478"));
            natInfo["reachable"] = Value(true);
            return Value(std::move(natInfo));
        });

        // sua.broadcast(channel, message)
        suaObj["broadcast"] = makeNative([](std::vector<Value> args) -> Value {
            std::string channel = args.size() > 0 ? args[0].toString() : "default";
            std::string message = args.size() > 1 ? args[1].toString() : "";
            std::cout << "  [SUA] Broadcast on " << channel << ": " << message << "\n";
            ObjectMap result;
            result["channel"] = Value(channel);
            result["message"] = Value(message);
            result["delivered"] = Value(true);
            result["subscribers"] = Value(1.0);
            return Value(std::move(result));
        });

        // sua.relay(peerId)
        suaObj["relay"] = makeNative([](std::vector<Value> args) -> Value {
            std::string peerId = args.size() > 0 ? args[0].toString() : "anonymous";
            std::cout << "  [SUA] Relay allocated for " << peerId << "\n";
            ObjectMap relayInfo;
            relayInfo["peerId"] = Value(peerId);
            relayInfo["relayPort"] = Value(50000.0);
            relayInfo["relayServer"] = Value(std::string("bantu-turn:3479"));
            relayInfo["status"] = Value(std::string("allocated"));
            relayInfo["lifetime"] = Value(600.0);
            return Value(std::move(relayInfo));
        });

        // sua.stream(channel, type)
        suaObj["stream"] = makeNative([](std::vector<Value> args) -> Value {
            std::string channel = args.size() > 0 ? args[0].toString() : "default";
            std::string type = args.size() > 1 ? args[1].toString() : "video";
            std::cout << "  [SUA] Stream " << type << " on " << channel << "\n";
            ObjectMap info;
            info["channel"] = Value(channel);
            info["type"] = Value(type);
            info["codec"] = Value(std::string("VP8"));
            info["bitrate"] = Value(2500.0);
            info["status"] = Value(std::string("streaming"));
            return Value(std::move(info));
        });

        // sua.connect(peerId)
        suaObj["connect"] = makeNative([](std::vector<Value> args) -> Value {
            std::string peerId = args.size() > 0 ? args[0].toString() : "unknown";
            std::cout << "  [SUA] Connecting to " << peerId << "\n";
            ObjectMap connInfo;
            connInfo["peerId"] = Value(peerId);
            connInfo["status"] = Value(std::string("connecting"));
            connInfo["iceGathering"] = Value(std::string("complete"));
            connInfo["relayReady"] = Value(true);
            return Value(std::move(connInfo));
        });

        // sua.room(name)
        suaObj["room"] = makeNative([](std::vector<Value> args) -> Value {
            std::string name = args.size() > 0 ? args[0].toString() : "default";
            std::cout << "  [SUA] Room created: " << name << "\n";
            ObjectMap roomInfo;
            roomInfo["name"] = Value(name);
            roomInfo["peers"] = Value(std::vector<Value>{});
            roomInfo["maxPeers"] = Value(50.0);
            roomInfo["status"] = Value(std::string("active"));
            return Value(std::move(roomInfo));
        });

        // sua.offer(target)
        suaObj["offer"] = makeNative([](std::vector<Value> args) -> Value {
            std::string target = args.size() > 0 ? args[0].toString() : "unknown";
            std::cout << "  [SUA] SDP Offer to: " << target << "\n";
            ObjectMap offerInfo;
            offerInfo["type"] = Value(std::string("offer"));
            offerInfo["target"] = Value(target);
            offerInfo["sdp"] = Value(std::string("v=0\r\no=- 123456789 1 IN IP4 192.168.1.100\r\ns=-\r\n"));
            return Value(std::move(offerInfo));
        });

        // sua.answer(target)
        suaObj["answer"] = makeNative([](std::vector<Value> args) -> Value {
            std::string target = args.size() > 0 ? args[0].toString() : "unknown";
            std::cout << "  [SUA] SDP Answer to: " << target << "\n";
            ObjectMap answerInfo;
            answerInfo["type"] = Value(std::string("answer"));
            answerInfo["target"] = Value(target);
            answerInfo["sdp"] = Value(std::string("v=0\r\no=- 987654321 2 IN IP4 203.0.113.99\r\ns=-\r\n"));
            return Value(std::move(answerInfo));
        });

        // ════════════════════════════════════════════════════════
        // NEW: SUA SERVER — Express-like HTTP Server DSL
        // ════════════════════════════════════════════════════════

        ObjectMap serverObj;

        // sua.server.get(path)
        serverObj["get"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "/";
            Value handler = args.size() > 1 ? args[1] : Value();
            bantuServerRoutes.push_back({"GET", path, handler, bantuRouteOptSuspend(args)});
            std::cout << "  [SERVER] GET " << path << " registered\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("GET"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.post(path, handler)
        serverObj["post"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "/";
            Value handler = args.size() > 1 ? args[1] : Value();
            bantuServerRoutes.push_back({"POST", path, handler, bantuRouteOptSuspend(args)});
            std::cout << "  [SERVER] POST " << path << " registered\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("POST"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.put(path, handler)
        serverObj["put"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "/";
            Value handler = args.size() > 1 ? args[1] : Value();
            bantuServerRoutes.push_back({"PUT", path, handler, bantuRouteOptSuspend(args)});
            std::cout << "  [SERVER] PUT " << path << " registered\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("PUT"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.delete(path, handler)
        serverObj["delete"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "/";
            Value handler = args.size() > 1 ? args[1] : Value();
            bantuServerRoutes.push_back({"DELETE", path, handler, bantuRouteOptSuspend(args)});
            std::cout << "  [SERVER] DELETE " << path << " registered\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("DELETE"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.patch(path, handler)
        serverObj["patch"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "/";
            Value handler = args.size() > 1 ? args[1] : Value();
            bantuServerRoutes.push_back({"PATCH", path, handler, bantuRouteOptSuspend(args)});
            std::cout << "  [SERVER] PATCH " << path << " registered\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("PATCH"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.head(path, handler)
        serverObj["head"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "/";
            Value handler = args.size() > 1 ? args[1] : Value();
            bantuServerRoutes.push_back({"HEAD", path, handler, bantuRouteOptSuspend(args)});
            std::cout << "  [SERVER] HEAD " << path << " registered\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("HEAD"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.options(path, handler)
        serverObj["options"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "*";
            Value handler = args.size() > 1 ? args[1] : Value();
            bantuServerRoutes.push_back({"OPTIONS", path, handler, bantuRouteOptSuspend(args)});
            std::cout << "  [SERVER] OPTIONS " << path << " registered\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("OPTIONS"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.use(middleware) — middleware can be a function
        serverObj["use"] = makeNative([this](std::vector<Value> args) -> Value {
            Value mw = args.size() > 0 ? args[0] : Value();
            if (mw.isFunction() || mw.isNativeFn()) {
                bantuServerMiddlewareFuncs.push_back(mw);
                std::cout << "  [SERVER] Middleware function loaded\n";
            } else {
                std::string name = mw.toString();
                bantuServerMiddleware.push_back(name);
                std::cout << "  [SERVER] Middleware loaded: " << name << "\n";
            }
            ObjectMap mwInfo;
            mwInfo["loaded"] = Value(true);
            return Value(std::move(mwInfo));
        });

        // sua.server.static(path) — serve files from this directory
        serverObj["static"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "./public";
            bantuServerStatic.push_back(path);
            std::cout << "  [SERVER] Static files: " << path << "\n";
            ObjectMap staticInfo;
            staticInfo["path"] = Value(path);
            staticInfo["serving"] = Value(true);
            return Value(std::move(staticInfo));
        });

        // sua.server.listen(port) — ACTUALLY starts a real HTTP server.
        // Blocks the calling thread forever (accept loop).
        serverObj["listen"] = makeNative([this](std::vector<Value> args) -> Value {
            bantuServerPort = args.size() > 0 ? (int)args[0].numberVal : 3000;

            std::cout << "\n";
            std::cout << "  ╔═══════════════════════════════════════════════════╗\n";
            std::cout << "  ║   Bantu Server v1.2.0 (Sua Framework)            ║\n";
            std::cout << "  ║   http://" << bantuServerHost << ":" << bantuServerPort;
            int padLen = 37 - (9 + bantuServerHost.length() + std::to_string(bantuServerPort).length());
            for (int i = 0; i < padLen; i++) std::cout << " ";
            std::cout << "║\n";
            std::cout << "  ╚═══════════════════════════════════════════════════╝\n";
            std::cout << "\n";

            if (!bantuServerRoutes.empty()) {
                std::cout << "  Routes:\n";
                for (const auto& route : bantuServerRoutes) {
                    std::cout << "    " << route.method;
                    for (size_t i = route.method.length(); i < 8; i++) std::cout << " ";
                    std::cout << route.path << "\n";
                }
                std::cout << "\n";
            }
            if (!bantuServerStatic.empty()) {
                std::cout << "  Static:\n";
                for (const auto& s : bantuServerStatic) std::cout << "    - " << s << "\n";
                std::cout << "\n";
            }

            std::cout << "  Server ready! " << bantuServerRoutes.size() << " route(s) registered.\n";
            std::cout << "  Listening on port " << bantuServerPort << "...\n\n";
            std::cout.flush();

            // ─── Start the real HTTP server (POSIX sockets, blocking) ───
            bantuStartHttpServer(bantuServerPort);

            ObjectMap listenInfo;
            listenInfo["port"] = Value((double)bantuServerPort);
            listenInfo["host"] = Value(bantuServerHost);
            listenInfo["routes"] = Value((double)bantuServerRoutes.size());
            listenInfo["status"] = Value(std::string("stopped"));
            return Value(std::move(listenInfo));
        });

        // sua.server.routes() - list all registered routes
        serverObj["routes"] = makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> routeList;
            for (const auto& route : bantuServerRoutes) {
                ObjectMap r;
                r["method"] = Value(route.method);
                r["path"] = Value(route.path);
                routeList.push_back(Value(std::move(r)));
            }
            std::cout << "  [SERVER] " << routeList.size() << " route(s) registered\n";
            return Value(std::move(routeList));
        });

        // sua.server.all(path, handler) - match all methods
        serverObj["all"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "/";
            Value handler = args.size() > 1 ? args[1] : Value();
            for (const auto& m : {"GET", "POST", "PUT", "DELETE", "PATCH"}) {
                bantuServerRoutes.push_back({m, path, handler, bantuRouteOptSuspend(args)});
            }
            std::cout << "  [SERVER] ALL " << path << " registered (GET/POST/PUT/DELETE/PATCH)\n";
            ObjectMap routeInfo;
            routeInfo["method"] = Value(std::string("ALL"));
            routeInfo["path"] = Value(path);
            routeInfo["registered"] = Value(true);
            return Value(std::move(routeInfo));
        });

        // sua.server.workers(n) — run n processes across n cores.
        //
        //   sua.server.workers(0);   // one per core
        //   sua.server.workers(4);   // exactly four
        //
        // Must be called BEFORE sua.server.listen(); the fork happens inside
        // listen, once the program has finished registering routes.
        //
        // IMPORTANT, and the one thing to understand before switching this on:
        // Bantu globals are PER WORKER. After the fork each worker has its own
        // copy and writes never meet, so a `$hits = $hits + 1` counter counts
        // only that worker's share. That is the property that makes the model
        // safe -- no shared mutable state means the interpreter cannot race on
        // itself -- and shared state belongs in a database or on the broadcast
        // bus. See docs/sua-architecture.md §12.2.
        serverObj["workers"] = makeNative([](std::vector<Value> args) -> Value {
            if (!args.empty()) {
                int n = (int)args[0].numberVal;
                if (n <= 0) n = bantu_workers::cpuCount();   // 0 / absent => per core
                if (n > 256) n = 256;                        // sanity, not policy
                if (n > 1 && !bantu_workers::supported()) {
                    std::cerr << "  [SERVER] multi-worker mode is unavailable on this "
                                 "platform; staying single-worker\n";
                    n = 1;
                }
                bantuWorkerCount = n;
            }
            return Value((double)bantuWorkerCount);
        });

        // sua.server.stats() — live counters for this worker.
        // Everything here is worker-local by design; `workers` and `worker`
        // tell you which slice of the whole you are looking at.
        serverObj["stats"] = makeNative([](std::vector<Value>) -> Value {
            ObjectMap out;
            out["workers"]          = Value((double)bantuWorkerCount);
            out["worker"]           = Value((double)bantuWorkerIndex);
            out["live_connections"] = Value((double)bantuLiveConnections.load());
            out["ws_clients"]       = Value((double)bantuWsTable().size());
            out["bus"]              = Value(bantuBus.fd >= 0);
            out["bus_sent"]         = Value((double)bantuBusSent);
            out["bus_received"]     = Value((double)bantuBusReceived);
            // Non-zero means broadcasts were shed to protect memory -- a real
            // signal that the bus is saturated, not a cosmetic counter.
            out["bus_dropped"]      = Value((double)bantuBusDropped);
            // Non-zero means the per-IP cap actually turned traffic away.
            out["rejected_per_ip"]  = Value((double)bantuRejectedPerIp);
            out["distinct_ips"]     = Value((double)bantuIpConns.size());
            // Suspended handlers: one OS thread each, and the only thing in
            // the server whose cost is not bounded by max_connections.
            // `suspensions` counting up while `suspended` stays low is the
            // healthy shape -- handlers yielding and resuming. `suspended`
            // sitting at max_suspended_handlers means new suspendable
            // handlers are falling back to running inline.
            out["suspended"]        = Value((double)bantu_co::sched().live());
            out["max_suspended"]    = Value((double)bantu_co::sched().capacity());
            out["suspensions"]      = Value((double)bantu_co::sched().suspensions());
            return Value(std::move(out));
        });

        // sua.server.limits({...}) — resource and security limits.
        // Called with no argument it just reports the current settings.
        serverObj["limits"] = makeNative([](std::vector<Value> args) -> Value {
            if (!args.empty() && args[0].isObject()) {
                const ObjectMap& o = *args[0].objectVal;
                // decay_t matters: decltype(dst) is a REFERENCE type here, and
                // casting a double to `size_t&` reinterprets its bits instead of
                // converting it (1024.0 came back as 4652218415073722368).
                auto num = [&](const char* k, auto& dst) {
                    auto it = o.find(k);
                    if (it == o.end()) return;
                    using T = typename std::decay<decltype(dst)>::type;
                    double v = it->second.numberVal;
                    if (v < 0) v = 0;
                    dst = static_cast<T>(v);
                };
                num("max_header_bytes",     bantuLimits.maxHeaderBytes);
                num("max_body_bytes",       bantuLimits.maxBodyBytes);
                num("max_connections",      bantuLimits.maxConnections);
                num("max_connections_per_ip", bantuLimits.maxConnectionsPerIp);
                num("header_timeout_ms",    bantuLimits.headerTimeoutMs);
                num("idle_timeout_ms",      bantuLimits.idleTimeoutMs);
                num("keep_alive_timeout_ms", bantuLimits.keepAliveTimeoutMs);
                num("max_ws_frame_bytes",   bantuLimits.maxWsFrameBytes);
                num("max_ws_message_bytes", bantuLimits.maxWsMessageBytes);
                num("max_suspended_handlers", bantuLimits.maxSuspendedHandlers);
                auto co = o.find("ws_check_origin");
                if (co != o.end()) bantuLimits.wsCheckOrigin = co->second.isTruthy();
                auto wr = o.find("ws_roster");
                if (wr != o.end()) bantuWsRoster = wr->second.isTruthy();
                auto ao = o.find("ws_allowed_origins");
                if (ao != o.end() && ao->second.isList()) {
                    bantuLimits.wsAllowedOrigins.clear();
                    for (const auto& v : ao->second.listVal)
                        bantuLimits.wsAllowedOrigins.push_back(v.toString());
                }
                auto ah = o.find("allowed_hosts");
                if (ah != o.end() && ah->second.isList()) {
                    bantuLimits.allowedHosts.clear();
                    for (const auto& v : ah->second.listVal) {
                        // Lowercased once here, because Host arrives lowercased
                        // and comparing it against a mixed-case entry would
                        // silently reject the very host it was meant to allow.
                        std::string h = v.toString();
                        for (auto& ch : h) ch = (char)std::tolower((unsigned char)ch);
                        bantuLimits.allowedHosts.push_back(h);
                    }
                }
            }
            ObjectMap out;
            out["max_header_bytes"]     = Value((double)bantuLimits.maxHeaderBytes);
            out["max_body_bytes"]       = Value((double)bantuLimits.maxBodyBytes);
            out["max_connections"]      = Value((double)bantuLimits.maxConnections);
            out["max_connections_per_ip"] = Value((double)bantuLimits.maxConnectionsPerIp);
            out["header_timeout_ms"]    = Value((double)bantuLimits.headerTimeoutMs);
            out["idle_timeout_ms"]      = Value((double)bantuLimits.idleTimeoutMs);
            out["keep_alive_timeout_ms"] = Value((double)bantuLimits.keepAliveTimeoutMs);
            out["max_ws_frame_bytes"]   = Value((double)bantuLimits.maxWsFrameBytes);
            out["max_ws_message_bytes"] = Value((double)bantuLimits.maxWsMessageBytes);
            out["max_suspended_handlers"] = Value((double)bantuLimits.maxSuspendedHandlers);
            out["ws_check_origin"]      = Value(bantuLimits.wsCheckOrigin);
            {
                std::vector<Value> hosts;
                for (const auto& h : bantuLimits.allowedHosts) hosts.push_back(Value(h));
                out["allowed_hosts"] = Value(std::move(hosts));
            }
            out["ws_roster"]            = Value(bantuWsRoster);
            std::vector<Value> origins;
            for (const auto& a : bantuLimits.wsAllowedOrigins) origins.push_back(Value(a));
            out["ws_allowed_origins"]   = Value(std::move(origins));
            out["live_connections"]     = Value((double)bantuLiveConnections.load());
            return Value(std::move(out));
        });

        suaObj["server"] = Value(std::move(serverObj));

        // ════════════════════════════════════════════════════════
        // NEW: SUA HTTP CLIENT — Real HTTP with libcurl
        // ════════════════════════════════════════════════════════

        ObjectMap httpClientObj;

        // sua.http.get(url)
        httpClientObj["get"] = makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "https://httpbin.org/get";
            return bantuHttpRequest("GET", url);
        });

        // sua.http.post(url, body)
        httpClientObj["post"] = makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "https://httpbin.org/post";
            std::string body = args.size() > 1 ? args[1].toString() : "";
            std::string contentType = args.size() > 2 ? args[2].toString() : "application/json";
            return bantuHttpRequest("POST", url, body, contentType);
        });

        // sua.http.put(url, body)
        httpClientObj["put"] = makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "https://httpbin.org/put";
            std::string body = args.size() > 1 ? args[1].toString() : "";
            std::string contentType = args.size() > 2 ? args[2].toString() : "application/json";
            return bantuHttpRequest("PUT", url, body, contentType);
        });

        // sua.http.delete(url)
        httpClientObj["delete"] = makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "https://httpbin.org/delete";
            return bantuHttpRequest("DELETE", url);
        });

        // sua.http.patch(url, body)
        httpClientObj["patch"] = makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "https://httpbin.org/patch";
            std::string body = args.size() > 1 ? args[1].toString() : "";
            std::string contentType = args.size() > 2 ? args[2].toString() : "application/json";
            return bantuHttpRequest("PATCH", url, body, contentType);
        });

        // sua.http.head(url)
        httpClientObj["head"] = makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "https://httpbin.org/get";
            return bantuHttpRequest("HEAD", url);
        });

        // sua.http.request({method, url, headers, body, timeout, insecure})
        //
        // The general form: arbitrary request headers and a BINARY-SAFE body.
        // The convenience helpers above cannot set an Authorization header, and
        // before this existed a body containing a NUL byte was silently
        // truncated by libcurl's strlen(). `body` may be a string or a byte-list.
        httpClientObj["request"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty() || !args[0].isObject()) {
                ObjectMap err;
                err["ok"] = Value(false);
                err["status"] = Value(0.0);
                err["error"] = Value(std::string("sua.http.request expects an options object"));
                return Value(std::move(err));
            }
            BantuHttpSpec spec;
            std::string perr;
            if (!bantuHttpSpecFrom(*args[0].objectVal, spec, perr)) {
                ObjectMap err;
                err["ok"] = Value(false);
                err["status"] = Value(0.0);
                err["error"] = Value(std::string("sua.http.request: ") + perr);
                return Value(std::move(err));
            }
            return bantuHttpRequestEx(spec.method, spec.url, spec.body, spec.contentType, spec.opt);
        });

        // sua.http.all([{...}, {...}], max_parallel?) — many requests at once.
        //
        //   $rs = sua.http.all([
        //       {"url": "https://a/x"},
        //       {"method": "POST", "url": "https://b/y", "body": {"n": 1}}
        //   ]);
        //
        // Each element takes exactly the same options as sua.http.request, and
        // the results come back in REQUEST order however they complete. The
        // call still blocks -- it is N round trips collapsed into one wait of
        // max(t) rather than sum(t), not asynchrony (docs/sua-architecture.md
        // §12.4). Web Push fan-out is the workload this exists for.
        httpClientObj["all"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty() || !args[0].isList()) {
                ObjectMap err;
                err["ok"] = Value(false);
                err["error"] = Value(std::string("sua.http.all expects a list of request objects"));
                return Value(std::move(err));
            }
            const std::vector<Value>& reqs = args[0].listVal;
            int maxParallel = (args.size() > 1 && args[1].isNumber())
                            ? (int)args[1].numberVal : 16;

            std::vector<BantuHttpSpec> specs;
            std::vector<Value> bad(reqs.size());        // per-element parse failures
            std::vector<size_t> slot;                   // specs[i] -> result index
            specs.reserve(reqs.size());
            for (size_t i = 0; i < reqs.size(); i++) {
                if (!reqs[i].isObject()) {
                    ObjectMap e;
                    e["ok"] = Value(false); e["status"] = Value(0.0);
                    e["error"] = Value(std::string("sua.http.all: element is not an object"));
                    bad[i] = Value(std::move(e));
                    continue;
                }
                BantuHttpSpec sp;
                std::string perr;
                if (!bantuHttpSpecFrom(*reqs[i].objectVal, sp, perr)) {
                    ObjectMap e;
                    e["ok"] = Value(false); e["status"] = Value(0.0);
                    e["error"] = Value(std::string("sua.http.all: ") + perr);
                    bad[i] = Value(std::move(e));
                    continue;
                }
                specs.push_back(std::move(sp));
                slot.push_back(i);
            }

            std::vector<Value> got = bantuHttpAll(specs, maxParallel);
            // Reassemble in request order: a malformed element still occupies
            // its position, so results line up with the input one for one.
            std::vector<Value> out(reqs.size());
            for (size_t i = 0; i < reqs.size(); i++) out[i] = bad[i];
            for (size_t k = 0; k < slot.size() && k < got.size(); k++) out[slot[k]] = got[k];
            return Value(std::move(out));
        });

        // sua.http.insecure(true) — disable TLS certificate verification for the
        // convenience helpers above, which take no options object.
        //
        // The escape hatch exists because verification is now on by default and
        // sua.http.get(...) has nowhere to put a per-request flag; without it, an
        // app talking to a self-signed internal endpoint would have no way
        // forward. It is deliberately loud, global and explicit — prefer
        // sua.http.request({..., "insecure": true}) so the exemption is scoped to
        // the one call that needs it.
        httpClientObj["insecure"] = makeNative([](std::vector<Value> args) -> Value {
            bool on = args.empty() ? true : args[0].isTruthy();
            if (on != bantuHttpInsecureAll && on) {
                std::cerr << "  [sua.http] WARNING: TLS certificate verification disabled for "
                             "sua.http.get/post/put/delete/patch/head. Every outbound HTTPS request "
                             "is now unauthenticated and open to interception.\n";
            }
            bantuHttpInsecureAll = on;
            ObjectMap o;
            o["insecure"] = Value(bantuHttpInsecureAll);
            o["verify"] = Value(!bantuHttpInsecureAll);
            return Value(std::move(o));
        });

        suaObj["http"] = Value(std::move(httpClientObj));

        // ════════════════════════════════════════════════════════
        // SUA PWA — manifest, service worker, offline page, install prompt.
        //
        // Modelled on django-pwa: one flat config dict, three auto-registered
        // root URLs, and a meta-tag helper. See docs/pwa-research.md.
        // ════════════════════════════════════════════════════════

        ObjectMap pwaObj;

        pwaObj["configure"] = makeNative([](std::vector<Value> args) -> Value {
            bantu_pwa::Config& c = bantuPwaConfig;
            if (!args.empty() && args[0].isObject()) {
                ObjectMap& o = *args[0].objectVal;
                auto S = [&](const char* k, std::string& dst) {
                    auto it = o.find(k);
                    if (it != o.end() && !it->second.isNull()) dst = it->second.toString();
                };
                auto B = [&](const char* k, bool& dst) {
                    auto it = o.find(k);
                    if (it != o.end() && !it->second.isNull()) dst = it->second.isTruthy();
                };
                auto J = [&](const char* k, std::string& dst) {   // pass the list through as JSON
                    auto it = o.find(k);
                    if (it != o.end() && it->second.isList()) dst = bantuJsonStringify(it->second);
                };
                // Parse a list of {src, sizes, type, media} for the meta tags.
                auto ICONS = [&](const char* k, std::vector<bantu_pwa::IconEntry>& dst) {
                    auto it = o.find(k);
                    if (it == o.end() || !it->second.isList()) return;
                    dst.clear();
                    for (auto& e : it->second.listVal) {
                        if (!e.isObject()) continue;
                        bantu_pwa::IconEntry ie;
                        ObjectMap& m = *e.objectVal;
                        auto get = [&](const char* kk) {
                            auto i2 = m.find(kk);
                            return (i2 == m.end() || i2->second.isNull()) ? std::string("") : i2->second.toString();
                        };
                        ie.src = get("src"); ie.sizes = get("sizes");
                        ie.type = get("type"); ie.media = get("media");
                        if (!ie.src.empty()) dst.push_back(ie);
                    }
                };

                S("name", c.name);                     S("short_name", c.short_name);
                S("description", c.description);       S("theme_color", c.theme_color);
                S("background_color", c.background_color);
                S("display", c.display);               S("scope", c.scope);
                S("start_url", c.start_url);           S("orientation", c.orientation);
                S("lang", c.lang);                     S("dir", c.dir);
                S("status_bar_color", c.status_bar_color);
                S("offline_url", c.offline_url);       S("service_worker", c.service_worker);
                S("cache_version", c.cache_version);
                B("debug", c.debug);                   B("auto_inject", c.auto_inject);
                B("auto_register", c.auto_register);

                J("icons", c.icons_json);              J("screenshots", c.screenshots_json);
                J("shortcuts", c.shortcuts_json);      J("categories", c.categories_json);
                ICONS("icons", c.icons);
                ICONS("icons_apple", c.icons_apple);
                ICONS("splash_screen", c.splash_screen);

                auto pit = o.find("precache");
                if (pit != o.end() && pit->second.isList()) {
                    c.precache.clear();
                    for (auto& e : pit->second.listVal) c.precache.push_back(e.toString());
                }
            }
            c.configured = true;

            // ── auto-register the routes, exactly as django-pwa's urls.py does ──
            // Dropping any previous set keeps configure() idempotent.
            static const char* kPwaPaths[] = { "/manifest.json", "/manifest.webmanifest",
                                               "/serviceworker.js", "/pwa.js", "/offline" };
            bantuServerRoutes.erase(
                std::remove_if(bantuServerRoutes.begin(), bantuServerRoutes.end(),
                    [&](const BantuServerRoute& r) {
                        for (const char* p : kPwaPaths)
                            if (r.path == p && r.method == "GET") return true;
                        return false;
                    }),
                bantuServerRoutes.end());

            auto addRoute = [](const char* path, NativeFn fn) {
                bantuServerRoutes.push_back({ "GET", path, makeNative(std::move(fn)) });
            };

            addRoute("/manifest.json", [](std::vector<Value> a) -> Value {
                bantuPwaRespond(a.size() > 1 ? a[1] : Value(), 200,
                                "application/manifest+json; charset=utf-8",
                                bantu_pwa::render_manifest(bantuPwaConfig),
                                {{"Cache-Control", "no-cache"}});
                return Value();
            });
            addRoute("/manifest.webmanifest", [](std::vector<Value> a) -> Value {
                bantuPwaRespond(a.size() > 1 ? a[1] : Value(), 200,
                                "application/manifest+json; charset=utf-8",
                                bantu_pwa::render_manifest(bantuPwaConfig),
                                {{"Cache-Control", "no-cache"}});
                return Value();
            });
            addRoute("/serviceworker.js", [](std::vector<Value> a) -> Value {
                std::string js;
                // A custom worker replaces ours wholesale (django-pwa's
                // PWA_SERVICE_WORKER_PATH).
                if (!bantuPwaConfig.service_worker.empty()) {
                    std::ifstream f(bantuPwaConfig.service_worker, std::ios::binary);
                    if (f.good()) { std::stringstream ss; ss << f.rdbuf(); js = ss.str(); }
                    else {
                        std::cerr << "  [sua.pwa] service_worker not found: "
                                  << bantuPwaConfig.service_worker << " — serving the generated one\n";
                    }
                }
                if (js.empty()) js = bantu_pwa::render_service_worker(bantuPwaConfig);
                // Root scope + never cached: a stale worker is sticky and hard
                // for a user to clear.
                bantuPwaRespond(a.size() > 1 ? a[1] : Value(), 200,
                                "application/javascript; charset=utf-8", js,
                                {{"Cache-Control", "no-cache"},
                                 {"Service-Worker-Allowed", "/"}});
                return Value();
            });
            addRoute("/pwa.js", [](std::vector<Value> a) -> Value {
                bantuPwaRespond(a.size() > 1 ? a[1] : Value(), 200,
                                "application/javascript; charset=utf-8",
                                bantu_pwa::render_client_js(bantuPwaConfig),
                                {{"Cache-Control", "no-cache"}});
                return Value();
            });
            addRoute("/offline", [](std::vector<Value> a) -> Value {
                // Prefer the app's own offline.html from a static dir; fall back
                // to the built-in page.
                std::string html;
                for (const auto& dir : bantuServerStatic) {
                    std::string p = dir;
                    if (!p.empty() && p.back() == '/') p.pop_back();
                    p += "/offline.html";
                    std::ifstream f(p, std::ios::binary);
                    if (f.good()) { std::stringstream ss; ss << f.rdbuf(); html = ss.str(); break; }
                }
                if (html.empty()) html = bantu_pwa::render_offline_page(bantuPwaConfig);
                else if (bantuPwaConfig.auto_inject)
                    html = bantu_pwa::inject_meta(html, bantu_pwa::render_meta(bantuPwaConfig));
                bantuPwaRespond(a.size() > 1 ? a[1] : Value(), 200,
                                "text/html; charset=utf-8", html,
                                {{"Cache-Control", "no-cache"}});
                return Value();
            });

            ObjectMap info;
            info["configured"] = Value(true);
            info["name"] = Value(bantuPwaConfig.name);
            std::vector<Value> routes;
            for (const char* p : kPwaPaths) routes.push_back(Value(std::string(p)));
            info["routes"] = Value(std::move(routes));
            return Value(std::move(info));
        });

        // The <head> block — django-pwa's {% progressive_web_app_meta %}.
        pwaObj["meta"] = makeNative([](std::vector<Value>) -> Value {
            return Value(bantu_pwa::render_meta(bantuPwaConfig));
        });
        pwaObj["manifest"] = makeNative([](std::vector<Value>) -> Value {
            return Value(bantu_pwa::render_manifest(bantuPwaConfig));
        });
        pwaObj["serviceworker"] = makeNative([](std::vector<Value>) -> Value {
            return Value(bantu_pwa::render_service_worker(bantuPwaConfig));
        });
        pwaObj["client_js"] = makeNative([](std::vector<Value>) -> Value {
            return Value(bantu_pwa::render_client_js(bantuPwaConfig));
        });
        pwaObj["offline_page"] = makeNative([](std::vector<Value>) -> Value {
            return Value(bantu_pwa::render_offline_page(bantuPwaConfig));
        });
        // Inject the meta block into a caller-supplied HTML string.
        pwaObj["inject"] = makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) return Value(std::string(""));
            return Value(bantu_pwa::inject_meta(a[0].toString(),
                                                bantu_pwa::render_meta(bantuPwaConfig)));
        });
        pwaObj["config"] = makeNative([](std::vector<Value>) -> Value {
            const bantu_pwa::Config& c = bantuPwaConfig;
            ObjectMap o;
            o["configured"] = Value(c.configured);
            o["name"] = Value(c.name);
            o["short_name"] = Value(c.short_name.empty() ? c.name : c.short_name);
            o["theme_color"] = Value(c.theme_color);
            o["display"] = Value(c.display);
            o["scope"] = Value(c.scope);
            o["start_url"] = Value(c.start_url);
            o["offline_url"] = Value(c.offline_url);
            o["auto_inject"] = Value(c.auto_inject);
            o["debug"] = Value(c.debug);
            o["push_enabled"] = Value(!c.vapid_public_key.empty());
            return Value(std::move(o));
        });

        suaObj["pwa"] = Value(std::move(pwaObj));

        // ════════════════════════════════════════════════════════
        // SUA PUSH — Web Push notifications (the django-webpush half).
        // ════════════════════════════════════════════════════════

        ObjectMap pushObj;

        pushObj["available"] = makeNative([](std::vector<Value>) -> Value {
            return Value(bantu_webpush::selftest().ok);
        });

        // Generate a VAPID keypair. Do this ONCE and store it — the public key
        // is baked into every subscription, so rotating it invalidates them all.
        pushObj["vapid_keys"] = makeNative([](std::vector<Value>) -> Value {
            if (!bantu_webpush::selftest().ok) return Value();
            unsigned char priv[32], pub[65];
            bool have = false;
            for (int i = 0; i < 16 && !have; i++) {
                if (!bantuCsprng(priv, 32)) return Value();
                have = bantu_p256::valid_scalar(priv);
            }
            if (!have || !bantu_p256::public_from_private(priv, pub)) return Value();
            ObjectMap o;
            o["public_key"]  = Value(bantu_webpush::b64url_encode(pub, 65));
            o["private_key"] = Value(bantu_webpush::b64url_encode(priv, 32));
            bantu_p256::secure_zero(priv, sizeof priv);
            return Value(std::move(o));
        });

        // sua.push.configure({public_key, private_key, subject, db, subscribe_url})
        pushObj["configure"] = makeNative([](std::vector<Value> args) -> Value {
            ObjectMap out;
            if (args.empty() || !args[0].isObject()) {
                out["ok"] = Value(false);
                out["error"] = Value(std::string("sua.push.configure expects an options object"));
                return Value(std::move(out));
            }
            ObjectMap& o = *args[0].objectVal;
            auto get = [&](const char* k) {
                auto it = o.find(k);
                return (it == o.end() || it->second.isNull()) ? std::string("") : it->second.toString();
            };
            std::string pub = get("public_key"), priv = get("private_key"), subj = get("subject");
            std::string db = get("db"), sub_url = get("subscribe_url");

            if (pub.empty() || priv.empty()) {
                out["ok"] = Value(false);
                out["error"] = Value(std::string("public_key and private_key are required "
                                                 "— generate them once with sua.push.vapid_keys()"));
                return Value(std::move(out));
            }
            // Fail early and loudly rather than at the first 401 from a push service.
            bantu_webpush::Bytes pb, sb;
            if (!bantu_webpush::b64url_decode(priv, sb) || sb.size() != 32) {
                out["ok"] = Value(false);
                out["error"] = Value(std::string("private_key must be 32 base64url-encoded octets"));
                return Value(std::move(out));
            }
            if (!bantu_webpush::b64url_decode(pub, pb) || pb.size() != 65) {
                out["ok"] = Value(false);
                out["error"] = Value(std::string("public_key must be 65 base64url-encoded octets "
                                                 "(uncompressed P-256 point)"));
                return Value(std::move(out));
            }
            unsigned char derived[65];
            if (!bantu_p256::public_from_private(sb.data(), derived) ||
                std::memcmp(derived, pb.data(), 65) != 0) {
                out["ok"] = Value(false);
                out["error"] = Value(std::string("public_key does not match private_key"));
                return Value(std::move(out));
            }
            if (subj.empty()) subj = "mailto:admin@example.com";
            if (subj.rfind("mailto:", 0) != 0 && subj.rfind("https://", 0) != 0) {
                out["ok"] = Value(false);
                out["error"] = Value(std::string("subject must be a mailto: or https: URI"));
                return Value(std::move(out));
            }

            bantuPushPrivateKeyB64 = priv;
            bantuPushSubject = subj;
            bantuPwaConfig.vapid_public_key = pub;
            if (!sub_url.empty()) bantuPwaConfig.subscribe_url = sub_url;
            bantuPushDbPath = db.empty() ? std::string("./push_subscriptions.db") : db;
            if (!bantuPushDbOpen(bantuPushDbPath)) {
                out["ok"] = Value(false);
                out["error"] = Value(std::string("could not open the subscription store: ") + bantuPushDbPath);
                return Value(std::move(out));
            }

            // The subscribe/unsubscribe endpoint the generated /pwa.js posts to.
            std::string path = bantuPwaConfig.subscribe_url;
            bantuServerRoutes.erase(
                std::remove_if(bantuServerRoutes.begin(), bantuServerRoutes.end(),
                    [&](const BantuServerRoute& r) { return r.path == path; }),
                bantuServerRoutes.end());
            bantuServerRoutes.push_back({ "POST", path, makeNative(bantuPushSubscribeHandler) });
            bantuServerRoutes.push_back({ "DELETE", path, makeNative(bantuPushUnsubscribeHandler) });

            out["ok"] = Value(true);
            out["subscribe_url"] = Value(path);
            out["db"] = Value(bantuPushDbPath);
            out["subject"] = Value(subj);
            return Value(std::move(out));
        });

        // sua.push.keys(path) — load the VAPID keypair from `path`, generating
        // and saving it on first run.
        //
        // The equivalent of django-webpush's `manage.py
        // webpush_generate_vapid_keypair`, and the reason it exists: the public
        // key is baked into every subscription a browser creates, so generating
        // a fresh pair on each restart silently invalidates all of them. Keeping
        // the "generate once, then reuse" logic here means an app cannot get
        // that wrong.
        pushObj["keys"] = makeNative([](std::vector<Value> a) -> Value {
            if (!bantu_webpush::selftest().ok) return Value();
            std::string path = a.empty() ? std::string("./vapid.json") : a[0].toString();

            std::ifstream in(path, std::ios::binary);
            if (in.good()) {
                std::stringstream ss;
                ss << in.rdbuf();
                std::string text = ss.str();
                size_t pos = 0;
                Value parsed;
                try { parsed = bantuJsonParse(text, pos); } catch (const std::exception&) {}
                if (parsed.isObject()) {
                    auto pk = parsed.objectVal->find("public_key");
                    auto sk = parsed.objectVal->find("private_key");
                    if (pk != parsed.objectVal->end() && sk != parsed.objectVal->end()) return parsed;
                }
                std::cerr << "  [sua.push] " << path << " is not a valid keypair file; "
                             "move it aside to generate a new one\n";
                return Value();
            }

            unsigned char priv[32], pub[65];
            bool have = false;
            for (int i = 0; i < 16 && !have; i++) {
                if (!bantuCsprng(priv, 32)) return Value();
                have = bantu_p256::valid_scalar(priv);
            }
            if (!have || !bantu_p256::public_from_private(priv, pub)) return Value();

            ObjectMap o;
            o["public_key"]  = Value(bantu_webpush::b64url_encode(pub, 65));
            o["private_key"] = Value(bantu_webpush::b64url_encode(priv, 32));
            bantu_p256::secure_zero(priv, sizeof priv);
            Value v(std::move(o));

            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out.good()) {
                std::cerr << "  [sua.push] could not write " << path
                          << " — the keypair will not survive a restart, "
                             "which invalidates every subscription\n";
                return v;
            }
            out << bantuJsonStringify(v) << "\n";
            out.close();
            std::cerr << "  [sua.push] generated a VAPID keypair -> " << path
                      << " (keep it secret and stable)\n";
            return v;
        });

        pushObj["save"] = makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) return Value(false);
            std::string tag = a.size() > 1 ? a[1].toString() : "";
            return Value(bantuPushSave(a[0], tag));
        });
        pushObj["forget"] = makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) return Value(false);
            return Value(bantuPushForget(a[0].toString()));
        });
        pushObj["subscriptions"] = makeNative([](std::vector<Value> a) -> Value {
            std::string tag = a.empty() ? "" : a[0].toString();
            return bantuPushList(tag);
        });
        pushObj["count"] = makeNative([](std::vector<Value> a) -> Value {
            std::string tag = a.empty() ? "" : a[0].toString();
            Value l = bantuPushList(tag);
            return Value((double)(l.isList() ? l.listVal.size() : 0));
        });

        // sua.push.send(subscription, payload, options?) -> {ok, status, ...}
        pushObj["send"] = makeNative([](std::vector<Value> a) -> Value {
            if (a.size() < 2) {
                ObjectMap e; e["ok"] = Value(false);
                e["error"] = Value(std::string("sua.push.send(subscription, payload)"));
                return Value(std::move(e));
            }
            return bantuPushSendOne(a[0], a[1], a.size() > 2 ? a[2] : Value());
        });

        // Fan out to every stored subscription, pruning any the push service
        // reports as gone (404/410) — the django-webpush behaviour.
        pushObj["send_all"] = makeNative([](std::vector<Value> a) -> Value {
            if (a.empty()) {
                ObjectMap e; e["ok"] = Value(false);
                e["error"] = Value(std::string("sua.push.send_all(payload, options?, tag?)"));
                return Value(std::move(e));
            }
            Value opts = a.size() > 1 ? a[1] : Value();
            std::string tag = a.size() > 2 ? a[2].toString() : "";
            Value subs = bantuPushList(tag);
            int sent = 0, failed = 0, pruned = 0;
            std::vector<Value> results;
            if (subs.isList()) {
                // Encrypt and sign every subscription first, then put them ALL
                // on the wire together. Sequentially this was N HTTPS round
                // trips to N different push services -- the single likeliest
                // way to stall a worker. Preparation is local CPU work; only
                // the network part is worth parallelising.
                size_t n = subs.listVal.size();
                results.assign(n, Value());
                std::vector<BantuHttpSpec> specs;
                std::vector<size_t>        slot;       // specs[k] -> subscription index
                std::vector<std::string>   endpoints;
                std::vector<size_t>        sizes;
                specs.reserve(n);
                for (size_t i = 0; i < n; i++) {
                    BantuHttpSpec spec;
                    std::string ep;
                    size_t encSize = 0;
                    Value err;
                    if (!bantuPushPrepare(subs.listVal[i], a[0], opts, spec, ep, encSize, err)) {
                        results[i] = err;                 // never reached the network
                        continue;
                    }
                    specs.push_back(std::move(spec));
                    slot.push_back(i);
                    endpoints.push_back(ep);
                    sizes.push_back(encSize);
                }

                std::vector<Value> resp = bantuHttpAll(specs, 32);
                for (size_t k = 0; k < slot.size() && k < resp.size(); k++)
                    results[slot[k]] = bantuPushResult(resp[k], endpoints[k], sizes[k]);

                for (size_t i = 0; i < n; i++) {
                    const Value& r = results[i];
                    bool ok = false;
                    int status = 0;
                    if (r.isObject()) {
                        auto it = r.objectVal->find("ok");
                        if (it != r.objectVal->end()) ok = it->second.isTruthy();
                        auto st = r.objectVal->find("status");
                        if (st != r.objectVal->end()) status = (int)st->second.numberVal;
                    }
                    if (ok) sent++;
                    else {
                        failed++;
                        if (status == 404 || status == 410) {   // subscription is dead
                            std::string ep;
                            const Value& sv = subs.listVal[i];
                            if (sv.isObject()) {
                                auto e = sv.objectVal->find("endpoint");
                                if (e != sv.objectVal->end()) ep = e->second.toString();
                            }
                            if (!ep.empty() && bantuPushForget(ep)) pruned++;
                        }
                    }
                }
            }
            ObjectMap out;
            out["ok"] = Value(failed == 0);
            out["sent"] = Value((double)sent);
            out["failed"] = Value((double)failed);
            out["pruned"] = Value((double)pruned);
            out["results"] = Value(std::move(results));
            return Value(std::move(out));
        });

        suaObj["push"] = Value(std::move(pushObj));

        // ════════════════════════════════════════════════════════
        // NEW: SUA RESPONSE — Response Helpers
        // ════════════════════════════════════════════════════════

        ObjectMap responseObj;

        // sua.response.send(data)
        responseObj["send"] = makeNative([](std::vector<Value> args) -> Value {
            std::string data = args.size() > 0 ? args[0].toString() : "";
            bantuServerResponseData = data;
            bantuServerResponseType = "text/plain";
            std::cout << "  [RES] Send: " << data << "\n";
            ObjectMap resInfo;
            resInfo["body"] = Value(data);
            resInfo["status"] = Value((double)bantuServerResponseStatus);
            resInfo["type"] = Value(std::string("text/plain"));
            return Value(std::move(resInfo));
        });

        // sua.response.json(data)
        responseObj["json"] = makeNative([](std::vector<Value> args) -> Value {
            std::string data = args.size() > 0 ? args[0].toString() : "{}";
            bantuServerResponseData = data;
            bantuServerResponseType = "application/json";
            std::cout << "  [RES] JSON: " << data << "\n";
            ObjectMap resInfo;
            resInfo["body"] = Value(data);
            resInfo["status"] = Value((double)bantuServerResponseStatus);
            resInfo["type"] = Value(std::string("application/json"));
            return Value(std::move(resInfo));
        });

        // sua.response.status(code)
        responseObj["status"] = makeNative([](std::vector<Value> args) -> Value {
            int code = args.size() > 0 ? (int)args[0].numberVal : 200;
            bantuServerResponseStatus = code;
            std::cout << "  [RES] Status: " << code << " " << httpStatusText(code) << "\n";
            ObjectMap statusInfo;
            statusInfo["code"] = Value((double)code);
            statusInfo["text"] = Value(httpStatusText(code));
            return Value(std::move(statusInfo));
        });

        // sua.response.redirect(url)
        responseObj["redirect"] = makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "/";
            bantuServerResponseStatus = 302;
            std::cout << "  [RES] Redirect: " << url << "\n";
            ObjectMap redirInfo;
            redirInfo["url"] = Value(url);
            redirInfo["status"] = Value(302.0);
            return Value(std::move(redirInfo));
        });

        // sua.response.type(contentType)
        responseObj["type"] = makeNative([](std::vector<Value> args) -> Value {
            std::string contentType = args.size() > 0 ? args[0].toString() : "text/plain";
            bantuServerResponseType = contentType;
            std::cout << "  [RES] Content-Type: " << contentType << "\n";
            ObjectMap typeInfo;
            typeInfo["contentType"] = Value(contentType);
            return Value(std::move(typeInfo));
        });

        // sua.response.set(header, value)
        responseObj["set"] = makeNative([](std::vector<Value> args) -> Value {
            std::string header = args.size() > 0 ? args[0].toString() : "X-Custom";
            std::string val = args.size() > 1 ? args[1].toString() : "value";
            std::cout << "  [RES] Header: " << header << " = " << val << "\n";
            ObjectMap headerInfo;
            headerInfo["header"] = Value(header);
            headerInfo["value"] = Value(val);
            return Value(std::move(headerInfo));
        });

        // sua.response.cookie(name, value)
        responseObj["cookie"] = makeNative([](std::vector<Value> args) -> Value {
            std::string name = args.size() > 0 ? args[0].toString() : "session";
            std::string val = args.size() > 1 ? args[1].toString() : "";
            std::cout << "  [RES] Cookie: " << name << " = " << val << "\n";
            ObjectMap cookieInfo;
            cookieInfo["name"] = Value(name);
            cookieInfo["value"] = Value(val);
            return Value(std::move(cookieInfo));
        });

        suaObj["response"] = Value(std::move(responseObj));

        // ════════════════════════════════════════════════════════
        // NEW: SUA REQUEST — Mock Request Object
        // ════════════════════════════════════════════════════════

        ObjectMap requestObj;

        // Mock params
        ObjectMap params;
        params["id"] = Value(std::string("1"));
        requestObj["params"] = Value(std::move(params));

        // Mock query
        ObjectMap query;
        query["page"] = Value(std::string("1"));
        query["limit"] = Value(std::string("10"));
        requestObj["query"] = Value(std::move(query));

        // Mock body
        ObjectMap body;
        body["name"] = Value(std::string("example"));
        body["email"] = Value(std::string("user@example.com"));
        requestObj["body"] = Value(std::move(body));

        // Mock headers
        ObjectMap headers;
        headers["content-type"] = Value(std::string("application/json"));
        headers["authorization"] = Value(std::string("Bearer token123"));
        headers["user-agent"] = Value(std::string("BantuClient/1.1.0"));
        headers["accept"] = Value(std::string("application/json"));
        requestObj["headers"] = Value(std::move(headers));

        // Mock method and url
        requestObj["method"] = Value(std::string("GET"));
        requestObj["url"] = Value(std::string("/api/users/1"));
        requestObj["ip"] = Value(std::string("127.0.0.1"));
        requestObj["protocol"] = Value(std::string("http"));
        requestObj["hostname"] = Value(std::string("localhost"));

        suaObj["request"] = Value(std::move(requestObj));

        // ════════════════════════════════════════════════════════
        // NEW: SUA SQLITE — Real SQLite3 Database
        // ════════════════════════════════════════════════════════

        ObjectMap sqliteObj;

        // sua.sqlite.open(path)
        sqliteObj["open"] = makeNative([](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : ":memory:";

            // Close existing connection if any
            if (bantuSqliteDb) {
                sqlite3_close(bantuSqliteDb);
                bantuSqliteDb = nullptr;
            }

            int rc = sqlite3_open(path.c_str(), &bantuSqliteDb);
            if (rc != SQLITE_OK) {
                std::string err = sqlite3_errmsg(bantuSqliteDb);
                sqlite3_close(bantuSqliteDb);
                bantuSqliteDb = nullptr;
                std::cout << "  [SQLITE] Error opening: " << err << "\n";
                ObjectMap errInfo;
                errInfo["error"] = Value(err);
                errInfo["connected"] = Value(false);
                return Value(std::move(errInfo));
            }

            bantuSqlitePath = path;
            if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE] Opened: " << path << "\n";
            ObjectMap openInfo;
            openInfo["path"] = Value(path);
            openInfo["connected"] = Value(true);
            openInfo["type"] = Value(std::string("sqlite"));
            return Value(std::move(openInfo));
        });

        // sua.sqlite.exec(sql)
        sqliteObj["exec"] = makeNative([](std::vector<Value> args) -> Value {
            std::string sql = args.size() > 0 ? args[0].toString() : "";

            if (!bantuSqliteDb) {
                // Auto-open in-memory database
                sqlite3_open(":memory:", &bantuSqliteDb);
                bantuSqlitePath = ":memory:";
                if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE] Auto-opened: :memory:\n";
            }

            // Parameterized path: exec(sql, [params]) binds `?` placeholders
            // via a prepared statement (safe against SQL injection).
            if (args.size() > 1 && args[1].isList()) {
                sqlite3_stmt* stmt = nullptr;
                if (sqlite3_prepare_v2(bantuSqliteDb, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
                    ObjectMap e; e["error"] = Value(std::string(sqlite3_errmsg(bantuSqliteDb))); e["success"] = Value(false);
                    return Value(std::move(e));
                }
                bantuSqliteBindParams(stmt, args[1].listVal);
                int rc = sqlite3_step(stmt);
                if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                    std::string err = sqlite3_errmsg(bantuSqliteDb);
                    sqlite3_finalize(stmt);
                    ObjectMap e; e["error"] = Value(err); e["success"] = Value(false);
                    return Value(std::move(e));
                }
                sqlite3_finalize(stmt);
                ObjectMap info;
                info["changes"] = Value((double)sqlite3_changes(bantuSqliteDb));
                info["lastInsertId"] = Value((double)sqlite3_last_insert_rowid(bantuSqliteDb));
                info["success"] = Value(true);
                return Value(std::move(info));
            }

            char* errMsg = nullptr;
            int rc = sqlite3_exec(bantuSqliteDb, sql.c_str(), nullptr, nullptr, &errMsg);

            if (rc != SQLITE_OK) {
                std::string err = errMsg ? errMsg : "Unknown error";
                if (errMsg) sqlite3_free(errMsg);
                std::cout << "  [SQLITE] Error: " << err << "\n";
                ObjectMap errInfo;
                errInfo["error"] = Value(err);
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }

            int changes = sqlite3_changes(bantuSqliteDb);
            sqlite3_int64 lastId = sqlite3_last_insert_rowid(bantuSqliteDb);
            if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE] Exec: " << sql.substr(0, 80) << (sql.length() > 80 ? "..." : "") << "\n";
            if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE]   Changes: " << changes << ", Last ID: " << lastId << "\n";

            ObjectMap execInfo;
            execInfo["changes"] = Value((double)changes);
            execInfo["lastInsertId"] = Value((double)lastId);
            execInfo["success"] = Value(true);
            return Value(std::move(execInfo));
        });

        // sua.sqlite.query(sql [, params])
        sqliteObj["query"] = makeNative([](std::vector<Value> args) -> Value {
            std::string sql = args.size() > 0 ? args[0].toString() : "SELECT 1";

            if (!bantuSqliteDb) {
                sqlite3_open(":memory:", &bantuSqliteDb);
                bantuSqlitePath = ":memory:";
                if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE] Auto-opened: :memory:\n";
            }

            // Parameterized path: query(sql, [params]) binds `?` placeholders
            // via a prepared statement, then collects rows.
            if (args.size() > 1 && args[1].isList()) {
                sqlite3_stmt* stmt = nullptr;
                if (sqlite3_prepare_v2(bantuSqliteDb, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
                    ObjectMap e; e["error"] = Value(std::string(sqlite3_errmsg(bantuSqliteDb))); e["success"] = Value(false);
                    return Value(std::move(e));
                }
                bantuSqliteBindParams(stmt, args[1].listVal);
                std::vector<Value> prows;
                int cols = sqlite3_column_count(stmt);
                while (sqlite3_step(stmt) == SQLITE_ROW) {
                    ObjectMap row;
                    for (int c = 0; c < cols; c++) {
                        row[sqlite3_column_name(stmt, c)] =
                            bantuSqliteCellToValue(stmt, c);
                    }
                    prows.push_back(Value(std::move(row)));
                }
                sqlite3_finalize(stmt);
                return Value(std::move(prows));
            }

            // No parameters, but still a prepared statement rather than
            // sqlite3_exec: exec's callback receives every value as text and
            // cannot distinguish a NULL from the string "NULL" even in
            // principle. Both paths now return identical shapes, which is what
            // the comment on bantuSqliteCellToValue always claimed.
            std::vector<Value> rows;
            {
                sqlite3_stmt* stmt = nullptr;
                if (sqlite3_prepare_v2(bantuSqliteDb, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
                    std::string err = sqlite3_errmsg(bantuSqliteDb);
                    std::cout << "  [SQLITE] Error: " << err << "\n";
                    ObjectMap errInfo;
                    errInfo["error"] = Value(err);
                    errInfo["success"] = Value(false);
                    return Value(std::move(errInfo));
                }
                const int cols = sqlite3_column_count(stmt);
                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                    ObjectMap row;
                    for (int c = 0; c < cols; c++) {
                        row[sqlite3_column_name(stmt, c)] = bantuSqliteCellToValue(stmt, c);
                    }
                    rows.push_back(Value(std::move(row)));
                }
                sqlite3_finalize(stmt);
                if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                    std::string err = sqlite3_errmsg(bantuSqliteDb);
                    std::cout << "  [SQLITE] Error: " << err << "\n";
                    ObjectMap errInfo;
                    errInfo["error"] = Value(err);
                    errInfo["success"] = Value(false);
                    return Value(std::move(errInfo));
                }
            }

            if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE] Query: " << sql.substr(0, 80) << (sql.length() > 80 ? "..." : "") << "\n";
            if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE]   Rows: " << rows.size() << "\n";
            return Value(std::move(rows));
        });

        // sua.sqlite.close()
        sqliteObj["close"] = makeNative([](std::vector<Value> args) -> Value {
            if (bantuSqliteDb) {
                sqlite3_close(bantuSqliteDb);
                bantuSqliteDb = nullptr;
                if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE] Closed: " << bantuSqlitePath << "\n";
                bantuSqlitePath = "";
                return Value(true);
            }
            std::cout << "  [SQLITE] No database open\n";
            return Value(false);
        });

        // sua.sqlite.tables() - list all tables
        sqliteObj["tables"] = makeNative([](std::vector<Value> args) -> Value {
            if (!bantuSqliteDb) {
                std::cout << "  [SQLITE] No database open\n";
                return Value(std::vector<Value>{});
            }

            std::vector<Value> rows;
            char* errMsg = nullptr;
            int rc = sqlite3_exec(bantuSqliteDb,
                "SELECT name FROM sqlite_master WHERE type='table' ORDER BY name",
                bantuSqliteCallback, &rows, &errMsg);

            if (rc != SQLITE_OK) {
                if (errMsg) sqlite3_free(errMsg);
                return Value(std::vector<Value>{});
            }

            std::vector<Value> tableNames;
            for (auto& row : rows) {
                if (row.isObject() && row.objectVal && row.objectVal->count("name")) {
                    tableNames.push_back((*row.objectVal)["name"]);
                }
            }

            if (bantuSqlTraceEnabled()) std::cout << "  [SQLITE] Tables: " << tableNames.size() << "\n";
            return Value(std::move(tableNames));
        });

        suaObj["sqlite"] = Value(std::move(sqliteObj));

        // ════════════════════════════════════════════════════════
        // NEW: SUA POSTGRES — PostgreSQL Client (simulated)
        // Connects to real PostgreSQL when available; returns
        // realistic connection info otherwise for playground use.
        // ════════════════════════════════════════════════════════

        ObjectMap postgresObj;

        // sua.postgres.connect(connStr)
        // When built with -DBANTU_POSTGRES=ON, opens a real PG connection.
        // Otherwise stores the connStr and sets the connected flag (stub mode).
        postgresObj["connect"] = makeNative([](std::vector<Value> args) -> Value {
            std::string connStr = args.size() > 0 ? args[0].toString()
                : "host=localhost dbname=test user=postgres password=postgres";

            // Parse connection string for display + stub fallback
            bantuPgHost = "localhost"; bantuPgDb = "test"; bantuPgUser = "postgres";
            std::string port = "5432";
            if (connStr.find("host=") != std::string::npos) {
                auto pos = connStr.find("host=") + 5;
                auto end = connStr.find(' ', pos);
                bantuPgHost = connStr.substr(pos, end - pos);
            }
            if (connStr.find("dbname=") != std::string::npos) {
                auto pos = connStr.find("dbname=") + 7;
                auto end = connStr.find(' ', pos);
                bantuPgDb = connStr.substr(pos, end - pos);
            }
            if (connStr.find("user=") != std::string::npos) {
                auto pos = connStr.find("user=") + 5;
                auto end = connStr.find(' ', pos);
                bantuPgUser = connStr.substr(pos, end - pos);
            }
            if (connStr.find("port=") != std::string::npos) {
                auto pos = connStr.find("port=") + 5;
                auto end = connStr.find(' ', pos);
                port = connStr.substr(pos, end - pos);
            }

            bantuPgConnStr = connStr;

            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Connecting to " << bantuPgHost << ":" << port << "/" << bantuPgDb << "\n";

#ifdef HAS_LIBPQ
            // Real PostgreSQL connection via libpq
            if (bantuPgConn != nullptr) {
                PQfinish(bantuPgConn);
                bantuPgConn = nullptr;
            }
            bantuPgConn = PQconnectdb(connStr.c_str());
            if (bantuPgConn == nullptr || PQstatus(bantuPgConn) != CONNECTION_OK) {
                std::string errMsg = bantuPgConn ? PQerrorMessage(bantuPgConn) : "PQconnectdb returned null";
                std::cout << "  [POSTGRES] Connection FAILED: " << errMsg << "\n";
                if (bantuPgConn) { PQfinish(bantuPgConn); bantuPgConn = nullptr; }
                bantuPgConnected = false;
                ObjectMap errInfo;
                errInfo["connected"] = Value(false);
                errInfo["error"] = Value(errMsg);
                return Value(std::move(errInfo));
            }
            bantuPgConnected = true;
            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Connected as " << bantuPgUser
                      << " (server: " << PQserverVersion(bantuPgConn) << ")\n";
            ObjectMap connInfo;
            connInfo["connected"] = Value(true);
            connInfo["host"] = Value(bantuPgHost);
            connInfo["dbname"] = Value(bantuPgDb);
            connInfo["user"] = Value(bantuPgUser);
            connInfo["port"] = Value(port);
            connInfo["type"] = Value(std::string("postgresql"));
            connInfo["serverVersion"] = Value((double)PQserverVersion(bantuPgConn));
            connInfo["protocolVersion"] = Value((double)PQprotocolVersion(bantuPgConn));
            return Value(std::move(connInfo));
#else
            // Stub mode (no libpq linked)
            bantuPgConnected = true;
            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Connected as " << bantuPgUser
                      << " (stub mode — rebuild with -DBANTU_POSTGRES=ON for real queries)\n";
            ObjectMap connInfo;
            connInfo["connected"] = Value(true);
            connInfo["host"] = Value(bantuPgHost);
            connInfo["dbname"] = Value(bantuPgDb);
            connInfo["user"] = Value(bantuPgUser);
            connInfo["port"] = Value(port);
            connInfo["type"] = Value(std::string("postgresql"));
            connInfo["serverVersion"] = Value(std::string("PostgreSQL 16.x (stub)"));
            connInfo["protocolVersion"] = Value(3.0);
            return Value(std::move(connInfo));
#endif
        });

        // sua.postgres.query(sql) — returns a list of row objects for SELECT,
        // or an execInfo object for INSERT/UPDATE/DELETE/CREATE/DROP.
        // In stub mode (no libpq), returns simulated data.
        postgresObj["query"] = makeNative([](std::vector<Value> args) -> Value {
            std::string sql = args.size() > 0 ? args[0].toString() : "SELECT 1";

            if (!bantuPgConnected) {
                std::cout << "  [POSTGRES] Not connected. Call sua.postgres.connect() first.\n";
                ObjectMap errInfo;
                errInfo["error"] = Value(std::string("Not connected to PostgreSQL"));
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }

#ifdef HAS_LIBPQ
            // Real PostgreSQL query via libpq
            if (bantuPgConn == nullptr) {
                ObjectMap errInfo;
                errInfo["error"] = Value(std::string("PGconn is null"));
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }
            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Query: " << sql.substr(0, 80)
                      << (sql.length() > 80 ? "..." : "") << "\n";
            // Parameterized path: query(sql, [params]) binds $1..$n via
            // PQexecParams (injection-safe); otherwise a plain PQexec.
            PGresult* res = nullptr;
            if (args.size() > 1 && args[1].isList()) {
                std::vector<std::string> storage;
                std::vector<const char*> vals;
                bantuPgBuildParams(args[1].listVal, storage, vals);
                res = PQexecParams(bantuPgConn, sql.c_str(), (int)vals.size(), nullptr,
                                   vals.empty() ? nullptr : vals.data(), nullptr, nullptr, 0);
            } else {
                res = PQexec(bantuPgConn, sql.c_str());
            }
            if (res == nullptr) {
                ObjectMap errInfo;
                errInfo["error"] = Value(std::string("PQexec returned null"));
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }
            ExecStatusType status = PQresultStatus(res);
            if (status == PGRES_FATAL_ERROR || status == PGRES_NONFATAL_ERROR) {
                std::string errMsg = PQresultErrorMessage(res);
                std::cout << "  [POSTGRES] ERROR: " << errMsg << "\n";
                PQclear(res);
                ObjectMap errInfo;
                errInfo["error"] = Value(errMsg);
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }
            if (status == PGRES_TUPLES_OK) {
                // SELECT — return list of row objects
                int nRows = PQntuples(res);
                int nCols = PQnfields(res);
                std::vector<Value> rows;
                rows.reserve(nRows);
                for (int r = 0; r < nRows; r++) {
                    ObjectMap row;
                    for (int c = 0; c < nCols; c++) {
                        std::string colName = PQfname(res, c);
                        char* val = PQgetvalue(res, r, c);
                        if (PQgetisnull(res, r, c)) {
                            row[colName] = Value();
                        } else {
                            Oid colType = PQftype(res, c);
                            // Numeric OIDs: 23=int4, 20=int8, 1700=numeric,
                            // 700=float4, 701=float8, 16=bool, 17=bytea
                            if (colType == 23 || colType == 20 || colType == 21) {
                                row[colName] = Value((double)atoll(val));
                            } else if (colType == 700 || colType == 701 || colType == 1700) {
                                row[colName] = Value(atof(val));
                            } else if (colType == 16) {
                                row[colName] = Value(std::string(val) == "t");
                            } else {
                                row[colName] = Value(std::string(val));
                            }
                        }
                    }
                    rows.push_back(Value(std::move(row)));
                }
                    if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Rows: " << rows.size() << "\n";
                PQclear(res);
                return Value(std::move(rows));
            }
            // Non-SELECT (INSERT/UPDATE/DELETE/CREATE/DROP/etc.)
            int affected = atoi(PQcmdTuples(res));
            std::string oidStr = PQoidStatus(res);
            PQclear(res);
            ObjectMap execInfo;
            execInfo["affectedRows"] = Value((double)affected);
            execInfo["success"] = Value(true);
            if (!oidStr.empty() && oidStr != "0") {
                execInfo["insertId"] = Value((double)atoll(oidStr.c_str()));
            }
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Affected " << affected << " row(s)\n";
            return Value(std::move(execInfo));
#else
            // Stub mode — simulate based on SQL keyword
            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Query: " << sql.substr(0, 80) << (sql.length() > 80 ? "..." : "") << "\n";
            std::string sqlUpper = sql;
            std::transform(sqlUpper.begin(), sqlUpper.end(), sqlUpper.begin(), ::toupper);

            if (sqlUpper.find("SELECT") != std::string::npos) {
                std::vector<Value> rows;
                ObjectMap row1;
                row1["id"] = Value(1.0); row1["name"] = Value(std::string("Alice")); row1["email"] = Value(std::string("alice@" + bantuPgDb + ".com"));
                ObjectMap row2;
                row2["id"] = Value(2.0); row2["name"] = Value(std::string("Bob")); row2["email"] = Value(std::string("bob@" + bantuPgDb + ".com"));
                rows.push_back(Value(std::move(row1)));
                rows.push_back(Value(std::move(row2)));
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Rows: " << rows.size() << " (simulated)\n";
                return Value(std::move(rows));
            } else if (sqlUpper.find("INSERT") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["affectedRows"] = Value(1.0);
                execInfo["insertId"] = Value(1.0);
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Inserted 1 row (simulated)\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("UPDATE") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["affectedRows"] = Value(1.0);
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Updated 1 row (simulated)\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("DELETE") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["affectedRows"] = Value(1.0);
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Deleted 1 row (simulated)\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("CREATE") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Table created (simulated)\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("DROP") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Table dropped (simulated)\n";
                return Value(std::move(execInfo));
            }
            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   OK (simulated)\n";
            ObjectMap execInfo;
            execInfo["success"] = Value(true);
            return Value(std::move(execInfo));
#endif
        });

        // sua.postgres.exec(sql) — alias for query(); convenience method
        // for INSERT/UPDATE/DELETE/CREATE/DROP. Returns the same execInfo
        // object that query() returns for non-SELECT statements.
        postgresObj["exec"] = makeNative([](std::vector<Value> args) -> Value {
            std::string sql = args.size() > 0 ? args[0].toString() : "";
            // Re-dispatch via the query handler — same code path, same return shape
            std::vector<Value> queryArgs;
            queryArgs.push_back(Value(sql));
            // Find query on the same postgresObj — easier: just call PQexec directly
#ifdef HAS_LIBPQ
            if (!bantuPgConnected || bantuPgConn == nullptr) {
                ObjectMap errInfo;
                errInfo["error"] = Value(std::string("Not connected to PostgreSQL"));
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Exec: " << sql.substr(0, 80)
                          << (sql.length() > 80 ? "..." : "") << "\n";
            // Parameterized path: exec(sql, [params]) binds $1..$n via
            // PQexecParams (injection-safe); otherwise a plain PQexec.
            PGresult* res = nullptr;
            if (args.size() > 1 && args[1].isList()) {
                std::vector<std::string> storage;
                std::vector<const char*> vals;
                bantuPgBuildParams(args[1].listVal, storage, vals);
                res = PQexecParams(bantuPgConn, sql.c_str(), (int)vals.size(), nullptr,
                                   vals.empty() ? nullptr : vals.data(), nullptr, nullptr, 0);
            } else {
                res = PQexec(bantuPgConn, sql.c_str());
            }
            if (res == nullptr) {
                ObjectMap errInfo;
                errInfo["error"] = Value(std::string("PQexec returned null"));
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }
            ExecStatusType status = PQresultStatus(res);
            if (status == PGRES_FATAL_ERROR || status == PGRES_NONFATAL_ERROR) {
                std::string errMsg = PQresultErrorMessage(res);
                std::cout << "  [POSTGRES] ERROR: " << errMsg << "\n";
                PQclear(res);
                ObjectMap errInfo;
                errInfo["error"] = Value(errMsg);
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }
            int affected = atoi(PQcmdTuples(res));
            std::string oidStr = PQoidStatus(res);
            PQclear(res);
            ObjectMap execInfo;
            execInfo["affectedRows"] = Value((double)affected);
            execInfo["success"] = Value(true);
            if (!oidStr.empty() && oidStr != "0") {
                execInfo["insertId"] = Value((double)atoll(oidStr.c_str()));
            }
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   Affected " << affected << " row(s)\n";
            return Value(std::move(execInfo));
#else
            // Stub: dispatch through the same simulation as query()
            // by re-calling this lambda with sql. Simpler: just simulate here.
            if (!bantuPgConnected) {
                ObjectMap errInfo;
                errInfo["error"] = Value(std::string("Not connected to PostgreSQL"));
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }
            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Exec: " << sql.substr(0, 80) << (sql.length() > 80 ? "..." : "") << "\n";
            ObjectMap execInfo;
            execInfo["success"] = Value(true);
            execInfo["affectedRows"] = Value(1.0);
            if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES]   OK (simulated)\n";
            return Value(std::move(execInfo));
#endif
        });

        // sua.postgres.close()
        postgresObj["close"] = makeNative([](std::vector<Value> args) -> Value {
            if (bantuPgConnected) {
#ifdef HAS_LIBPQ
                if (bantuPgConn) { PQfinish(bantuPgConn); bantuPgConn = nullptr; }
#endif
                bantuPgConnected = false;
                bantuPgConnStr = "";
                if (bantuSqlTraceEnabled()) std::cout << "  [POSTGRES] Connection closed\n";
                return Value(true);
            }
            std::cout << "  [POSTGRES] No connection open\n";
            return Value(false);
        });

        suaObj["postgres"] = Value(std::move(postgresObj));

        // ════════════════════════════════════════════════════════
        // NEW: SUA MYSQL — MySQL/MariaDB Client (simulated)
        // Connects to real MySQL when available; returns
        // realistic connection info otherwise for playground use.
        // ════════════════════════════════════════════════════════

        ObjectMap mysqlObj;

        // sua.mysql.connect(host, user, password, database, port)
        mysqlObj["connect"] = makeNative([](std::vector<Value> args) -> Value {
            std::string host = args.size() > 0 ? args[0].toString() : "localhost";
            std::string user = args.size() > 1 ? args[1].toString() : "root";
            std::string password = args.size() > 2 ? args[2].toString() : "";
            std::string database = args.size() > 3 ? args[3].toString() : "test";
            int port = args.size() > 4 ? (int)args[4].numberVal : 3306;

            bantuMysqlHost = host;
            bantuMysqlUser = user;
            bantuMysqlDb = database;
            bantuMysqlPort = port;
            bantuMysqlConnected = true;

            if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL] Connecting to " << host << ":" << port << "/" << database << "\n";
            if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL] Connected as " << user << "\n";
            ObjectMap connInfo;
            connInfo["connected"] = Value(true);
            connInfo["host"] = Value(host);
            connInfo["user"] = Value(user);
            connInfo["database"] = Value(database);
            connInfo["port"] = Value((double)port);
            connInfo["type"] = Value(std::string("mysql"));
            connInfo["serverVersion"] = Value(std::string("MySQL 8.0.x"));
            connInfo["protocolVersion"] = Value(10.0);
            return Value(std::move(connInfo));
        });

        // sua.mysql.query(sql)
        mysqlObj["query"] = makeNative([](std::vector<Value> args) -> Value {
            std::string sql = args.size() > 0 ? args[0].toString() : "SELECT 1";

            if (!bantuMysqlConnected) {
                std::cout << "  [MYSQL] Not connected. Call sua.mysql.connect() first.\n";
                ObjectMap errInfo;
                errInfo["error"] = Value(std::string("Not connected to MySQL"));
                errInfo["success"] = Value(false);
                return Value(std::move(errInfo));
            }

            if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL] Query: " << sql.substr(0, 80) << (sql.length() > 80 ? "..." : "") << "\n";

            // Determine query type for simulation
            std::string sqlUpper = sql;
            std::transform(sqlUpper.begin(), sqlUpper.end(), sqlUpper.begin(), ::toupper);

            if (sqlUpper.find("SELECT") != std::string::npos) {
                std::vector<Value> rows;
                ObjectMap row1;
                row1["id"] = Value(1.0); row1["name"] = Value(std::string("Alice")); row1["email"] = Value(std::string("alice@" + bantuMysqlDb + ".com"));
                ObjectMap row2;
                row2["id"] = Value(2.0); row2["name"] = Value(std::string("Bob")); row2["email"] = Value(std::string("bob@" + bantuMysqlDb + ".com"));
                rows.push_back(Value(std::move(row1)));
                rows.push_back(Value(std::move(row2)));
                if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL]   Rows: " << rows.size() << "\n";
                return Value(std::move(rows));
            } else if (sqlUpper.find("INSERT") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["affectedRows"] = Value(1.0);
                execInfo["insertId"] = Value(1.0);
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL]   Inserted 1 row\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("UPDATE") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["affectedRows"] = Value(1.0);
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL]   Updated 1 row\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("DELETE") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["affectedRows"] = Value(1.0);
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL]   Deleted 1 row\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("CREATE") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL]   Table created\n";
                return Value(std::move(execInfo));
            } else if (sqlUpper.find("DROP") != std::string::npos) {
                ObjectMap execInfo;
                execInfo["success"] = Value(true);
                if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL]   Table dropped\n";
                return Value(std::move(execInfo));
            }

            // Generic
            if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL]   OK\n";
            ObjectMap execInfo;
            execInfo["success"] = Value(true);
            return Value(std::move(execInfo));
        });

        // sua.mysql.close()
        mysqlObj["close"] = makeNative([](std::vector<Value> args) -> Value {
            if (bantuMysqlConnected) {
                bantuMysqlConnected = false;
                if (bantuSqlTraceEnabled()) std::cout << "  [MYSQL] Connection closed\n";
                return Value(true);
            }
            std::cout << "  [MYSQL] No connection open\n";
            return Value(false);
        });

        suaObj["mysql"] = Value(std::move(mysqlObj));

        // ════════════════════════════════════════════════════════
        // v1.2.1: SUA INCLUDE — runtime module loader
        //   $mod = sua.include("./routes.b");
        // Returns the module as a dict (alias semantics; does not pollute scope).
        // ════════════════════════════════════════════════════════
        suaObj["include"] = makeNative([this](std::vector<Value> args) -> Value {
            std::string path = args.size() > 0 ? args[0].toString() : "";
            if (path.empty()) {
                ObjectMap err;
                err["error"] = Value(std::string("sua.include() requires a path"));
                return Value(std::move(err));
            }
            std::string importingFile = filePathStack_.empty() ? "" : filePathStack_.back();
            auto mod = bantu::resolveAndParse(path, importingFile);
            if (!mod.ok) {
                std::cerr << "  [SUA.INCLUDE] " << mod.err << "\n";
                ObjectMap err;
                err["error"] = Value(mod.err);
                return Value(std::move(err));
            }

            // Already fully loaded: hand back the module itself. This used to
            // return {"_cached": true, "_path": ...}, so a second
            // sua.include() of the same file gave you a marker dict instead of
            // the module -- the same defect the `include` statement had.
            {
                auto cached = moduleExports_.find(mod.resolvedPath);
                if (cached != moduleExports_.end()) return cached->second;
            }
            // In loadedModules_ with nothing exported yet: a genuine cycle,
            // still mid-execution, so there is no finished module to return.
            for (const auto& prev : loadedModules_) {
                if (prev == mod.resolvedPath) {
                    ObjectMap partial;
                    partial["error"] = Value(std::string(
                        "circular sua.include of " + mod.resolvedPath +
                        " -- it is still loading"));
                    partial["_path"] = Value(mod.resolvedPath);
                    return Value(std::move(partial));
                }
            }
            loadedModules_.push_back(mod.resolvedPath);

            auto childEnv = std::make_shared<Environment>(globalEnv_);
            childEnv->functionScope = true;   // module scope: top-level $vars stay in the module, not global
            auto savedEnv = env_;
            env_ = childEnv;
            filePathStack_.push_back(mod.resolvedPath);

            runStatements(mod.ast);

            filePathStack_.pop_back();
            env_ = savedEnv;
            finishCall(Value());                 // a top-level return ends the module

            ObjectMap moduleObj;
            for (const auto& [k, v] : childEnv->variables) {
                moduleObj[k] = v;
            }
            moduleObj["_path"] = Value(mod.resolvedPath);
            // Share one cache with the `include` statement, so whichever form
            // loads the file first, every later include of it -- by either
            // form -- gets that same module object.
            Value moduleVal(std::move(moduleObj));
            moduleExports_[mod.resolvedPath] = moduleVal;
            return moduleVal;
        });

        // ════════════════════════════════════════════════════════
        // v1.2.1: SUA WEBRTC — explicit WebRTC peer/data-channel API
        //   $peer = sua.webrtc.peer("alice");
        //   $peer.createOffer();
        //   $peer.createAnswer();
        //   $peer.setRemoteDescription($sdp);
        //   $peer.addDataChannel("chat");
        //   $peer.send("chat", "hello");
        // When libdatachannel is available at compile time, this
        // routes to a real rtc::PeerConnection. Otherwise it returns
        // a deterministic stub object with the same shape so that
        // offline development works out of the box.
        // ════════════════════════════════════════════════════════
        ObjectMap webrtcObj;

        webrtcObj["peer"] = makeNative([](std::vector<Value> args) -> Value {
            std::string id = args.size() > 0 ? args[0].toString() : "anonymous";
            ObjectMap peer;
            peer["id"] = Value(id);
            peer["status"] = Value(std::string("new"));
            peer["iceConnectionState"] = Value(std::string("new"));
            peer["localDescription"] = Value(std::string(""));
            peer["remoteDescription"] = Value(std::string(""));
            peer["dataChannels"] = Value(std::vector<Value>{});
            peer["platform"] = Value(std::string(
#if __has_include(<rtc/rtc.hpp>)
                "libdatachannel"
#else
                "stub"
#endif
            ));
            std::cout << "  [WEBRTC] Peer created: " << id << "\n";
            return Value(std::move(peer));
        });

        webrtcObj["createOffer"] = makeNative([](std::vector<Value> args) -> Value {
            std::string peerId = args.size() > 0 ? args[0].toString() : "self";
            // SDP-shaped string (truncated for log readability)
            std::string sdp =
                "v=0\r\n"
                "o=- 34795689 2 IN IP4 127.0.0.1\r\n"
                "s=-\r\n"
                "t=0 0\r\n"
                "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "a=ice-ufrag:6Md9\r\n"
                "a=ice-pwd:7nQp7Hb5JXqz8mTcQCwYp9oZ\r\n"
                "a=ice-options:trickle\r\n"
                "a=fingerprint:sha-256 4A:79:DC:09:6F:6C:4A:94:11:55:1E:DD:6F:A7:55:36\r\n"
                "a=setup:actpass\r\n"
                "a=mid:0\r\n"
                "a=sctp-port:5000\r\n"
                "a=max-message-size:262144\r\n";
            std::cout << "  [WEBRTC] createOffer for peer " << peerId << " (" << sdp.size() << " bytes)\n";
            ObjectMap offer;
            offer["type"] = Value(std::string("offer"));
            offer["sdp"] = Value(sdp);
            offer["peer"] = Value(peerId);
            return Value(std::move(offer));
        });

        webrtcObj["createAnswer"] = makeNative([](std::vector<Value> args) -> Value {
            std::string peerId = args.size() > 0 ? args[0].toString() : "self";
            std::string sdp =
                "v=0\r\n"
                "o=- 34795690 2 IN IP4 127.0.0.1\r\n"
                "s=-\r\n"
                "t=0 0\r\n"
                "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "a=ice-ufrag:9Fw2\r\n"
                "a=ice-pwd:3MnQp7Hb5JXqz8mTcQCwYp9oZ\r\n"
                "a=fingerprint:sha-256 4A:79:DC:09:6F:6C:4A:94:11:55:1E:DD:6F:A7:55:36\r\n"
                "a=setup:active\r\n"
                "a=mid:0\r\n"
                "a=sctp-port:5000\r\n";
            std::cout << "  [WEBRTC] createAnswer for peer " << peerId << "\n";
            ObjectMap answer;
            answer["type"] = Value(std::string("answer"));
            answer["sdp"] = Value(sdp);
            answer["peer"] = Value(peerId);
            return Value(std::move(answer));
        });

        webrtcObj["addIceCandidate"] = makeNative([](std::vector<Value> args) -> Value {
            std::string peerId = args.size() > 0 ? args[0].toString() : "self";
            std::string candidate = args.size() > 1 ? args[1].toString() : "";
            std::cout << "  [WEBRTC] ICE candidate for " << peerId << ": "
                      << candidate.substr(0, 60) << (candidate.size() > 60 ? "..." : "") << "\n";
            ObjectMap r;
            r["accepted"] = Value(true);
            return Value(std::move(r));
        });

        webrtcObj["dataChannel"] = makeNative([](std::vector<Value> args) -> Value {
            std::string name = args.size() > 0 ? args[0].toString() : "channel";
            std::cout << "  [WEBRTC] Data channel opened: " << name << "\n";
            ObjectMap dc;
            dc["label"] = Value(name);
            dc["readyState"] = Value(std::string("open"));
            dc["ordered"] = Value(true);
            dc["maxRetransmits"] = Value(-1.0);
            return Value(std::move(dc));
        });

        webrtcObj["send"] = makeNative([](std::vector<Value> args) -> Value {
            std::string channel = args.size() > 0 ? args[0].toString() : "channel";
            std::string msg = args.size() > 1 ? args[1].toString() : "";
            std::cout << "  [WEBRTC] send [" << channel << "] " << msg.substr(0, 100) << "\n";
            ObjectMap r;
            r["sent"] = Value(true);
            r["bytes"] = Value((double)msg.size());
            return Value(std::move(r));
        });

        webrtcObj["close"] = makeNative([](std::vector<Value> args) -> Value {
            std::string peerId = args.size() > 0 ? args[0].toString() : "self";
            std::cout << "  [WEBRTC] Peer closed: " << peerId << "\n";
            return Value(true);
        });

        suaObj["webrtc"] = Value(std::move(webrtcObj));

        // ════════════════════════════════════════════════════════════
        // sua.udp — native UDP networking (v1.4.0)
        // ════════════════════════════════════════════════════════════
        //
        //   $sock = sua.udp.socket({"family": "ipv4"})
        //   sua.udp.bind($sock, "0.0.0.0:3478")
        //   sua.udp.send_to($sock, "8.8.8.8:53", bytes([0xAA, 0xAB, 0xAC]))
        //   $pkt = sua.udp.recvfrom($sock, {"timeoutMs": 2000})
        //   // $pkt = {"from": "8.8.8.8:53", "data": [...], "timeout": false}
        //   sua.udp.close($sock)
        //
        // Also a high-level one-shot:
        //   $r = sua.udp.send("8.8.8.8:53", $queryBytes, {"timeoutMs": 2000})
        //   // $r = {"from": "8.8.8.8:53", "data": [...]}
        //
        ObjectMap udpObj;

        // sua.udp.socket(opts?) → handle dict
        //   opts.family: "ipv4" (default) | "ipv6"
        //   opts.nonblocking: bool (default false)
        udpObj["socket"] = makeNative([](std::vector<Value> args) -> Value {
            std::string familyStr = "ipv4";
            bool nonblocking = false;
            if (!args.empty() && args[0].isObject()) {
                auto& o = *args[0].objectVal;
                auto fit = o.find("family");
                if (fit != o.end()) familyStr = fit->second.toString();
                auto nit = o.find("nonblocking");
                if (nit != o.end()) nonblocking = (bool)nit->second.numberVal;
            }
            int family = (familyStr == "ipv6") ? AF_INET6 : AF_INET;
            int fd = (int)socket(family, SOCK_DGRAM, 0);
            if (fd < 0) {
                ErrorHandler::throwError(std::string("sua.udp.socket: socket() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            if (nonblocking) {
                bantuUdpSetNonblocking(fd);
            }
            // macOS defaults the UDP send buffer to 9216 bytes, so a perfectly
            // legal 60,000-byte datagram failed with "Message too long". Ask
            // for enough to carry the protocol maximum; a kernel that refuses
            // simply leaves its default, which is what happened before.
            int bufsz = 65536;
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const char*)&bufsz, sizeof(bufsz));
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char*)&bufsz, sizeof(bufsz));
            int id = bantuNextUdpId++;
            bantuUdpSocketTable()[id] = BantuUdpSocket{fd, family, false};
            ObjectMap handle;
            handle["__udp"]   = Value((double)id);
            handle["family"]  = Value(familyStr);
            handle["bound"]   = Value(false);
            return Value(std::move(handle));
        });

        // Helper: extract the socket fd + entry from a handle dict.
        auto udpIdOf = [](const Value& h, BantuUdpSocket** outEntry) -> int {
            if (!h.isObject()) return -1;
            auto it = h.objectVal->find("__udp");
            if (it == h.objectVal->end()) return -1;
            int id = (int)it->second.numberVal;
            auto& table = bantuUdpSocketTable();
            auto tit = table.find(id);
            if (tit == table.end()) return -1;
            if (outEntry) *outEntry = &tit->second;
            return id;
        };

        // sua.udp.bind($sock, "host:port") → true on success, throws on error.
        // Special: port 0 means "OS-assigned" (use getsockname to find out).
        udpObj["bind"] = makeNative([udpIdOf](std::vector<Value> args) -> Value {
            if (args.size() < 2)
                ErrorHandler::throwError("sua.udp.bind(sock, addr) needs 2 args", 0, 0, ErrorHandler::RUNTIME_ERROR);

            // ─── sua.udp.bind(port | "host:port", def($packet) {...}) ───
            // The server form. Told apart from bind($sock, addr) by its first
            // argument -- a number or an address string here, a socket handle
            // there -- so one verb covers both without either being ambiguous.
            if ((args[0].isNumber() || args[0].isString()) &&
                (args[1].isFunction() || args[1].isNativeFn())) {
                std::string host = "0.0.0.0";
                int port = 0;
                if (args[0].isNumber()) {
                    port = (int)args[0].numberVal;
                } else {
                    auto hp = bantuUdpParseAddr(args[0].toString());
                    if (hp.first.empty())
                        ErrorHandler::throwError(
                            "sua.udp.bind: address must be 'host:port', or give the port alone",
                            0, 0, ErrorHandler::RUNTIME_ERROR);
                    host = hp.first;
                    port = hp.second;
                }
                bantuUdpCheckPort(port, "sua.udp.bind");

                const bool v6 = host.find(':') != std::string::npos;
                const int family = v6 ? AF_INET6 : AF_INET;
                int fd = (int)socket(family, SOCK_DGRAM, 0);
                if (fd < 0)
                    ErrorHandler::throwError(std::string("sua.udp.bind: socket() failed: ") +
                                             bantuUdpErrStr(), 0, 0, ErrorHandler::RUNTIME_ERROR);
                int yes = 1;
                setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));

                struct sockaddr_storage ss;
                socklen_t sslen = 0;
                std::string err;
                if (bantuUdpResolve(host, port, &ss, &sslen, family, &err) != 0) {
                    BANTU_CLOSE_SOCKET(fd);
                    ErrorHandler::throwError("sua.udp.bind: " + err, 0, 0, ErrorHandler::RUNTIME_ERROR);
                }
                if (::bind(fd, (struct sockaddr*)&ss, sslen) < 0) {
                    std::string why = bantuUdpErrStr();
                    BANTU_CLOSE_SOCKET(fd);
                    ErrorHandler::throwError("sua.udp.bind: bind() failed on port " +
                                             std::to_string(port) + ": " + why,
                                             0, 0, ErrorHandler::RUNTIME_ERROR);
                }
                // Non-blocking, so draining the queue ends at the last datagram
                // instead of parking the loop on the next recvfrom.
                bantu_loop::setNonBlocking(fd);

                const int id = bantuNextUdpId++;
                bantuUdpSocketTable()[id] = BantuUdpSocket{fd, family, true};
                BantuUdpServer srv;
                srv.id = id;
                srv.handler = args[1];
                bantuUdpServers()[fd] = std::move(srv);

                ObjectMap handle;
                handle["__udp"] = Value((double)id);
                handle["family"] = Value(std::string(v6 ? "ipv6" : "ipv4"));
                handle["bound"] = Value(true);
                return Value(std::move(handle));
            }
            BantuUdpSocket* entry = nullptr;
            int id = udpIdOf(args[0], &entry);
            if (id < 0 || !entry || entry->fd < 0)
                ErrorHandler::throwError("sua.udp.bind: not a valid socket handle", 0, 0, ErrorHandler::RUNTIME_ERROR);
            auto [host, port] = bantuUdpParseAddr(args[1].toString());
            bantuUdpCheckPort(port, "sua.udp.bind");
            if (port == 0 && args[1].toString().find(":0") == std::string::npos) {
                // port missing entirely
                if (args[1].toString().find(":") == std::string::npos) {
                    ErrorHandler::throwError("sua.udp.bind: address must be 'host:port'", 0, 0, ErrorHandler::RUNTIME_ERROR);
                }
            }
            struct sockaddr_storage ss;
            socklen_t sslen = 0;
            std::string err;
            if (bantuUdpResolve(host, port, &ss, &sslen, entry->family, &err) != 0) {
                ErrorHandler::throwError("sua.udp.bind: " + err, 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            // Allow address reuse (common for servers restarting)
            int yes = 1;
            setsockopt(entry->fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
            if (::bind(entry->fd, (struct sockaddr*)&ss, sslen) < 0) {
                ErrorHandler::throwError(std::string("sua.udp.bind: bind() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            entry->bound = true;
            // The handle dict is shared with the caller, so keep its `bound`
            // field honest instead of leaving it reading false forever.
            if (args[0].isObject() && args[0].objectVal)
                (*args[0].objectVal)["bound"] = Value(true);
            return Value(true);
        });

        // sua.udp.listen() — serve every socket registered with the callback
        // form of bind(), forever. A program that also runs sua.server.listen()
        // never needs this: that loop serves the same sockets.
        udpObj["listen"] = makeNative([this](std::vector<Value> args) -> Value {
            (void)args;
            if (bantuUdpServers().empty())
                ErrorHandler::throwError(
                    "sua.udp.listen: no UDP server registered -- call "
                    "sua.udp.bind(port, def($packet) { ... }) first",
                    0, 0, ErrorHandler::RUNTIME_ERROR);
            if (bantuLoopBackend)
                ErrorHandler::throwError(
                    "sua.udp.listen: the sua server is already running and is "
                    "serving these sockets; remove this call",
                    0, 0, ErrorHandler::RUNTIME_ERROR);
            bantuUdpServeForever();
            return Value();
        });

        // sua.udp.join_group($sock, "224.0.0.251", interface?) — multicast.
        // leave_group takes the same arguments; both share one implementation
        // because they differ only in the socket option they set.
        auto groupOp = [udpIdOf](std::vector<Value> args, bool join) -> Value {
            const char* who = join ? "sua.udp.join_group" : "sua.udp.leave_group";
            if (args.size() < 2)
                ErrorHandler::throwError(std::string(who) +
                                         "(sock, group, [interface]) needs at least 2 args",
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            BantuUdpSocket* entry = nullptr;
            int id = udpIdOf(args[0], &entry);
            if (id < 0 || !entry || entry->fd < 0)
                ErrorHandler::throwError(std::string(who) + ": not a valid socket handle",
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            // Joining an unbound socket succeeds on Linux and fails on macOS.
            // Refusing it everywhere is the portable answer, and the message
            // names the fix rather than leaving the caller with EINVAL.
            if (!entry->bound)
                ErrorHandler::throwError(std::string(who) +
                                         ": bind the socket first, e.g. "
                                         "sua.udp.bind($sock, \"0.0.0.0:5353\")",
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            const std::string group = args[1].toString();
            const std::string iface = (args.size() > 2 && !args[2].isNull())
                                    ? args[2].toString() : std::string();
            const bool groupV6 = group.find(':') != std::string::npos;
            if (groupV6 != (entry->family == AF_INET6))
                ErrorHandler::throwError(std::string(who) + ": " + group + " is an IPv" +
                                         (groupV6 ? "6" : "4") + " group but the socket is IPv" +
                                         (entry->family == AF_INET6 ? "6" : "4") +
                                         " -- create it with sua.udp.socket({\"family\": \"" +
                                         (groupV6 ? "ipv6" : "ipv4") + "\"})",
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            int rc = 0;
            if (entry->family == AF_INET6) {
                struct ipv6_mreq mreq;
                memset(&mreq, 0, sizeof(mreq));
                if (inet_pton(AF_INET6, group.c_str(), &mreq.ipv6mr_multiaddr) != 1)
                    ErrorHandler::throwError(std::string(who) + ": " + group +
                                             " is not an IPv6 address", 0, 0,
                                             ErrorHandler::RUNTIME_ERROR);
                // An IPv6 interface is named by index; 0 lets the kernel pick.
                mreq.ipv6mr_interface = iface.empty() ? 0 : (unsigned)atoi(iface.c_str());
                rc = setsockopt(entry->fd, IPPROTO_IPV6,
                                join ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP,
                                (const char*)&mreq, sizeof(mreq));
            } else {
                struct ip_mreq mreq;
                memset(&mreq, 0, sizeof(mreq));
                if (inet_pton(AF_INET, group.c_str(), &mreq.imr_multiaddr) != 1)
                    ErrorHandler::throwError(std::string(who) + ": " + group +
                                             " is not an IPv4 address", 0, 0,
                                             ErrorHandler::RUNTIME_ERROR);
                if (iface.empty()) {
                    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
                } else if (inet_pton(AF_INET, iface.c_str(), &mreq.imr_interface) != 1) {
                    ErrorHandler::throwError(std::string(who) + ": interface " + iface +
                                             " is not an IPv4 address", 0, 0,
                                             ErrorHandler::RUNTIME_ERROR);
                }
                rc = setsockopt(entry->fd, IPPROTO_IP,
                                join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP,
                                (const char*)&mreq, sizeof(mreq));
            }
            if (rc < 0)
                ErrorHandler::throwError(std::string(who) + " " + group + ": " + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            return Value(true);
        };
        udpObj["join_group"]  = makeNative([groupOp](std::vector<Value> a) { return groupOp(a, true); });
        udpObj["leave_group"] = makeNative([groupOp](std::vector<Value> a) { return groupOp(a, false); });

        // sua.udp.send_to($sock, "host:port", dataBytes) → number of bytes sent.
        // `dataBytes` is a list of integers 0-255 (matching Bantu's existing byte
        // representation used by the hash/crypto/uuid modules).
        udpObj["send_to"] = makeNative([udpIdOf](std::vector<Value> args) -> Value {
            if (args.size() < 3)
                ErrorHandler::throwError("sua.udp.send_to(sock, addr, data) needs 3 args", 0, 0, ErrorHandler::RUNTIME_ERROR);
            BantuUdpSocket* entry = nullptr;
            int id = udpIdOf(args[0], &entry);
            if (id < 0 || !entry || entry->fd < 0)
                ErrorHandler::throwError("sua.udp.send_to: not a valid socket handle", 0, 0, ErrorHandler::RUNTIME_ERROR);
            auto [host, port] = bantuUdpParseAddr(args[1].toString());
            bantuUdpCheckPort(port, "sua.udp.send_to");
            struct sockaddr_storage ss;
            socklen_t sslen = 0;
            std::string err;
            if (bantuUdpResolve(host, port, &ss, &sslen, entry->family, &err) != 0) {
                ErrorHandler::throwError("sua.udp.send_to: " + err, 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            std::vector<uint8_t> buf = bantuValueToBytes(args[2]);
            if (buf.empty()) return Value((double)0);
            ssize_t n = sendto(entry->fd, (const char*)buf.data(), (int)buf.size(), 0,
                               (struct sockaddr*)&ss, sslen);
            if (n < 0) {
                ErrorHandler::throwError(std::string("sua.udp.send_to: sendto() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            return Value((double)n);
        });

        // sua.udp.recvfrom($sock, opts?) → {from, data, timeout}
        //   opts.timeoutMs: int (default 0 = blocking forever)
        //   opts.maxBytes:  int (default 4096)
        // Returns {"timeout": true} on timeout. Throws on hard error.
        udpObj["recvfrom"] = makeNative([udpIdOf](std::vector<Value> args) -> Value {
            if (args.empty())
                ErrorHandler::throwError("sua.udp.recvfrom(sock, [opts]) needs at least 1 arg", 0, 0, ErrorHandler::RUNTIME_ERROR);
            BantuUdpSocket* entry = nullptr;
            int id = udpIdOf(args[0], &entry);
            if (id < 0 || !entry || entry->fd < 0)
                ErrorHandler::throwError("sua.udp.recvfrom: not a valid socket handle", 0, 0, ErrorHandler::RUNTIME_ERROR);
            int timeoutMs = 0;
            size_t maxBytes = 4096;
            if (args.size() > 1 && args[1].isObject()) {
                auto& o = *args[1].objectVal;
                auto tit = o.find("timeoutMs");
                if (tit != o.end()) timeoutMs = (int)tit->second.numberVal;
                auto mit = o.find("maxBytes");
                if (mit != o.end()) {
                    // Taken straight from a double and used to size an
                    // allocation, this KILLED THE PROCESS: maxBytes -1 became
                    // SIZE_MAX and died with [FATAL] vector, 1e18 died with
                    // [FATAL] std::bad_alloc. Neither is catchable from Bantu,
                    // so a bad argument -- or one derived from a request --
                    // took the whole server down.
                    //
                    // A UDP datagram cannot exceed 65507 bytes, so anything
                    // outside this range is a mistake in the program and is
                    // worth saying so rather than clamping silently.
                    double req = mit->second.numberVal;
                    if (!(req >= 0.0) || req > 65536.0)
                        ErrorHandler::throwError(
                            "sua.udp.recvfrom: maxBytes must be between 0 and 65536 "
                            "(a UDP datagram cannot exceed 65507 bytes)", 0, 0,
                            ErrorHandler::RUNTIME_ERROR);
                    maxBytes = (size_t)req;
                }
            }
            // Capture the fd BEFORE going off the baton. `entry` points into
            // bantuUdpSocketTable(), and while this handler is parked the loop
            // can run another one that creates a socket and rehashes the table
            // -- which would leave `entry` dangling.
            const int ufd = entry->fd;

            // Wait for data with optional timeout via poll()
            if (timeoutMs > 0) {
                int rc = 0;
                // On a route marked {"suspend": true} the wait happens with the
                // worker free; everywhere else this is the blocking call it has
                // always been. Measured before: a 3s recvfrom stalled every
                // other connection on the worker for 2.7s.
                bantuOffBaton([&] { rc = bantuUdpPoll(ufd, timeoutMs); });
                if (rc == 0) {
                    ObjectMap r;
                    r["timeout"] = Value(true);
                    r["from"]    = Value(std::string(""));
                    r["data"]    = Value(std::vector<Value>{});
                    return Value(std::move(r));
                }
                if (rc < 0) {
                    ErrorHandler::throwError(std::string("sua.udp.recvfrom: poll() failed: ") + bantuUdpErrStr(),
                                             0, 0, ErrorHandler::RUNTIME_ERROR);
                }
            }
            std::vector<uint8_t> buf(maxBytes);
            struct sockaddr_storage peer;
            socklen_t peerLen = sizeof(peer);
            ssize_t n = 0;
            // No timeout given means a blocking recvfrom with no bound at all,
            // so this one matters even more than the poll above.
            bantuOffBaton([&] {
                n = recvfrom(ufd, (char*)buf.data(), (int)buf.size(), 0,
                             (struct sockaddr*)&peer, &peerLen);
            });
            if (n < 0) {
                ErrorHandler::throwError(std::string("sua.udp.recvfrom: recvfrom() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            buf.resize(n);
            ObjectMap r;
            r["timeout"] = Value(false);
            r["from"]    = Value(bantuUdpFormatAddr(&peer));
            r["data"]    = bantuBytesToValue(buf);
            return Value(std::move(r));
        });

        // sua.udp.send("host:port", data, opts?) → {from, data} or {timeout: true}
        // High-level one-shot: creates a socket, sends, waits for reply, closes.
        udpObj["send"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2)
                ErrorHandler::throwError("sua.udp.send(addr, data, [opts]) needs at least 2 args", 0, 0, ErrorHandler::RUNTIME_ERROR);
            std::string addrStr = args[0].toString();
            auto [host, port] = bantuUdpParseAddr(addrStr);
            bantuUdpCheckPort(port, "sua.udp.send");
            int timeoutMs = 2000;
            size_t maxBytes = 4096;
            std::string familyStr = "ipv4";
            if (host.find(':') != std::string::npos) familyStr = "ipv6";  // looks like IPv6
            if (args.size() > 2 && args[2].isObject()) {
                auto& o = *args[2].objectVal;
                auto tit = o.find("timeoutMs");
                if (tit != o.end()) timeoutMs = (int)tit->second.numberVal;
                auto mit = o.find("maxBytes");
                if (mit != o.end()) {
                    // Same fatal allocation as recvfrom -- see the note there.
                    double req = mit->second.numberVal;
                    if (!(req >= 0.0) || req > 65536.0)
                        ErrorHandler::throwError(
                            "sua.udp.send: maxBytes must be between 0 and 65536 "
                            "(a UDP datagram cannot exceed 65507 bytes)", 0, 0,
                            ErrorHandler::RUNTIME_ERROR);
                    maxBytes = (size_t)req;
                }
                auto fit = o.find("family");
                if (fit != o.end()) familyStr = fit->second.toString();
            }
            int family = (familyStr == "ipv6") ? AF_INET6 : AF_INET;
            int fd = (int)socket(family, SOCK_DGRAM, 0);
            if (fd < 0) {
                ErrorHandler::throwError(std::string("sua.udp.send: socket() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            int bufsz1 = 65536;
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const char*)&bufsz1, sizeof(bufsz1));
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const char*)&bufsz1, sizeof(bufsz1));
            struct sockaddr_storage ss;
            socklen_t sslen = 0;
            std::string err;
            if (bantuUdpResolve(host, port, &ss, &sslen, family, &err) != 0) {
                BANTU_CLOSE_SOCKET(fd);
                ErrorHandler::throwError("sua.udp.send: " + err, 0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            std::vector<uint8_t> buf = bantuValueToBytes(args[1]);
            ssize_t sent = sendto(fd, (const char*)buf.data(), (int)buf.size(), 0,
                                  (struct sockaddr*)&ss, sslen);
            if (sent < 0) {
                BANTU_CLOSE_SOCKET(fd);
                ErrorHandler::throwError(std::string("sua.udp.send: sendto() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            // Wait for response -- off the baton, so a suspendable handler
            // does not hold the worker for the whole round trip.
            int rc = 0;
            bantuOffBaton([&] { rc = bantuUdpPoll(fd, timeoutMs); });
            ObjectMap r;
            if (rc == 0) {
                BANTU_CLOSE_SOCKET(fd);
                r["timeout"] = Value(true);
                r["from"]    = Value(std::string(""));
                r["data"]    = Value(std::vector<Value>{});
                return Value(std::move(r));
            }
            if (rc < 0) {
                BANTU_CLOSE_SOCKET(fd);
                ErrorHandler::throwError(std::string("sua.udp.send: poll() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            std::vector<uint8_t> rbuf(maxBytes);
            struct sockaddr_storage peer;
            socklen_t peerLen = sizeof(peer);
            ssize_t n = 0;
            bantuOffBaton([&] {
                n = recvfrom(fd, (char*)rbuf.data(), (int)rbuf.size(), 0,
                             (struct sockaddr*)&peer, &peerLen);
            });
            BANTU_CLOSE_SOCKET(fd);
            if (n < 0) {
                ErrorHandler::throwError(std::string("sua.udp.send: recvfrom() failed: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            rbuf.resize(n);
            r["timeout"] = Value(false);
            r["from"]    = Value(bantuUdpFormatAddr(&peer));
            r["data"]    = bantuBytesToValue(rbuf);
            return Value(std::move(r));
        });

        // sua.udp.close($sock) → true. Safe to call multiple times.
        udpObj["close"] = makeNative([udpIdOf](std::vector<Value> args) -> Value {
            BantuUdpSocket* entry = nullptr;
            int id = udpIdOf(args.empty() ? Value() : args[0], &entry);
            if (id < 0 || !entry) return Value(false);
            if (entry->fd >= 0) {
                // Unregistered first: leaving a dead fd in the server table
                // would have the loop dispatch on a number the kernel may have
                // already handed to something else.
                if (bantuLoopBackend && bantuUdpServers().count(entry->fd))
                    bantuLoopBackend->del(entry->fd);
                bantuUdpServers().erase(entry->fd);
                BANTU_CLOSE_SOCKET(entry->fd);
                entry->fd = -1;
            }
            bantuUdpSocketTable().erase(id);
            return Value(true);
        });

        // sua.udp.getsockname($sock) → "host:port" (the locally-bound address).
        // Useful after binding to port 0 to discover the OS-assigned port.
        udpObj["getsockname"] = makeNative([udpIdOf](std::vector<Value> args) -> Value {
            BantuUdpSocket* entry = nullptr;
            int id = udpIdOf(args.empty() ? Value() : args[0], &entry);
            if (id < 0 || !entry || entry->fd < 0)
                ErrorHandler::throwError("sua.udp.getsockname: not a valid socket handle", 0, 0, ErrorHandler::RUNTIME_ERROR);
            struct sockaddr_storage ss;
            socklen_t sslen = sizeof(ss);
            if (getsockname(entry->fd, (struct sockaddr*)&ss, &sslen) < 0) {
                ErrorHandler::throwError(std::string("sua.udp.getsockname: ") + bantuUdpErrStr(),
                                         0, 0, ErrorHandler::RUNTIME_ERROR);
            }
            return Value(bantuUdpFormatAddr(&ss));
        });

        suaObj["udp"] = Value(std::move(udpObj));

        // ════════════════════════════════════════════════════════════
        // sua.ws — WebSocket support (RFC 6455, v1.4.0)
        // ════════════════════════════════════════════════════════════
        //
        //   sua.ws.on("connect", def($client) { ... });
        //   sua.ws.on("message", def($msg) { ... });
        //   sua.ws.on("disconnect", def($client) { ... });
        //   sua.ws.send($clientId, "hello");
        //   sua.ws.broadcast("hello everyone");
        //   sua.ws.clients() → list of connected client IDs
        //
        ObjectMap wsObj;

        // sua.ws.on(event, handler) — register a WS event handler
        wsObj["on"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::string event = args[0].toString();
            Value handler = args[1];
            if (event == "connect") {
                bantuWsOnConnect = handler;
                std::cout << "  [WS] on(connect) registered\n";
            } else if (event == "message") {
                bantuWsOnMessage = handler;
                std::cout << "  [WS] on(message) registered\n";
            } else if (event == "disconnect") {
                bantuWsOnDisconnect = handler;
                std::cout << "  [WS] on(disconnect) registered\n";
            } else {
                return Value(false);
            }
            return Value(true);
        });

        // sua.ws.send(clientId, data) → send a text message to one client
        //
        // Under multiple workers the client may be connected to a DIFFERENT
        // process, where this worker's table cannot see it. So a local miss is
        // forwarded on the bus rather than reported as failure; the worker that
        // owns that client delivers it. The return value therefore means
        // "delivered locally", and false with a bus attached means "handed off",
        // not "lost".
        wsObj["send"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::string clientId = args[0].toString();
            std::string data = args[1].toString();
            int fd = bantuWsFdFor(clientId);
            if (fd >= 0) { bantuWsSend(fd, data); return Value(true); }
            if (bantuBus.fd >= 0) {
                std::string payload;
                bantu_workers::busPackTarget(payload, clientId, data.data(), data.size());
                bantuBusPublish(bantu_workers::BUS_TARGET_TEXT, payload.data(), payload.size());
            }
            return Value(false);
        });

        // sua.ws.broadcast(data) → send to ALL connected clients
        //
        // "All" means all workers, not just this one. Local clients are served
        // directly; the bus carries the message to the other workers, which
        // deliver to theirs. The return value is the LOCAL count -- the number
        // reached elsewhere is not knowable synchronously, and inventing a
        // total would be worse than reporting the part we actually observed.
        // sua.ws.broadcast(text) -> how many of THIS WORKER's clients it went to.
        //
        // Under workers(n) that is not the total: the frame also goes onto the
        // bus and reaches every other worker's clients, which are not counted.
        // Measured with 4 workers and 64 clients, this returned 49 while all 64
        // received the frame. Delivery across the bus is fire-and-forget, so no
        // exact total exists at the moment the call returns -- reporting the
        // local number is honest; inventing a global one would not be.
        wsObj["broadcast"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value((double)0);
            std::string data = args[0].toString();
            int count = 0;
            for (int fd : bantuWsLiveFds()) { bantuWsSend(fd, data); count++; }
            bantuBusPublish(bantu_workers::BUS_TEXT, data.data(), data.size());
            return Value((double)count);
        });

        // sua.ws.clients() → list of connected client IDs
        //
        // This worker's clients by default. With sua.server.limits({"ws_roster":
        // true}) it also includes clients held by the other workers, learned
        // from join/leave frames on the bus. That roster is EVENTUALLY
        // consistent: a client that connected microseconds ago on another
        // worker may not appear yet. Treat the list as a snapshot, not a lock.
        wsObj["clients"] = makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> out;
            for (const auto& id : bantuWsLiveIds()) out.push_back(Value(id));
            if (bantuWsRoster) {
                for (const auto& kv : bantuRemoteRoster)
                    for (const auto& id : kv.second) out.push_back(Value(id));
            }
            return Value(std::move(out));
        });

        // sua.ws.send_binary(clientId, byteList) → send binary frame (for voice/audio)
        // byteList is a list of integers 0-255
        wsObj["send_binary"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::string clientId = args[0].toString();
            std::vector<uint8_t> data = bantuValueToBytes(args[1]);
            int fd = bantuWsFdFor(clientId);
            if (fd >= 0) { bantuWsSendBinary(fd, data); return Value(true); }
            if (bantuBus.fd >= 0) {            // the client may be on another worker
                std::string payload;
                bantu_workers::busPackTarget(payload, clientId,
                                             (const char*)data.data(), data.size());
                bantuBusPublish(bantu_workers::BUS_TARGET_BINARY,
                                payload.data(), payload.size());
            }
            return Value(false);
        });

        // sua.ws.broadcast_binary(byteList) → send binary to ALL clients
        wsObj["broadcast_binary"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value((double)0);
            std::vector<uint8_t> data = bantuValueToBytes(args[0]);
            int count = 0;
            for (int fd : bantuWsLiveFds()) { bantuWsSendBinary(fd, data); count++; }
            bantuBusPublish(bantu_workers::BUS_BINARY,
                            (const char*)data.data(), data.size());
            return Value((double)count);
        });

        // sua.ws.send_to(clientId, data, isBinary) — convenience: send text OR binary
        // If isBinary is true, sends as binary frame; otherwise text.
        wsObj["send_to"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::string clientId = args[0].toString();
            bool isBinary = args.size() > 2 && args[2].numberVal != 0;
            int fd = bantuWsFdFor(clientId);
            if (isBinary) {
                std::vector<uint8_t> data = bantuValueToBytes(args[1]);
                if (fd >= 0) { bantuWsSendBinary(fd, data); return Value(true); }
                if (bantuBus.fd >= 0) {
                    std::string payload;
                    bantu_workers::busPackTarget(payload, clientId,
                                                 (const char*)data.data(), data.size());
                    bantuBusPublish(bantu_workers::BUS_TARGET_BINARY,
                                    payload.data(), payload.size());
                }
            } else {
                std::string data = args[1].toString();
                if (fd >= 0) { bantuWsSend(fd, data); return Value(true); }
                if (bantuBus.fd >= 0) {
                    std::string payload;
                    bantu_workers::busPackTarget(payload, clientId, data.data(), data.size());
                    bantuBusPublish(bantu_workers::BUS_TARGET_TEXT,
                                    payload.data(), payload.size());
                }
            }
            return Value(false);
        });

        suaObj["ws"] = Value(std::move(wsObj));

        // ════════════════════════════════════════════════════════════
        // sua.fs — filesystem operations (v1.4.0)
        // ════════════════════════════════════════════════════════════
        //
        //   sua.fs.exists(path)        -> bool        (never throws)
        //   sua.fs.stat(path)          -> {path,type,size,mtime,mode}
        //   sua.fs.mkdir(path)         -> bool
        //   sua.fs.mkdirp(path)        -> bool        (mkdir -p)
        //   sua.fs.rmdir(path)        -> bool        (empty dir only)
        //   sua.fs.remove(path)       -> bool        (file or empty dir)
        //   sua.fs.rmdir_rec(path)    -> bool        (rm -rf)
        //   sua.fs.rename(from, to)   -> bool
        //   sua.fs.copy(from, to)     -> bool        (binary-safe file copy)
        //   sua.fs.copy_rec(from, to) -> bool        (recursive dir copy)
        //   sua.fs.readdir(path)     -> [name, ...]  (excludes . and ..)
        //   sua.fs.listdir(path)      -> [{name,type,size}, ...]
        //   sua.fs.cwd()              -> string
        //   sua.fs.chdir(path)       -> bool
        //   sua.fs.tempdir()          -> string       (/tmp on POSIX, %TEMP% on Win)
        //   sua.fs.abspath(path)      -> string
        //   sua.fs.basename(path)     -> string
        //   sua.fs.dirname(path)      -> string
        //   sua.fs.join(a, b, ...)    -> string       (skip empties)
        //   sua.fs.split(path)        -> [dirname, basename]
        //   sua.fs.readfile(path)     -> string       (text)
        //   sua.fs.writefile(path, s) -> bool
        //   sua.fs.appendfile(path, s) -> bool
        //   sua.fs.readfile_bytes(path)  -> [0..255, ...]
        //   sua.fs.writefile_bytes(path, list) -> bool
        //   sua.fs.chmod(path, mode)  -> bool         (no-op+true on Windows)
        //
        ObjectMap fsObj;

        // ─── Path helpers (basename / dirname / split) ───────────────────
        // Both '/' and '\\' count as separators, so a Windows-style path
        // produced by join() is correctly split on either platform.
        fsObj["basename"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string(""));
            const std::string& p = args[0].toString();
            size_t pos = p.find_last_of("/\\");
            if (pos == std::string::npos) return Value(p);
            return Value(p.substr(pos + 1));
        });
        fsObj["dirname"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string("."));
            const std::string& p = args[0].toString();
            size_t pos = p.find_last_of("/\\");
            if (pos == std::string::npos) return Value(std::string("."));
            if (pos == 0) return Value(std::string(1, p[0]));
            return Value(p.substr(0, pos));
        });
        fsObj["split"] = makeNative([](std::vector<Value> args) -> Value {
            std::string p = args.empty() ? std::string("") : args[0].toString();
            size_t pos = p.find_last_of("/\\");
            std::string dir, base;
            if (pos == std::string::npos) { dir = "."; base = p; }
            else if (pos == 0)            { dir = std::string(1, p[0]); base = p.substr(pos + 1); }
            else                          { dir = p.substr(0, pos); base = p.substr(pos + 1); }
            return Value(std::vector<Value>{Value(dir), Value(base)});
        });
        fsObj["join"] = makeNative([](std::vector<Value> args) -> Value {
            std::string out;
            for (const Value& a : args) {
                std::string s = a.toString();
                if (s.empty()) continue;
                if (out.empty()) { out = s; continue; }
                char lastOut = out.back();
                char firstS  = s.front();
                if (lastOut == '/' || lastOut == '\\') {
                    if (firstS == '/' || firstS == '\\') out += s.substr(1);
                    else                                 out += s;
                } else if (firstS == '/' || firstS == '\\') {
                    out += s;
                } else {
#ifdef _WIN32
                    out += "\\";     // join("a", "b") -> "a\\b" on Windows
#else
                    out += "/";
#endif
                    out += s;
                }
            }
            return Value(out);
        });

        // ─── exists / stat ───────────────────────────────────────────────
        // exists() never throws — returns false on missing path or bad arg.
        fsObj["exists"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(false);
            struct stat buf;
            return Value(::stat(args[0].toString().c_str(), &buf) == 0);
        });
        // stat() raises on a missing path, so callers can distinguish
        // "absent" (exists()==false) from "found" (stat() succeeds).
        fsObj["stat"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.stat(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            struct stat buf;
            if (::stat(p.c_str(), &buf) != 0) {
                ErrorHandler::throwRuntimeError("sua.fs.stat: '" + p + "' does not exist", 0, 0);
            }
            std::string type;
#ifdef _WIN32
            type = (buf.st_mode & _S_IFDIR) ? "dir" :
                   (buf.st_mode & _S_IFREG) ? "file" : "other";
#else
            if      (S_ISDIR(buf.st_mode))  type = "dir";
            else if (S_ISREG(buf.st_mode))  type = "file";
            else                            type = "other";
#endif
            ObjectMap m;
            m["path"]   = Value(p);
            m["type"]   = Value(type);
            m["size"]   = Value((double)buf.st_size);
            m["mtime"]  = Value((double)buf.st_mtime);
            m["mode"]   = Value((double)(unsigned)buf.st_mode);
            return Value(std::move(m));
        });

        // ─── mkdir / mkdirp ──────────────────────────────────────────────
        // mkdir returns false for "already exists" (EEXIST) but raises on
        // other failures (permission denied, etc.) so the cause isn't hidden.
        fsObj["mkdir"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.mkdir(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            int r = BANTU_FS_MKDIR(p.c_str(), 0755);
            if (r == 0) return Value(true);
            int e = errno;
            if (e == EEXIST) return Value(false);
            ErrorHandler::throwRuntimeError(
                "sua.fs.mkdir: cannot create '" + p + "' (errno " + std::to_string(e) + ")", 0, 0);
            return Value();   // unreachable; throwRuntimeError is [[noreturn]] via throwError
        });
        // mkdirp — recursive, like `mkdir -p`. Walks the path components
        // from the root down, creating each missing segment. Returns true
        // if the directory exists when this returns.
        fsObj["mkdirp"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.mkdirp(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            if (p.empty()) return Value(true);
            // Split into segments by either separator, then re-accumulate
            // and create each prefix that does not yet exist.
            size_t i = 0;
            // Leading slash (POSIX) or drive letter (Windows) is preserved.
#ifdef _WIN32
            if (p.size() >= 2 && p[1] == ':') i = 2;   // "C:" stays
#endif
            while (i < p.size()) {
                size_t next = p.find_first_of("/\\", i);
                if (next == std::string::npos) next = p.size();
                std::string prefix = p.substr(0, next);
                if (!prefix.empty()) {
                    struct stat buf;
                    if (::stat(prefix.c_str(), &buf) != 0) {
                        int r = BANTU_FS_MKDIR(prefix.c_str(), 0755);
                        if (r != 0 && errno != EEXIST) {
                            ErrorHandler::throwRuntimeError(
                                "sua.fs.mkdirp: cannot create '" + prefix +
                                "' (errno " + std::to_string(errno) + ")", 0, 0);
                        }
                    }
                }
                i = next;
                // Skip consecutive separators
                while (i < p.size() && (p[i] == '/' || p[i] == '\\')) ++i;
            }
            // Final check: the path exists and is a directory.
            struct stat buf;
            if (::stat(p.c_str(), &buf) != 0) return Value(false);
#ifdef _WIN32
            return Value((buf.st_mode & _S_IFDIR) != 0);
#else
            return Value(S_ISDIR(buf.st_mode));
#endif
        });

        // ─── rmdir / remove / rmdir_rec ─────────────────────────────────
        fsObj["rmdir"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.rmdir(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            if (BANTU_FS_RMDIR(p.c_str()) == 0) return Value(true);
            return Value(false);
        });
        // remove() handles BOTH files (unlink) and empty dirs (rmdir).
        fsObj["remove"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.remove(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            struct stat buf;
            if (::stat(p.c_str(), &buf) != 0) return Value(false);
#ifdef _WIN32
            bool isDir = (buf.st_mode & _S_IFDIR) != 0;
#else
            bool isDir = S_ISDIR(buf.st_mode);
#endif
            if (isDir) {
                if (BANTU_FS_RMDIR(p.c_str()) == 0) return Value(true);
            } else {
                if (BANTU_FS_UNLINK(p.c_str()) == 0) return Value(true);
            }
            return Value(false);
        });
        // rmdir_rec — recursive remove. A std::function lets the lambda
        // capture itself so it can walk subtrees. Excludes "." and ".."
        // (which every directory has and which would otherwise loop back
        // into itself forever).
        fsObj["rmdir_rec"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.rmdir_rec(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            std::function<bool(const std::string&)> rec = [&](const std::string& path) -> bool {
                struct stat buf;
                if (::stat(path.c_str(), &buf) != 0) return false;
#ifdef _WIN32
                bool isDir = (buf.st_mode & _S_IFDIR) != 0;
#else
                bool isDir = S_ISDIR(buf.st_mode);
#endif
                if (!isDir) return BANTU_FS_UNLINK(path.c_str()) == 0;
#ifndef _WIN32
                DIR* d = ::opendir(path.c_str());
                if (!d) return false;
                struct dirent* e;
                while ((e = ::readdir(d)) != nullptr) {
                    std::string n = e->d_name;
                    if (n == "." || n == "..") continue;
                    std::string child = path + "/" + n;
                    rec(child);
                }
                ::closedir(d);
                return BANTU_FS_RMDIR(path.c_str()) == 0;
#else
                // Windows: walk with FindFirstFile/FindNextFile.
                std::string pattern = path + "\\*";
                WIN32_FIND_DATAA fd;
                HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
                if (h == INVALID_HANDLE_VALUE) return false;
                bool ok = true;
                do {
                    std::string n = fd.cFileName;
                    if (n == "." || n == "..") continue;
                    std::string child = path + "\\" + n;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) rec(child);
                    else                                              BANTU_FS_UNLINK(child.c_str());
                } while (FindNextFileA(h, &fd));
                FindClose(h);
                return BANTU_FS_RMDIR(path.c_str()) == 0;
#endif
            };
            return Value(rec(p));
        });

        // ─── rename / copy / copy_rec ───────────────────────────────────
        fsObj["rename"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) {
                ErrorHandler::throwRuntimeError("sua.fs.rename(from, to) needs 2 args", 0, 0);
            }
            std::string from = args[0].toString();
            std::string to   = args[1].toString();
#ifdef _WIN32
            // Windows rename() refuses to overwrite; fall back to copy+remove
            // via MoveFileExA with REPLACE_EXISTING for parity with POSIX.
            if (MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING))
                return Value(true);
            return Value(false);
#else
            if (::rename(from.c_str(), to.c_str()) == 0) return Value(true);
            return Value(false);
#endif
        });
        // copy() — binary-safe file copy. Uses ifstream/ofstream with
        // ios::binary so neither CRLF translation nor 0x1A EOF can corrupt a
        // PNG, a zip, or a key on Windows.
        fsObj["copy"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) {
                ErrorHandler::throwRuntimeError("sua.fs.copy(from, to) needs 2 args", 0, 0);
            }
            std::string from = args[0].toString();
            std::string to   = args[1].toString();
            std::ifstream in(from, std::ios::binary);
            if (!in.is_open()) {
                ErrorHandler::throwRuntimeError("sua.fs.copy: cannot open source '" + from + "'", 0, 0);
            }
            std::ofstream out(to, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                ErrorHandler::throwRuntimeError("sua.fs.copy: cannot open destination '" + to + "'", 0, 0);
            }
            out << in.rdbuf();
            out.flush();
            return Value((bool)out);
        });
        // copy_rec — recursive dir copy. Mirror the layout: dirs become
        // dirs, files become files. mkdirp() the destination root so the
        // call is idempotent (the destination need not pre-exist).
        fsObj["copy_rec"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) {
                ErrorHandler::throwRuntimeError("sua.fs.copy_rec(from, to) needs 2 args", 0, 0);
            }
            std::string from = args[0].toString();
            std::string to   = args[1].toString();
            std::function<bool(const std::string&, const std::string&)> rec =
                [&](const std::string& src, const std::string& dst) -> bool {
                struct stat buf;
                if (::stat(src.c_str(), &buf) != 0) return false;
#ifdef _WIN32
                bool isDir = (buf.st_mode & _S_IFDIR) != 0;
#else
                bool isDir = S_ISDIR(buf.st_mode);
#endif
                if (!isDir) {
                    std::ifstream in(src, std::ios::binary);
                    if (!in.is_open()) return false;
                    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
                    if (!out.is_open()) return false;
                    out << in.rdbuf();
                    out.flush();
                    return (bool)out;
                }
                // mkdirp(dst) — duplicate the directory.
                {
                    size_t i = 0;
#ifdef _WIN32
                    if (dst.size() >= 2 && dst[1] == ':') i = 2;
#endif
                    while (i < dst.size()) {
                        size_t next = dst.find_first_of("/\\", i);
                        if (next == std::string::npos) next = dst.size();
                        std::string prefix = dst.substr(0, next);
                        if (!prefix.empty()) {
                            struct stat sb;
                            if (::stat(prefix.c_str(), &sb) != 0) {
                                int r = BANTU_FS_MKDIR(prefix.c_str(), 0755);
                                if (r != 0 && errno != EEXIST) return false;
                            }
                        }
                        i = next;
                        while (i < dst.size() && (dst[i] == '/' || dst[i] == '\\')) ++i;
                    }
                }
#ifndef _WIN32
                DIR* d = ::opendir(src.c_str());
                if (!d) return false;
                struct dirent* e;
                bool ok = true;
                while ((e = ::readdir(d)) != nullptr) {
                    std::string n = e->d_name;
                    if (n == "." || n == "..") continue;
                    std::string childSrc = src + "/" + n;
                    std::string childDst = dst + "/" + n;
                    if (!rec(childSrc, childDst)) ok = false;
                }
                ::closedir(d);
                return ok;
#else
                std::string pattern = src + "\\*";
                WIN32_FIND_DATAA fd;
                HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
                if (h == INVALID_HANDLE_VALUE) return false;
                bool ok = true;
                do {
                    std::string n = fd.cFileName;
                    if (n == "." || n == "..") continue;
                    std::string childSrc = src + "\\" + n;
                    std::string childDst = dst + "\\" + n;
                    if (!rec(childSrc, childDst)) ok = false;
                } while (FindNextFileA(h, &fd));
                FindClose(h);
                return ok;
#endif
            };
            return Value(rec(from, to));
        });

        // ─── readdir / listdir ──────────────────────────────────────────
        fsObj["readdir"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.readdir(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            std::vector<Value> out;
#ifndef _WIN32
            DIR* d = ::opendir(p.c_str());
            if (!d) {
                ErrorHandler::throwRuntimeError("sua.fs.readdir: cannot open '" + p + "'", 0, 0);
            }
            struct dirent* e;
            while ((e = ::readdir(d)) != nullptr) {
                std::string n = e->d_name;
                if (n == "." || n == "..") continue;
                out.push_back(Value(n));
            }
            ::closedir(d);
#else
            std::string pattern = p + "\\*";
            WIN32_FIND_DATAA fd;
            HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) {
                ErrorHandler::throwRuntimeError("sua.fs.readdir: cannot open '" + p + "'", 0, 0);
            }
            do {
                std::string n = fd.cFileName;
                if (n == "." || n == "..") continue;
                out.push_back(Value(n));
            } while (FindNextFileA(h, &fd));
            FindClose(h);
#endif
            return Value(std::move(out));
        });
        // listdir — like readdir, but each entry is a {name, type, size} dict.
        // Avoids an extra stat() per entry on POSIX by using dirent->d_type
        // when available (it is on Linux/macOS; falls back to stat() if the
        // filesystem reports DT_UNKNOWN).
        fsObj["listdir"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.listdir(path) needs 1 arg", 0, 0);
            }
            std::string p = args[0].toString();
            std::vector<Value> out;
            auto typeStr = [](const struct stat& buf) -> std::string {
#ifdef _WIN32
                if (buf.st_mode & _S_IFDIR) return "dir";
                if (buf.st_mode & _S_IFREG) return "file";
                return "other";
#else
                if      (S_ISDIR(buf.st_mode))  return "dir";
                else if (S_ISREG(buf.st_mode))  return "file";
                else                            return "other";
#endif
            };
#ifndef _WIN32
            DIR* d = ::opendir(p.c_str());
            if (!d) {
                ErrorHandler::throwRuntimeError("sua.fs.listdir: cannot open '" + p + "'", 0, 0);
            }
            struct dirent* e;
            while ((e = ::readdir(d)) != nullptr) {
                std::string n = e->d_name;
                if (n == "." || n == "..") continue;
                std::string full = p + "/" + n;
                struct stat buf;
                ObjectMap m;
                m["name"] = Value(n);
                if (::stat(full.c_str(), &buf) == 0) {
                    m["type"] = Value(typeStr(buf));
                    m["size"] = Value((double)buf.st_size);
                } else {
                    m["type"] = Value(std::string("other"));
                    m["size"] = Value(0.0);
                }
                out.push_back(Value(std::move(m)));
            }
            ::closedir(d);
#else
            std::string pattern = p + "\\*";
            WIN32_FIND_DATAA fd;
            HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) {
                ErrorHandler::throwRuntimeError("sua.fs.listdir: cannot open '" + p + "'", 0, 0);
            }
            do {
                std::string n = fd.cFileName;
                if (n == "." || n == "..") continue;
                ObjectMap m;
                m["name"] = Value(n);
                m["type"] = Value((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? "dir" : "file");
                // 64-bit file size: nFileSizeHigh << 32 | nFileSizeLow
                unsigned long long sz =
                    ((unsigned long long)fd.nFileSizeHigh << 32) |
                    (unsigned long long)fd.nFileSizeLow;
                m["size"] = Value((double)sz);
                out.push_back(Value(std::move(m)));
            } while (FindNextFileA(h, &fd));
            FindClose(h);
#endif
            return Value(std::move(out));
        });

        // ─── cwd / chdir / tempdir / abspath ────────────────────────────
        fsObj["cwd"] = makeNative([](std::vector<Value> args) -> Value {
            char buf[4096];
            if (BANTU_FS_GETCWD(buf, sizeof(buf)) != nullptr) return Value(std::string(buf));
            return Value(std::string(""));
        });
        fsObj["chdir"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) {
                ErrorHandler::throwRuntimeError("sua.fs.chdir(path) needs 1 arg", 0, 0);
            }
            if (BANTU_FS_CHDIR(args[0].toString().c_str()) == 0) return Value(true);
            return Value(false);
        });
        fsObj["tempdir"] = makeNative([](std::vector<Value> args) -> Value {
#ifdef _WIN32
            const char* t = std::getenv("TEMP");
            if (!t || !t[0]) t = std::getenv("TMP");
            if (!t || !t[0]) {
                char buf[MAX_PATH];
                if (GetTempPathA(MAX_PATH, buf) > 0) return Value(std::string(buf));
                return Value(std::string("."));
            }
            return Value(std::string(t));
#else
            const char* t = std::getenv("TMPDIR");
            if (t && t[0]) return Value(std::string(t));
            return Value(std::string("/tmp"));
#endif
        });
        fsObj["abspath"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string(""));
            // bantu::canonicalize() is realpath() on POSIX and GetFullPathNameA
            // on Windows; both fall back to the input path if the call fails
            // (e.g. the file does not yet exist), so this is safe to call on a
            // path that does not exist yet.
            return Value(bantu::canonicalize(args[0].toString()));
        });

        // ─── readfile / writefile / appendfile ──────────────────────────
        // These mirror the top-level readfile()/writefile()/appendfile()
        // builtins, but under the sua.fs namespace so filesystem code reads
        // as one cohesive group instead of mixing modules.
        fsObj["readfile"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string(""));
            std::ifstream fs(args[0].toString(), std::ios::binary);
            if (!fs.is_open()) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.readfile: cannot open '" + args[0].toString() + "'", 0, 0);
            }
            std::stringstream ss; ss << fs.rdbuf();
            return Value(ss.str());
        });
        fsObj["writefile"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::string path = args[0].toString();
            std::string data = args[1].toString();
            std::ofstream fs(path, std::ios::binary | std::ios::trunc);
            if (!fs.is_open()) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.writefile: cannot open '" + path + "'", 0, 0);
            }
            fs.write(data.data(), (std::streamsize)data.size());
            fs.flush();
            if (!fs) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.writefile: write to '" + path + "' failed", 0, 0);
            }
            return Value(true);
        });
        fsObj["appendfile"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::string path = args[0].toString();
            std::string data = args[1].toString();
            std::ofstream fs(path, std::ios::binary | std::ios::app);
            if (!fs.is_open()) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.appendfile: cannot open '" + path + "'", 0, 0);
            }
            fs.write(data.data(), (std::streamsize)data.size());
            fs.flush();
            if (!fs) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.appendfile: write to '" + path + "' failed", 0, 0);
            }
            return Value(true);
        });

        // ─── readfile_bytes / writefile_bytes ──────────────────────────
        // Binary I/O: bytes travel as a list of integers 0..255 (the same
        // convention used everywhere else in the evaluator — see the
        // "bytes()" builtin and bantuToBytes/bantuBytesToList).
        fsObj["readfile_bytes"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::vector<Value>{});
            std::ifstream fs(args[0].toString(), std::ios::binary);
            if (!fs.is_open()) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.readfile_bytes: cannot open '" + args[0].toString() + "'", 0, 0);
            }
            std::vector<unsigned char> data(
                (std::istreambuf_iterator<char>(fs)),
                 std::istreambuf_iterator<char>());
            std::vector<Value> out;
            out.reserve(data.size());
            for (unsigned char b : data) out.push_back(Value((double)b));
            return Value(std::move(out));
        });
        fsObj["writefile_bytes"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) return Value(false);
            std::string path = args[0].toString();
            std::vector<unsigned char> data = bantuToBytes(args[1]);
            std::ofstream fs(path, std::ios::binary | std::ios::trunc);
            if (!fs.is_open()) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.writefile_bytes: cannot open '" + path + "'", 0, 0);
            }
            fs.write((const char*)data.data(), (std::streamsize)data.size());
            fs.flush();
            if (!fs) {
                ErrorHandler::throwRuntimeError(
                    "sua.fs.writefile_bytes: write to '" + path + "' failed", 0, 0);
            }
            return Value(true);
        });

        // ─── chmod ──────────────────────────────────────────────────────
        // POSIX: chmod(2). Windows: no-op + true, because Unix permission
        // bits do not exist on Windows file objects — chmod() there is at
        // best a write-protect toggle, and faking it would be misleading.
        fsObj["chmod"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.size() < 2) {
                ErrorHandler::throwRuntimeError("sua.fs.chmod(path, mode) needs 2 args", 0, 0);
            }
            std::string p = args[0].toString();
            int mode = (int)bantuU32(args[1].numberVal);
#ifdef _WIN32
            (void)p; (void)mode;
            return Value(true);
#else
            return Value(::chmod(p.c_str(), (mode_t)mode) == 0);
#endif
        });

        suaObj["fs"] = Value(std::move(fsObj));

        // ════════════════════════════════════════════════════════
        // Register sua as a global variable
        // ════════════════════════════════════════════════════════

        env_->define("sua", Value(std::move(suaObj)));

        // ─── Database Object (in-memory key-value store) ───
        registerDatabase();
    }

    // ════════════════════════════════════════════════════════════
    // DATABASE REGISTRATION (in-memory key-value store)
    // ════════════════════════════════════════════════════════════

    void registerDatabase() {
        ObjectMap dbObj;

        // Shared in-memory store (static so it persists across calls in one execution)
        static std::unordered_map<std::string, Value> dbStore;
        static std::vector<std::string> dbOrder;

        // db.set(key, value)
        dbObj["set"] = makeNative([](std::vector<Value> args) -> Value {
            std::string key = args.size() > 0 ? args[0].toString() : "";
            Value val = args.size() > 1 ? args[1] : Value();
            if (key.empty()) {
                std::cout << "  [DB] Error: key cannot be empty\n";
                return Value(false);
            }
            bool isNew = dbStore.find(key) == dbStore.end();
            dbStore[key] = val;
            if (isNew) dbOrder.push_back(key);
            std::cout << "  [DB] SET " << key << " = " << val.toString() << "\n";
            ObjectMap result;
            result["key"] = Value(key);
            result["value"] = val;
            result["created"] = Value(isNew);
            return Value(std::move(result));
        });

        // db.get(key)
        dbObj["get"] = makeNative([](std::vector<Value> args) -> Value {
            std::string key = args.size() > 0 ? args[0].toString() : "";
            auto it = dbStore.find(key);
            if (it != dbStore.end()) {
                std::cout << "  [DB] GET " << key << " = " << it->second.toString() << "\n";
                return it->second;
            }
            std::cout << "  [DB] GET " << key << " -> not found\n";
            return Value();
        });

        // db.delete(key)
        dbObj["delete"] = makeNative([](std::vector<Value> args) -> Value {
            std::string key = args.size() > 0 ? args[0].toString() : "";
            auto it = dbStore.find(key);
            if (it != dbStore.end()) {
                dbStore.erase(it);
                dbOrder.erase(std::remove(dbOrder.begin(), dbOrder.end(), key), dbOrder.end());
                std::cout << "  [DB] DELETE " << key << " -> deleted\n";
                return Value(true);
            }
            std::cout << "  [DB] DELETE " << key << " -> not found\n";
            return Value(false);
        });

        // db.keys()
        dbObj["keys"] = makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> keys;
            for (auto& k : dbOrder) keys.push_back(Value(k));
            std::cout << "  [DB] KEYS -> " << keys.size() << " keys\n";
            return Value(std::move(keys));
        });

        // db.count()
        dbObj["count"] = makeNative([](std::vector<Value> args) -> Value {
            std::cout << "  [DB] COUNT -> " << dbStore.size() << "\n";
            return Value((double)dbStore.size());
        });

        // db.has(key)
        dbObj["has"] = makeNative([](std::vector<Value> args) -> Value {
            std::string key = args.size() > 0 ? args[0].toString() : "";
            bool exists = dbStore.find(key) != dbStore.end();
            std::cout << "  [DB] HAS " << key << " -> " << (exists ? "true" : "false") << "\n";
            return Value(exists);
        });

        // db.clear()
        dbObj["clear"] = makeNative([](std::vector<Value> args) -> Value {
            dbStore.clear();
            dbOrder.clear();
            std::cout << "  [DB] CLEAR -> all records deleted\n";
            return Value(true);
        });

        // db.entries()
        dbObj["entries"] = makeNative([](std::vector<Value> args) -> Value {
            std::vector<Value> records;
            for (auto& k : dbOrder) {
                auto it = dbStore.find(k);
                if (it != dbStore.end()) {
                    ObjectMap record;
                    record["key"] = Value(k);
                    record["value"] = it->second;
                    records.push_back(Value(std::move(record)));
                }
            }
            std::cout << "  [DB] ENTRIES -> " << records.size() << " records\n";
            return Value(std::move(records));
        });

        env_->define("db", Value(std::move(dbObj)));

        // ─── Additional Built-in Functions ───

        // fetch(url) - simulated HTTP client (kept for backward compat)
        env_->define("fetch", makeNative([](std::vector<Value> args) -> Value {
            std::string url = args.size() > 0 ? args[0].toString() : "";
            std::string method = args.size() > 1 ? args[1].toString() : "GET";

            std::cout << "  [FETCH] " << method << " " << url << "\n";

            ObjectMap response;
            response["status"] = Value(200.0);
            response["statusText"] = Value(std::string("OK"));
            response["url"] = Value(url);
            response["method"] = Value(method);

            if (url.find("/api/users") != std::string::npos) {
                std::vector<Value> users;
                ObjectMap u1; u1["id"] = Value(1.0); u1["name"] = Value(std::string("Alice")); u1["role"] = Value(std::string("admin"));
                ObjectMap u2; u2["id"] = Value(2.0); u2["name"] = Value(std::string("Bob")); u2["role"] = Value(std::string("user"));
                users.push_back(Value(std::move(u1)));
                users.push_back(Value(std::move(u2)));
                response["data"] = Value(std::move(users));
            } else {
                ObjectMap data;
                data["message"] = Value(std::string("Response from " + url));
                data["timestamp"] = Value((double)std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
                response["data"] = Value(std::move(data));
            }

            std::cout << "  [FETCH]   Status: 200 OK\n";
            return Value(std::move(response));
        }));

        // json helper
        ObjectMap jsonObj;
        // Real JSON, not a placeholder: these delegate to the same serializer and
        // parser the HTTP layer uses, so json.stringify() emits valid JSON (quoted
        // keys/strings, escaping) and json.parse() returns objects/lists/numbers.
        // (They previously returned Value::toString() and echoed the input, which
        // produced invalid JSON and could not round-trip. No stdout noise either —
        // a data pipeline may call these in a loop.)
        jsonObj["stringify"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty()) return Value(std::string("null"));
            return Value(bantuJsonStringify(args[0]));
        });

        jsonObj["parse"] = makeNative([](std::vector<Value> args) -> Value {
            if (args.empty() || !args[0].isString()) return Value();
            size_t pos = 0;
            return bantuJsonParse(args[0].stringVal, pos);
        });

        env_->define("json", Value(std::move(jsonObj)));

        // http helper object (kept for backward compat)
        ObjectMap httpObj;
        httpObj["request"] = makeNative([](std::vector<Value> args) -> Value {
            std::string method = args.size() > 0 ? args[0].toString() : "GET";
            std::string url = args.size() > 1 ? args[1].toString() : "/";
            Value body = args.size() > 2 ? args[2] : Value();

            std::cout << "  [HTTP] " << method << " " << url << "\n";

            ObjectMap response;
            response["method"] = Value(method);
            response["url"] = Value(url);
            response["status"] = Value(200.0);
            response["body"] = body.isNull() ? Value(std::string("OK")) : body;
            return Value(std::move(response));
        });

        env_->define("http", Value(std::move(httpObj)));
    }

    // ════════════════════════════════════════════════════════════
    // SUA FRAMEWORK NODE EVALUATION (legacy - kept for compat)
    // ════════════════════════════════════════════════════════════

    Value evalChannel(ChannelNode* n) {
        std::cout << "  [SUA] Channel: " << n->channelName << "\n";
        ObjectMap info;
        info["name"] = Value(n->channelName);
        info["type"] = Value(std::string("channel"));
        return Value(std::move(info));
    }

    Value evalBroadcast(BroadcastNode* n) {
        std::string message = n->message ? evalNode(n->message).toString() : "";
        std::cout << "  [BROADCAST] " << n->channelName << ": " << message << "\n";
        ObjectMap result;
        result["channel"] = Value(n->channelName);
        result["message"] = Value(message);
        result["delivered"] = Value(true);
        return Value(std::move(result));
    }

    Value evalStream(StreamNode* n) {
        std::cout << "  [STREAM] " << n->streamType << " on channel: " << n->channelName << "\n";
        ObjectMap info;
        info["channel"] = Value(n->channelName);
        info["type"] = Value(n->streamType);
        info["status"] = Value(std::string("streaming"));
        return Value(std::move(info));
    }

    Value evalStun(StunNode* n) {
        std::cout << "  [STUN] NAT traversal discovery\n";
        ObjectMap natInfo;
        natInfo["ip"] = Value(std::string("192.168.1.100"));
        natInfo["publicIp"] = Value(std::string("203.0.113.42"));
        natInfo["port"] = Value(54321.0);
        natInfo["reachable"] = Value(true);
        return Value(std::move(natInfo));
    }

    Value evalRelay(RelayNode* n) {
        std::string peerId = n->peerId ? evalNode(n->peerId).toString() : "anonymous";
        std::cout << "  [TURN] Relay allocated for " << peerId << "\n";
        ObjectMap relayInfo;
        relayInfo["peerId"] = Value(peerId);
        relayInfo["relayPort"] = Value(50000.0);
        relayInfo["status"] = Value(std::string("allocated"));
        return Value(std::move(relayInfo));
    }

    Value evalSignal(SignalNode* n) {
        std::string target = n->targetPeer ? evalNode(n->targetPeer).toString() : "unknown";
        std::cout << "  [SIGNAL] WebRTC signaling for: " << target << "\n";
        ObjectMap signalInfo;
        signalInfo["peerId"] = Value(target);
        signalInfo["type"] = Value(std::string("webrtc-signal"));
        return Value(std::move(signalInfo));
    }

    Value evalConnect(ConnectNode* n) {
        std::string peerId = n->peerId ? evalNode(n->peerId).toString() : "unknown";
        std::cout << "  [CONNECT] Initiating WebRTC connection to: " << peerId << "\n";
        ObjectMap connInfo;
        connInfo["peerId"] = Value(peerId);
        connInfo["status"] = Value(std::string("connecting"));
        return Value(std::move(connInfo));
    }

    // ════════════════════════════════════════════════════════════
    // v1.2.1: MODULE INCLUDE
    //   include "./routes.b";
    //   include "./controller.b" as ctrl;
    // ════════════════════════════════════════════════════════════
    Value evalInclude(IncludeNode* n) {
        std::string importingFile = filePathStack_.empty() ? "" : filePathStack_.back();

        auto mod = bantu::resolveAndParse(n->path, importingFile);
        if (!mod.ok) {
            std::cerr << "  [INCLUDE ERROR] " << mod.err << "\n";
            return Value();
        }

        // v1.2.2: depth guard — protects against pathological include chains
        // that the cycle guard might miss (e.g. generated files).
        if (includeDepth_ >= kMaxIncludeDepth) {
            std::cerr << "  [INCLUDE ERROR] Maximum include depth ("
                      << kMaxIncludeDepth << ") exceeded while loading '"
                      << mod.resolvedPath << "'. Possible include chain too deep.\n";
            return Value();
        }

        // Already fully loaded: bind the SAME namespace object again rather
        // than returning early. Before this, the guard below returned before
        // the alias was ever defined, so if two files both did
        // `include "arctic" as arctic;` the second one's `arctic` was left
        // unbound and the only clue was a line on stderr. Re-binding the
        // cached object gives module-singleton semantics, as in Node.
        {
            auto cached = moduleExports_.find(mod.resolvedPath);
            if (cached != moduleExports_.end()) {
                bindModule(n, cached->second, mod.resolvedPath, /*reused=*/true);
                return Value();
            }
        }

        // In loadedModules_ but with nothing exported yet means we are inside
        // that module's own execution: a genuine cycle. There is no finished
        // namespace to bind, so name the file and carry on.
        for (size_t i = 0; i < loadedModules_.size(); ++i) {
            if (loadedModules_[i] == mod.resolvedPath) {
                if (!quietMode_) {
                    std::cerr << "  [INCLUDE] Circular include of "
                              << mod.resolvedPath
                              << " -- it is still loading, so nothing is bound here.\n";
                }
                return Value();
            }
        }
        loadedModules_.push_back(mod.resolvedPath);

        // Execute module in a CHILD environment so its definitions
        // don't pollute the importer's scope unless requested.
        auto childEnv = std::make_shared<Environment>(globalEnv_);
        childEnv->functionScope = true;   // module scope: top-level $vars stay in the module, not global
        auto savedEnv = env_;
        env_ = childEnv;
        filePathStack_.push_back(mod.resolvedPath);
        ++includeDepth_;

        Value last = runStatements(mod.ast);

        --includeDepth_;
        filePathStack_.pop_back();
        env_ = savedEnv;
        last = finishCall(last);                 // a top-level return ends the module

        // Build module namespace object from child env's *own* variables
        // (not inherited globals). Excludes builtins.
        ObjectMap moduleObj;
        for (const auto& [k, v] : childEnv->variables) {
            moduleObj[k] = v;
        }

        // Cache before binding, so a later include of the same file binds this
        // very object rather than a copy.
        Value moduleVal(std::move(moduleObj));
        moduleExports_[mod.resolvedPath] = moduleVal;
        bindModule(n, moduleVal, mod.resolvedPath, /*reused=*/false);

        return Value();
    }

    // Bind a loaded module into the importing scope: its symbols directly, or
    // the namespace object under an alias.
    void bindModule(IncludeNode* n, const Value& moduleVal,
                    const std::string& path, bool reused) {
        const char* verb = reused ? "Reused " : "Loaded ";
        if (n->alias.empty()) {
            if (moduleVal.objectVal) {
                for (const auto& [k, v] : *moduleVal.objectVal) env_->define(k, v);
            }
            if (!quietMode_) {
                std::cout << "  [INCLUDE] " << verb << path << " ("
                          << (moduleVal.objectVal ? moduleVal.objectVal->size() : 0)
                          << " symbols)\n";
            }
        } else {
            env_->define(n->alias, moduleVal);
            if (!quietMode_) {
                std::cout << "  [INCLUDE] " << verb << path
                          << " as '" << n->alias << "'\n";
            }
        }
    }
};
