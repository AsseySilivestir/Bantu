#!/usr/bin/env bash
# Builds the Bantu engine for Android arm64 and places it, with the Bantu sources, into the app.
#   NDK=/path/to/android-ndk-r26d android/build-engine.sh
# Needs: the Android NDK, curl and unzip. Produces:
#   android/app/src/main/jniLibs/arm64-v8a/libbantu.so   (the engine, run as an executable)
#   android/app/src/main/assets/bantu/{gui,btext,btorch,numba}  (the program, copied at first start)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NDK="${NDK:?set NDK to the Android NDK directory}"
API=26
TC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC="$TC/aarch64-linux-android${API}-clang"
CXX="$TC/aarch64-linux-android${API}-clang++"
AR="$TC/llvm-ar"; RANLIB="$TC/llvm-ranlib"; STRIP="$TC/llvm-strip"
OUT="$ROOT/android/build-deps"
mkdir -p "$OUT/src" "$OUT/prefix/lib" "$OUT/prefix/include"
cd "$OUT/src"

# ── sqlite3 (amalgamation, static) ──
SQLITE_VER=3460100
if [ ! -f "$OUT/prefix/lib/libsqlite3.a" ]; then
  curl -fsSL -o sqlite.zip "https://www.sqlite.org/2024/sqlite-amalgamation-${SQLITE_VER}.zip"
  unzip -oq sqlite.zip
  D="sqlite-amalgamation-${SQLITE_VER}"
  "$CC" -O2 -fPIC -DSQLITE_THREADSAFE=1 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION -c "$D/sqlite3.c" -o sqlite3.o
  "$AR" rcs "$OUT/prefix/lib/libsqlite3.a" sqlite3.o
  cp "$D/sqlite3.h" "$D/sqlite3ext.h" "$OUT/prefix/include/"
fi

# ── curl (static, plain HTTP only: the app talks to 127.0.0.1) ──
CURL_VER=8.10.1
if [ ! -f "$OUT/prefix/lib/libcurl.a" ]; then
  curl -fsSL -o curl.tgz "https://curl.se/download/curl-${CURL_VER}.tar.gz"
  tar xzf curl.tgz
  cd "curl-${CURL_VER}"
  CC="$CC" AR="$AR" RANLIB="$RANLIB" ./configure --host=aarch64-linux-android --prefix="$OUT/prefix" \
    --disable-shared --enable-static --without-ssl --without-zlib --without-brotli --without-zstd \
    --without-libpsl --without-libidn2 --disable-ldap --disable-ldaps --disable-docs --disable-manual \
    --disable-unix-sockets --disable-threaded-resolver >/dev/null
  make -j"$(nproc)" -C lib >/dev/null
  make -C lib install >/dev/null
  mkdir -p "$OUT/prefix/include/curl" && cp include/curl/*.h "$OUT/prefix/include/curl/"
  cd ..
fi

# ── the engine ──
cd "$ROOT/bantu-src/compiler"
FLAGS="-std=c++17 -O2 -fPIE -fvisibility=default -DBANTU_BUILD_ID=\"android\" -DBANTU_BUILD_DATE=\"$(date +%Y-%m-%d)\" -w -I src -I $OUT/prefix/include -I $OUT/src/curl-${CURL_VER}/include"
OBJS=""
for f in src/*.cpp; do
  o="$OUT/src/$(basename "$f" .cpp).o"
  "$CXX" $FLAGS -c "$f" -o "$o"
  OBJS="$OBJS $o"
done
# The C++ runtime is linked STATICALLY: the phone has no libc++_shared.so for this program.
LIBCXX_STATIC="$(find "$NDK" -name libc++_static.a -path "*aarch64*" | head -n 1)"
LIBCXXABI="$(find "$NDK" -name libc++abi.a -path "*aarch64*" | head -n 1)"
echo "static C++: $LIBCXX_STATIC"
test -n "$LIBCXX_STATIC" && test -n "$LIBCXXABI"
LIBUNWIND="$(find "$NDK" -name libunwind.a -path "*aarch64*" | head -n 1)"
echo "unwind: $LIBUNWIND"
# -nostdlib++ drops the driver's default shared libc++ (libc++_shared.so is NOT on the phone)
"$CXX" -pie -nostdlib++ -o "$OUT/bantu" $OBJS "$OUT/prefix/lib/libcurl.a" "$OUT/prefix/lib/libsqlite3.a" \
  "$LIBCXX_STATIC" "$LIBCXXABI" ${LIBUNWIND:+"$LIBUNWIND"} -lm -ldl
"$STRIP" "$OUT/bantu"

# ── into the app ──
JNI="$ROOT/android/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$JNI"
cp "$OUT/bantu" "$JNI/libbantu.so"
ASSETS="$ROOT/android/app/src/main/assets/bantu"
rm -rf "$ASSETS"; mkdir -p "$ASSETS/gui"
cp -r "$ROOT/gui/server.b" "$ROOT/gui/web" "$ASSETS/gui/"
cp -r "$ROOT/btext" "$ROOT/btorch" "$ROOT/numba" "$ASSETS/"
rm -f "$ASSETS/btext/package.json"
rm -rf "$ASSETS/btext/"*.md 2>/dev/null || true
echo "engine: $(stat -c %s "$JNI/libbantu.so") bytes; assets: $(du -sh "$ASSETS" | cut -f1)"
