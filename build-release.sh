#!/usr/bin/env bash
#
# build-release.sh - Build static Linux release tarballs for x86_64 and arm64.
#
# Uses `zig cc` to cross-compile static musl binaries (bundling libarchive and
# its compression codecs: zlib, bzip2, lz4, xz/liblzma, and zstd) so the
# resulting binaries have zero runtime shared-library dependencies and work on
# any Linux distribution.
#
# Outputs:
#   dist/bolt-v<version>-linux-x86_64.tar.gz
#   dist/bolt-v<version>-linux-arm64.tar.gz
#   dist/SHA256SUMS
#
# Environment overrides:
#   VERSION=...          Override version parsed from bolt.h
#   OUT_DIR=...          Output directory (default: ./dist)
#   CACHE_DIR=...        Dependency download & build cache (default: ./.release-cache)
#   ZIG=...              Path to zig binary (default: zig)
#   JOBS=...             Parallel compile jobs (default: nproc)
#   CLEAN_DEPS=1         Force rebuilding cached static dependency libraries

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

ZIG="${ZIG:-zig}"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/dist}"
CACHE_DIR="${CACHE_DIR:-$ROOT_DIR/.release-cache}"
JOBS="${JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

if [[ -z "${VERSION:-}" ]]; then
	VERSION="$(awk '/^#define[[:space:]]+BOLT_VERSION[[:space:]]+/ { gsub(/"/, "", $3); print $3; exit }' "$ROOT_DIR/bolt.h")"
fi
VERSION="${VERSION#v}"
if [[ -z "$VERSION" ]]; then
	echo "error: could not determine BOLT_VERSION from bolt.h" >&2
	exit 1
fi

for tool in "$ZIG" cmake curl tar sha256sum; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "error: required build tool '$tool' not found in PATH" >&2
		exit 1
	fi
done

CMAKE_GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
	CMAKE_GEN_ARGS=(-G Ninja)
fi

export ZIG_GLOBAL_CACHE_DIR="${ZIG_GLOBAL_CACHE_DIR:-$CACHE_DIR/zig-global-cache}"
export ZIG_LOCAL_CACHE_DIR="${ZIG_LOCAL_CACHE_DIR:-$CACHE_DIR/zig-local-cache}"

# Pinned dependency versions & SHA-256 checksums
ZLIB_VER="1.3.1"
ZLIB_URL="https://github.com/madler/zlib/releases/download/v${ZLIB_VER}/zlib-${ZLIB_VER}.tar.gz"
ZLIB_SHA256="9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"

BZIP2_VER="1.0.8"
BZIP2_URL="https://sourceware.org/pub/bzip2/bzip2-${BZIP2_VER}.tar.gz"
BZIP2_SHA256="ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269"

LZ4_VER="1.10.0"
LZ4_URL="https://github.com/lz4/lz4/releases/download/v${LZ4_VER}/lz4-${LZ4_VER}.tar.gz"
LZ4_SHA256="537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b"

XZ_VER="5.6.3"
XZ_URL="https://github.com/tukaani-project/xz/releases/download/v${XZ_VER}/xz-${XZ_VER}.tar.gz"
XZ_SHA256="b1d45295d3f71f25a4c9101bd7c8d16cb56348bbef3bbc738da0351e17c73317"

ZSTD_VER="1.5.6"
ZSTD_URL="https://github.com/facebook/zstd/releases/download/v${ZSTD_VER}/zstd-${ZSTD_VER}.tar.gz"
ZSTD_SHA256="8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1"

LIBARCHIVE_VER="3.7.7"
LIBARCHIVE_URL="https://github.com/libarchive/libarchive/releases/download/v${LIBARCHIVE_VER}/libarchive-${LIBARCHIVE_VER}.tar.gz"
LIBARCHIVE_SHA256="4cc540a3e9a1eebdefa1045d2e4184831100667e6d7d5b315bb1cbc951f8ddff"

SRC_CACHE="$CACHE_DIR/src"
mkdir -p "$SRC_CACHE" "$OUT_DIR"

FETCH_ONLY=0
for arg in "$@"; do
	case "$arg" in
		--fetch-only) FETCH_ONLY=1 ;;
		--clean-deps) CLEAN_DEPS=1 ;;
		*)
			echo "usage: ./build-release.sh [--fetch-only] [--clean-deps]" >&2
			exit 1
			;;
	esac
done

if [[ "${CLEAN_DEPS:-0}" == "1" ]]; then
	rm -rf "$CACHE_DIR/sysroot" "$CACHE_DIR/build"
fi

log() {
	printf '\033[1;34m==>\033[0m %s\n' "$*"
}

fetch_and_extract() {
	local name="$1"
	local url="$2"
	local expected_sha="$3"
	local tarball="$SRC_CACHE/${name}.tar.gz"
	local srcdir="$SRC_CACHE/${name}"

	if [[ -f "$tarball" ]]; then
		local actual_sha
		actual_sha="$(sha256sum "$tarball" | awk '{print $1}')"
		if [[ "$actual_sha" != "$expected_sha" ]]; then
			rm -f "$tarball"
		fi
	fi

	if [[ ! -f "$tarball" ]]; then
		log "Downloading ${name}.tar.gz"
		curl -fL --retry 3 --connect-timeout 15 -o "${tarball}.part" "$url"
		local dl_sha
		dl_sha="$(sha256sum "${tarball}.part" | awk '{print $1}')"
		if [[ "$dl_sha" != "$expected_sha" ]]; then
			echo "error: SHA-256 mismatch for $url" >&2
			echo "  expected: $expected_sha" >&2
			echo "  got:      $dl_sha" >&2
			rm -f "${tarball}.part"
			exit 1
		fi
		mv "${tarball}.part" "$tarball"
	fi

	if [[ ! -d "$srcdir" ]]; then
		rm -rf "${srcdir}.tmp"
		mkdir -p "${srcdir}.tmp"
		tar -xzf "$tarball" -C "${srcdir}.tmp" --strip-components=1
		mv "${srcdir}.tmp" "$srcdir"
	fi
}

prepare_sources() {
	fetch_and_extract "zlib-${ZLIB_VER}"             "$ZLIB_URL"       "$ZLIB_SHA256"
	fetch_and_extract "bzip2-${BZIP2_VER}"           "$BZIP2_URL"      "$BZIP2_SHA256"
	fetch_and_extract "lz4-${LZ4_VER}"               "$LZ4_URL"        "$LZ4_SHA256"
	fetch_and_extract "xz-${XZ_VER}"                 "$XZ_URL"         "$XZ_SHA256"
	fetch_and_extract "zstd-${ZSTD_VER}"             "$ZSTD_URL"       "$ZSTD_SHA256"
	fetch_and_extract "libarchive-${LIBARCHIVE_VER}" "$LIBARCHIVE_URL" "$LIBARCHIVE_SHA256"
}

make_zig_wrappers() {
	local zig_target="$1"
	local wrap_dir="$2"
	local zig_bin
	zig_bin="$(command -v "$ZIG")"
	mkdir -p "$wrap_dir"

	cat > "$wrap_dir/cc" <<EOF
#!/usr/bin/env bash
exec "$zig_bin" cc -target $zig_target "\$@"
EOF
	cat > "$wrap_dir/ar" <<EOF
#!/usr/bin/env bash
exec "$zig_bin" ar "\$@"
EOF
	cat > "$wrap_dir/ranlib" <<EOF
#!/usr/bin/env bash
exec "$zig_bin" ranlib "\$@"
EOF
	chmod +x "$wrap_dir/cc" "$wrap_dir/ar" "$wrap_dir/ranlib"
}

build_target_deps() {
	local arch_label="$1"
	local zig_target="$2"
	local cmake_proc="$3"

	local sysroot="$CACHE_DIR/sysroot/$arch_label"
	local bdir="$CACHE_DIR/build/$arch_label"
	local wrap_dir="$bdir/wrappers"
	local stamp="$sysroot/.deps-ready-v1"

	if [[ -f "$stamp" ]]; then
		log "Using cached static dependencies for linux-${arch_label}"
		return 0
	fi

	log "Building static dependencies (zlib, bzip2, lz4, xz, zstd, libarchive) for linux-${arch_label}"
	rm -rf "$sysroot" "$bdir"
	mkdir -p "$sysroot/include" "$sysroot/lib" "$bdir"
	make_zig_wrappers "$zig_target" "$wrap_dir"

	local cc="$wrap_dir/cc"
	local ar="$wrap_dir/ar"
	local ranlib="$wrap_dir/ranlib"
	local dep_cflags="-O2 -ffunction-sections -fdata-sections -fno-sanitize=undefined"

	local common_cmake=(
		"${CMAKE_GEN_ARGS[@]}"
		-DCMAKE_SYSTEM_NAME=Linux
		-DCMAKE_SYSTEM_PROCESSOR="$cmake_proc"
		-DCMAKE_C_COMPILER="$cc"
		-DCMAKE_AR="$ar"
		-DCMAKE_RANLIB="$ranlib"
		-DCMAKE_C_FLAGS="$dep_cflags"
		-DCMAKE_BUILD_TYPE=Release
		-DCMAKE_INSTALL_PREFIX="$sysroot"
		-DCMAKE_INSTALL_LIBDIR=lib
		-DCMAKE_PREFIX_PATH="$sysroot"
		-DCMAKE_FIND_ROOT_PATH="$sysroot"
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER
		-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY
		-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY
		-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY
		-DBUILD_SHARED_LIBS=OFF
	)

	# 1. zlib (direct static compile — fast and avoids building shared libz.so)
	mkdir -p "$bdir/zlib"
	local z_objs=()
	for zsrc in adler32 compress crc32 deflate gzclose gzlib gzread gzwrite infback inffast inflate inftrees trees uncompr zutil; do
		"$cc" $dep_cflags -D_LARGEFILE64_SOURCE=1 -DHAVE_HIDDEN -DHAVE_UNISTD_H -DHAVE_STDARG_H \
			-I"$SRC_CACHE/zlib-${ZLIB_VER}" \
			-c "$SRC_CACHE/zlib-${ZLIB_VER}/${zsrc}.c" \
			-o "$bdir/zlib/${zsrc}.o"
		z_objs+=("$bdir/zlib/${zsrc}.o")
	done
	"$ar" rcs "$sysroot/lib/libz.a" "${z_objs[@]}"
	cp "$SRC_CACHE/zlib-${ZLIB_VER}/zlib.h" "$SRC_CACHE/zlib-${ZLIB_VER}/zconf.h" "$sysroot/include/"

	# 2. bzip2 (direct static compile of the 7 core objects)
	mkdir -p "$bdir/bzip2"
	local bz_objs=()
	for bzsrc in blocksort huffman crctable randtable compress decompress bzlib; do
		"$cc" $dep_cflags -D_FILE_OFFSET_BITS=64 \
			-I"$SRC_CACHE/bzip2-${BZIP2_VER}" \
			-c "$SRC_CACHE/bzip2-${BZIP2_VER}/${bzsrc}.c" \
			-o "$bdir/bzip2/${bzsrc}.o"
		bz_objs+=("$bdir/bzip2/${bzsrc}.o")
	done
	"$ar" rcs "$sysroot/lib/libbz2.a" "${bz_objs[@]}"
	cp "$SRC_CACHE/bzip2-${BZIP2_VER}/bzlib.h" "$sysroot/include/"

	# 3. lz4 (direct static compile of lib/*.c)
	mkdir -p "$bdir/lz4"
	local lz4_objs=()
	for lsrc in "$SRC_CACHE/lz4-${LZ4_VER}/lib/"*.c; do
		local base
		base="$(basename "${lsrc%.c}")"
		"$cc" $dep_cflags -DXXH_NAMESPACE=LZ4_ \
			-I"$SRC_CACHE/lz4-${LZ4_VER}/lib" \
			-c "$lsrc" \
			-o "$bdir/lz4/${base}.o"
		lz4_objs+=("$bdir/lz4/${base}.o")
	done
	"$ar" rcs "$sysroot/lib/liblz4.a" "${lz4_objs[@]}"
	cp "$SRC_CACHE/lz4-${LZ4_VER}/lib/lz4.h" \
		"$SRC_CACHE/lz4-${LZ4_VER}/lib/lz4hc.h" \
		"$SRC_CACHE/lz4-${LZ4_VER}/lib/lz4frame.h" \
		"$SRC_CACHE/lz4-${LZ4_VER}/lib/lz4frame_static.h" \
		"$sysroot/include/"

	# 4. xz / liblzma (CMake static library)
	cmake -S "$SRC_CACHE/xz-${XZ_VER}" -B "$bdir/xz" \
		"${common_cmake[@]}" \
		-DBUILD_TESTING=OFF \
		-DXZ_UTILS=OFF \
		-DXZ_DEC_SCRIPTS=OFF \
		-DXZ_DOC=OFF \
		-DXZ_NLS=OFF \
		>/dev/null
	cmake --build "$bdir/xz" --parallel "$JOBS" >/dev/null
	cmake --install "$bdir/xz" >/dev/null

	# 5. zstd (CMake static library)
	cmake -S "$SRC_CACHE/zstd-${ZSTD_VER}/build/cmake" -B "$bdir/zstd" \
		"${common_cmake[@]}" \
		-DZSTD_BUILD_STATIC=ON \
		-DZSTD_BUILD_SHARED=OFF \
		-DZSTD_BUILD_PROGRAMS=OFF \
		-DZSTD_BUILD_TESTS=OFF \
		-DZSTD_BUILD_CONTRIB=OFF \
		-DZSTD_LEGACY_SUPPORT=OFF \
		>/dev/null
	cmake --build "$bdir/zstd" --parallel "$JOBS" >/dev/null
	cmake --install "$bdir/zstd" >/dev/null

	# 6. libarchive (CMake static library with all archive/compression formats, no XML/crypto/net deps)
	cmake -S "$SRC_CACHE/libarchive-${LIBARCHIVE_VER}" -B "$bdir/libarchive" \
		"${common_cmake[@]}" \
		-DENABLE_TEST=OFF \
		-DENABLE_TAR=OFF \
		-DENABLE_CPIO=OFF \
		-DENABLE_CAT=OFF \
		-DENABLE_UNZIP=OFF \
		-DENABLE_ACL=OFF \
		-DENABLE_XATTR=OFF \
		-DENABLE_ICONV=OFF \
		-DENABLE_LIBXML2=OFF \
		-DENABLE_EXPAT=OFF \
		-DENABLE_OPENSSL=OFF \
		-DENABLE_MBEDTLS=OFF \
		-DENABLE_NETTLE=OFF \
		-DENABLE_CNG=OFF \
		-DENABLE_LIBB2=OFF \
		-DENABLE_LZO=OFF \
		-DENABLE_LZ4=ON \
		-DENABLE_LZMA=ON \
		-DENABLE_ZSTD=ON \
		-DENABLE_ZLIB=ON \
		-DENABLE_BZip2=ON \
		-DPOSIX_REGEX_LIB=libc \
		>/dev/null
	cmake --build "$bdir/libarchive" --target archive_static --parallel "$JOBS" >/dev/null
	cp "$bdir/libarchive/libarchive/libarchive.a" "$sysroot/lib/libarchive.a"
	cp "$SRC_CACHE/libarchive-${LIBARCHIVE_VER}/libarchive/archive.h" \
		"$SRC_CACHE/libarchive-${LIBARCHIVE_VER}/libarchive/archive_entry.h" \
		"$sysroot/include/"

	touch "$stamp"
}

build_and_bundle_target() {
	local arch_label="$1"
	local zig_target="$2"
	local cmake_proc="$3"

	build_target_deps "$arch_label" "$zig_target" "$cmake_proc"

	local sysroot="$CACHE_DIR/sysroot/$arch_label"
	local obj_dir="$CACHE_DIR/build/$arch_label/bolt-objs"
	local pkg_stem="bolt-v${VERSION}-linux-${arch_label}"
	local stage_root="$CACHE_DIR/stage/$arch_label"
	local stage_dir="$stage_root/$pkg_stem"
	local archive_out="$OUT_DIR/${pkg_stem}.tar.gz"

	rm -rf "$obj_dir" "$stage_root"
	mkdir -p "$obj_dir" "$stage_dir"

	log "Compiling bolt v${VERSION} for linux-${arch_label} (${zig_target})"
	local srcs=(main.c util.c detect.c ingest.c commands.c)
	local objs=()
	for src in "${srcs[@]}"; do
		local obj="$obj_dir/${src%.c}.o"
		"$ZIG" cc -target "$zig_target" \
			-std=c17 -D_GNU_SOURCE -DLIBARCHIVE_STATIC \
			-Wall -Wextra -Wpedantic \
			-O2 -ffunction-sections -fdata-sections \
			-I"$sysroot/include" \
			-c "$ROOT_DIR/$src" -o "$obj"
		objs+=("$obj")
	done

	"$ZIG" cc -target "$zig_target" \
		-static -s -Wl,--gc-sections \
		-o "$stage_dir/bolt" \
		"${objs[@]}" \
		"$sysroot/lib/libarchive.a" \
		"$sysroot/lib/libzstd.a" \
		"$sysroot/lib/liblzma.a" \
		"$sysroot/lib/liblz4.a" \
		"$sysroot/lib/libbz2.a" \
		"$sysroot/lib/libz.a"

	chmod 0755 "$stage_dir/bolt"
	cp "$ROOT_DIR/LICENSE" "$ROOT_DIR/README.md" "$stage_dir/"

	rm -f "$archive_out"
	tar --owner=0 --group=0 --numeric-owner -czf "$archive_out" -C "$stage_root" "$pkg_stem"
	log "Created ${archive_out#$ROOT_DIR/}"
}

prepare_sources

if [[ "$FETCH_ONLY" == "1" ]]; then
	log "Source dependencies downloaded and verified in ${SRC_CACHE#$ROOT_DIR/}"
	exit 0
fi

rm -f "$OUT_DIR"/bolt-v"${VERSION}"-linux-*.tar.gz "$OUT_DIR/SHA256SUMS"

build_and_bundle_target "x86_64" "x86_64-linux-musl"  "x86_64"
build_and_bundle_target "arm64"  "aarch64-linux-musl" "aarch64"

(
	cd "$OUT_DIR"
	sha256sum bolt-v"${VERSION}"-linux-x86_64.tar.gz bolt-v"${VERSION}"-linux-arm64.tar.gz > SHA256SUMS
)

log "Release artifacts ready in ${OUT_DIR#$ROOT_DIR/}:"
cat "$OUT_DIR/SHA256SUMS"
