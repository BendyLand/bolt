#!/bin/sh
set -eu

BOLT="$(pwd)/bolt"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

ROOT="$TMP/bolt-root"
WORK="$TMP/work"
mkdir -p "$WORK"

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

assert_eq() {
	if [ "$1" != "$2" ]; then
		fail "expected '$2', got '$1' ($3)"
	fi
}

echo "==> 1. Testing tarball ingestion, single-root unwrap, /proc/self/exe & .so filtering"
PKGSRC="$WORK/nvim-src/nvim-linux64"
mkdir -p "$PKGSRC/bin" "$PKGSRC/lib" "$PKGSRC/libexec" "$PKGSRC/share/nvim/runtime" "$PKGSRC/share/man/man1"

cat > "$WORK/nvim_mock.c" << 'EOF'
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
	char exe[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n < 0) return 1;
	exe[n] = '\0';
	char *slash = strrchr(exe, '/');
	if (!slash) return 1;
	*slash = '\0';
	char runtime_file[PATH_MAX + 64];
	snprintf(runtime_file, sizeof(runtime_file), "%s/../share/nvim/runtime/version.txt", exe);
	FILE *f = fopen(runtime_file, "r");
	if (!f) { perror(runtime_file); return 2; }
	char buf[128] = {0};
	if (!fgets(buf, sizeof(buf), f)) return 3;
	fclose(f);
	buf[strcspn(buf, "\r\n")] = '\0';
	printf("%s\n", buf);
	return 0;
}
EOF

cc -O2 -o "$PKGSRC/bin/nvim" "$WORK/nvim_mock.c"
# Decoys with 0755 permissions that MUST NOT pollute $PATH:
cat > "$WORK/dummy_lib.c" << 'EOF'
int helper_fn(int x) { return x + 1; }
EOF
cc -shared -fPIC -o "$PKGSRC/lib/libhelper.so" "$WORK/dummy_lib.c"
cc -shared -fPIC -o "$PKGSRC/bin/libsneaky.so" "$WORK/dummy_lib.c"
chmod 0755 "$PKGSRC/lib/libhelper.so" "$PKGSRC/bin/libsneaky.so"

printf '#!/bin/sh\necho internal\n' > "$PKGSRC/libexec/nvim-helper"
chmod 0755 "$PKGSRC/libexec/nvim-helper"
printf 'nvim-0.11.0-runtime-ok\n' > "$PKGSRC/share/nvim/runtime/version.txt"
printf '.TH NVIM 1\n' > "$PKGSRC/share/man/man1/nvim.1"

tar -czf "$WORK/nvim-linux64-v0.11.0.tar.gz" -C "$WORK/nvim-src" nvim-linux64

"$BOLT" -r "$ROOT" "$WORK/nvim-linux64-v0.11.0.tar.gz"

OUT="$("$ROOT/bin/nvim")"
assert_eq "$OUT" "nvim-0.11.0-runtime-ok" "/proc/self/exe relative lookup"
assert_eq "$(readlink "$ROOT/bin/nvim")" "../current/nvim/bin/nvim" "two-hop bin symlink"
assert_eq "$(readlink "$ROOT/current/nvim")" "../packages/nvim/0.11.0" "current symlink"
assert_eq "$(readlink "$ROOT/share/man/man1/nvim.1")" "../../../current/nvim/share/man/man1/nvim.1" "manpage symlink"

[ ! -e "$ROOT/bin/libhelper.so" ] || fail "libhelper.so leaked into bin/"
[ ! -e "$ROOT/bin/libsneaky.so" ] || fail "libsneaky.so leaked into bin/"
[ ! -e "$ROOT/bin/nvim-helper" ]  || fail "libexec helper leaked into bin/"

echo "==> 2. Testing O(1) version switching via current/<pkg> renameat2()"
printf 'nvim-0.10.4-runtime-ok\n' > "$PKGSRC/share/nvim/runtime/version.txt"
tar -czf "$WORK/nvim-linux64-v0.10.4.tar.gz" -C "$WORK/nvim-src" nvim-linux64

BIN_INODE_BEFORE="$(stat -c '%i' "$ROOT/bin/nvim")"
"$BOLT" -r "$ROOT" "$WORK/nvim-linux64-v0.10.4.tar.gz"
assert_eq "$("$ROOT/bin/nvim")" "nvim-0.10.4-runtime-ok" "0.10.4 active after install"

"$BOLT" -r "$ROOT" use nvim 0.11.0
BIN_INODE_AFTER="$(stat -c '%i' "$ROOT/bin/nvim")"
assert_eq "$("$ROOT/bin/nvim")" "nvim-0.11.0-runtime-ok" "0.11.0 active after bolt use"
assert_eq "$BIN_INODE_AFTER" "$BIN_INODE_BEFORE" "bin/nvim symlink untouched during version switch"

echo "==> 3. Testing bare ELF ingestion & bare .so rejection (even without .so suffix)"
cat > "$WORK/zig_mock.c" << 'EOF'
#include <stdio.h>
int main(void) { puts("0.14.0"); return 0; }
EOF
cc -O2 -o "$WORK/zig-linux-x86_64-0.14.0" "$WORK/zig_mock.c"
chmod 0644 "$WORK/zig-linux-x86_64-0.14.0"
"$BOLT" -r "$ROOT" "$WORK/zig-linux-x86_64-0.14.0"
assert_eq "$("$ROOT/bin/zig")" "0.14.0" "bare ELF slotted and chmod 0755"

cp "$PKGSRC/lib/libhelper.so" "$WORK/disguised-shared-obj"
if "$BOLT" -r "$ROOT" "$WORK/disguised-shared-obj" 2>/dev/null; then
	fail "disguised .so should have been rejected via ELF headers"
fi

echo "==> 4. Testing script ingestion, './list' subcommand disambiguation & 'bolt list' flags"
(
	cd "$WORK"
	printf '#!/bin/sh\necho custom-list-script\n' > list
	chmod 0644 list
	# 'bolt list' must invoke the subcommand, NOT ingest ./list, and omit [bin: ...] by default
	LIST_DEFAULT="$("$BOLT" -r "$ROOT" list)"
	printf '%s\n' "$LIST_DEFAULT" | grep -q "nvim.*0.10.4, 0.11.0\*" || fail "'bolt list' missing nvim versions"
	if printf '%s\n' "$LIST_DEFAULT" | grep -q "\[bin:"; then
		fail "'bolt list' should not print [bin: ...] without -b/--bins/--verbose"
	fi
	LIST_SINGLE="$("$BOLT" -r "$ROOT" list nvim)"
	if printf '%s\n' "$LIST_SINGLE" | grep -q "\[bin:"; then
		fail "'bolt list nvim' should not print [bin: ...] by default"
	fi
	"$BOLT" -r "$ROOT" list -b | grep -q "nvim.*0.10.4, 0.11.0\*  \[bin: nvim\]" || fail "'bolt list -b' missing [bin: nvim]"
	"$BOLT" -r "$ROOT" list --bins zig | grep -q "zig.*0.14.0\*  \[bin: zig\]" || fail "'bolt list --bins zig' missing [bin: zig]"
	"$BOLT" -r "$ROOT" list --verbose nvim | grep -q "nvim.*0.10.4, 0.11.0\*  \[bin: nvim\]" || fail "'bolt list --verbose nvim' missing [bin: nvim]"
	if "$BOLT" -r "$ROOT" export -b 2>/dev/null; then
		fail "'-b' should be rejected outside 'bolt list'"
	fi
	# 'bolt ./list' must ingest the file
	"$BOLT" -r "$ROOT" ./list -n mylist -v 1.0
)
assert_eq "$("$ROOT/bin/mylist")" "custom-list-script" "./list ingested as script"

echo "==> 5. Testing --link directory mode for live local builds"
mkdir -p "$WORK/local-build/bin"
printf '#!/bin/sh\necho build-v1\n' > "$WORK/local-build/bin/localtool"
chmod 0755 "$WORK/local-build/bin/localtool"
"$BOLT" -r "$ROOT" --link "$WORK/local-build" -n localtool -v dev
assert_eq "$("$ROOT/bin/localtool")" "build-v1" "initial --link execution"
printf '#!/bin/sh\necho build-v2\n' > "$WORK/local-build/bin/localtool"
assert_eq "$("$ROOT/bin/localtool")" "build-v2" "live edit reflected via --link"

echo "==> 6. Testing non-aborting binary collision fallback & prefixed aliases"
mkdir -p "$WORK/impostor/bin"
printf '#!/bin/sh\necho impostor-nvim\n' > "$WORK/impostor/bin/nvim"
chmod 0755 "$WORK/impostor/bin/nvim"
tar -czf "$WORK/impostor-1.0.0.tar.gz" -C "$WORK" impostor

"$BOLT" -r "$ROOT" "$WORK/impostor-1.0.0.tar.gz"
assert_eq "$("$ROOT/bin/nvim")" "nvim-0.11.0-runtime-ok" "incumbent nvim default preserved"
assert_eq "$("$ROOT/bin/nvim-nvim")" "nvim-0.11.0-runtime-ok" "nvim-nvim specific alias wired"
assert_eq "$("$ROOT/bin/impostor-nvim")" "impostor-nvim" "impostor-nvim specific alias wired"
"$BOLT" -r "$ROOT" rm impostor
[ ! -e "$ROOT/bin/nvim-nvim" ] || fail "nvim-nvim alias should be pruned once collision ends"
[ ! -e "$ROOT/bin/impostor-nvim" ] || fail "impostor-nvim alias not cleaned up"
assert_eq "$("$ROOT/bin/nvim")" "nvim-0.11.0-runtime-ok" "nvim still active after impostor removal"

echo "==> 7. Testing natural strverscmp fallback (0.11.0 -> 0.10.4 over 0.9.0) & full removal"
printf 'nvim-0.9.0-runtime-ok\n' > "$PKGSRC/share/nvim/runtime/version.txt"
tar -czf "$WORK/nvim-linux64-v0.9.0.tar.gz" -C "$WORK/nvim-src" nvim-linux64
"$BOLT" -r "$ROOT" "$WORK/nvim-linux64-v0.9.0.tar.gz"
"$BOLT" -r "$ROOT" use nvim 0.11.0

"$BOLT" -r "$ROOT" info nvim | grep -q "0.11.0\*" || fail "bolt info active marker"
"$BOLT" -r "$ROOT" rm nvim 0.11.0
assert_eq "$("$ROOT/bin/nvim")" "nvim-0.10.4-runtime-ok" "active version fell back to 0.10.4 (not 0.9.0)"

"$BOLT" -r "$ROOT" rm nvim
[ ! -L "$ROOT/bin/nvim" ] || fail "bin/nvim not cleaned up"
[ ! -L "$ROOT/current/nvim" ] || fail "current/nvim not cleaned up"
[ ! -L "$ROOT/share/man/man1/nvim.1" ] || fail "man1/nvim.1 not cleaned up"

echo "==> 8. Testing read-only (0555) tarball directories & atomic --force reinstall"
mkdir -p "$WORK/ro-src/ropkg-1.0.0/bin"
printf '#!/bin/sh\necho ro-v1\n' > "$WORK/ro-src/ropkg-1.0.0/bin/ropkg"
chmod 0555 "$WORK/ro-src/ropkg-1.0.0/bin/ropkg" "$WORK/ro-src/ropkg-1.0.0/bin" "$WORK/ro-src/ropkg-1.0.0"
tar -czf "$WORK/ropkg-1.0.0.tar.gz" -C "$WORK/ro-src" ropkg-1.0.0
chmod -R u+w "$WORK/ro-src"

"$BOLT" -r "$ROOT" "$WORK/ropkg-1.0.0.tar.gz"
assert_eq "$("$ROOT/bin/ropkg")" "ro-v1" "0555 tarball installed"

printf '#!/bin/sh\necho ro-v1-reinstalled\n' > "$WORK/ro-src/ropkg-1.0.0/bin/ropkg"
chmod 0555 "$WORK/ro-src/ropkg-1.0.0/bin/ropkg" "$WORK/ro-src/ropkg-1.0.0/bin" "$WORK/ro-src/ropkg-1.0.0"
tar -czf "$WORK/ropkg-1.0.0.tar.gz" -C "$WORK/ro-src" ropkg-1.0.0
chmod -R u+w "$WORK/ro-src"

"$BOLT" -r "$ROOT" --force "$WORK/ropkg-1.0.0.tar.gz"
assert_eq "$("$ROOT/bin/ropkg")" "ro-v1-reinstalled" "atomic RENAME_EXCHANGE --force over 0555 slot"
"$BOLT" -r "$ROOT" rm ropkg
[ ! -d "$ROOT/packages/ropkg" ] || fail "0555 package directory was not deleted"

echo "==> 9. Testing copy-mode on symlink-to-directory & underscore name preservation"
mkdir -p "$WORK/real_dir/bin"
printf '#!/bin/sh\necho symdir-ok\n' > "$WORK/real_dir/bin/my_sym_tool"
chmod 0755 "$WORK/real_dir/bin/my_sym_tool"
ln -s "$WORK/real_dir" "$WORK/my_sym_dir-1.2.0"
"$BOLT" -r "$ROOT" "$WORK/my_sym_dir-1.2.0"
assert_eq "$("$ROOT/bin/my_sym_tool")" "symdir-ok" "copy-mode symlink-to-directory"
[ -d "$ROOT/packages/my_sym_dir/1.2.0" ] || fail "underscore package name my_sym_dir not preserved"

printf '#!/bin/sh\necho underscore-script-ok\n' > "$WORK/my_tool_script.sh"
"$BOLT" -r "$ROOT" "$WORK/my_tool_script.sh"
assert_eq "$("$ROOT/bin/my_tool_script")" "underscore-script-ok" "underscore preserved on single script"

echo "==> 10. Testing raw .gz single binary & .zip symlinked executable chmod"
gzip -c "$WORK/zig-linux-x86_64-0.14.0" > "$WORK/tree_sitter-linux-x64-v0.24.0.gz"
"$BOLT" -r "$ROOT" "$WORK/tree_sitter-linux-x64-v0.24.0.gz"
assert_eq "$("$ROOT/bin/tree_sitter")" "0.14.0" "raw .gz binary decompressed & slotted"

gzip -c "$PKGSRC/lib/libhelper.so" > "$WORK/badlib-1.0.gz"
if "$BOLT" -r "$ROOT" "$WORK/badlib-1.0.gz" 2>/dev/null; then
	fail "compressed .so should have been rejected"
fi
printf 'plain text not an archive\n' > "$WORK/notes.txt"
if "$BOLT" -r "$ROOT" "$WORK/notes.txt" 2>/dev/null; then
	fail "uncompressed plain text should have been rejected"
fi

mkdir -p "$WORK/zippkg/bin" "$WORK/zippkg/lib"
printf '#!/bin/sh\necho zip-symlink-ok\n' > "$WORK/zippkg/lib/ziptool.sh"
chmod 0644 "$WORK/zippkg/lib/ziptool.sh"
ln -s ../lib/ziptool.sh "$WORK/zippkg/bin/ziptool"
(cd "$WORK" && zip -qry "$WORK/ziptool-2.0.0.zip" zippkg)
"$BOLT" -r "$ROOT" "$WORK/ziptool-2.0.0.zip"
assert_eq "$("$ROOT/bin/ziptool")" "zip-symlink-ok" ".zip symlink target chmod 0755"

echo "==> 11. Testing foreign-arch / wrong-endian ELF rejection"
python3 - "$WORK/zig-linux-x86_64-0.14.0" "$WORK/foreign-arch-bin" "$WORK/foreign-endian-bin" << 'PY'
import shutil, sys
src, dst_arch, dst_end = sys.argv[1], sys.argv[2], sys.argv[3]
data = bytearray(open(src, "rb").read())
# Patch e_machine (offset 18..20 LE) to EM_SPARC (2) which matches neither x86_64 nor aarch64/riscv
arch_copy = bytearray(data)
arch_copy[18] = 2
arch_copy[19] = 0
open(dst_arch, "wb").write(arch_copy)
# Flip EI_DATA (offset 5) between LSB(1) and MSB(2)
end_copy = bytearray(data)
end_copy[5] = 2 if data[5] == 1 else 1
open(dst_end, "wb").write(end_copy)
PY
if "$BOLT" -r "$ROOT" "$WORK/foreign-arch-bin" 2>/dev/null; then
	fail "foreign-arch ELF should have been rejected"
fi
if "$BOLT" -r "$ROOT" "$WORK/foreign-endian-bin" 2>/dev/null; then
	fail "wrong-endian ELF should have been rejected"
fi

echo "==> 12. Testing hyphenated date & channel (dev/nightly) version inference + naked compile"
mkdir -p "$WORK/odinsrc/bin"
printf '#!/bin/sh\necho odin-ok\n' > "$WORK/odinsrc/bin/odin"
chmod 0755 "$WORK/odinsrc/bin/odin"
tar -czf "$WORK/odin-linux-amd64-dev-2026-12.tar.gz" -C "$WORK" odinsrc
"$BOLT" -r "$ROOT" "$WORK/odin-linux-amd64-dev-2026-12.tar.gz"
assert_eq "$(readlink "$ROOT/current/odin")" "../packages/odin/dev-2026.12" "odin@dev-2026.12 inferred"

mkdir -p "$WORK/nvnightly/bin"
printf '#!/bin/sh\necho nightly-ok\n' > "$WORK/nvnightly/bin/nvnightly"
chmod 0755 "$WORK/nvnightly/bin/nvnightly"
tar -czf "$WORK/neovim-nightly-linux64.tar.gz" -C "$WORK" nvnightly
"$BOLT" -r "$ROOT" "$WORK/neovim-nightly-linux64.tar.gz"
assert_eq "$(readlink "$ROOT/current/neovim")" "../packages/neovim/nightly" "neovim@nightly inferred"

# Verify compilation succeeds even without external -D_GNU_SOURCE flag
cc -std=c17 -Wall -Wextra -Wpedantic -o "$WORK/bolt-naked" main.c util.c detect.c ingest.c commands.c -larchive

echo "==> 13. Testing 'bolt export' (default freeze, --all, filter, --json, and empty root)"
EMPTY_ROOT="$TMP/empty-root"
assert_eq "$("$BOLT" -r "$EMPTY_ROOT" export)" "" "empty root export produces zero lines"
assert_eq "$("$BOLT" -r "$EMPTY_ROOT" export --json)" "[]" "empty root JSON export produces []"

# Install a second version of odin so we can verify active-only vs --all
tar -czf "$WORK/odin-linux-amd64-dev-2026-11.tar.gz" -C "$WORK" odinsrc
"$BOLT" -r "$ROOT" "$WORK/odin-linux-amd64-dev-2026-11.tar.gz"
"$BOLT" -r "$ROOT" use odin dev-2026.12

assert_eq "$("$BOLT" -r "$ROOT" export odin)" "odin@dev-2026.12" "single-package active export"
ALL_ODIN="$("$BOLT" -r "$ROOT" export --all odin | tr '\n' ' ')"
assert_eq "$ALL_ODIN" "odin@dev-2026.11 odin@dev-2026.12 " "--all exports natural-sorted versions"

"$BOLT" -r "$ROOT" export | grep -qx "localtool@dev" || fail "export missing localtool@dev"
"$BOLT" -r "$ROOT" export | grep -qx "odin@dev-2026.12" || fail "export missing odin@dev-2026.12"
if "$BOLT" -r "$ROOT" export | grep -qx "odin@dev-2026.11"; then
	fail "default export should not include inactive version odin@dev-2026.11"
fi

"$BOLT" -r "$ROOT" export --json | python3 -c '
import json, sys
items = {entry["name"]: entry for entry in json.load(sys.stdin)}
assert items["odin"]["active"] == "dev-2026.12"
assert items["odin"]["versions"] == ["dev-2026.11", "dev-2026.12"]
assert items["odin"]["linked_to"] is None
assert items["localtool"]["active"] == "dev"
assert items["localtool"]["linked_to"].endswith("/work/local-build")
assert items["localtool"]["binaries"] == ["localtool"]
'

echo "==> 14. Testing binary filtering (--no-shadow, --exclude, --only, persistence & bundled lookups)"
SYSBIN="$WORK/sysbin"
mkdir -p "$SYSBIN"
printf '#!/bin/sh\necho system-clang\n' > "$SYSBIN/clang"
printf '#!/bin/sh\necho system-lld\n' > "$SYSBIN/ld.lld"
chmod 0755 "$SYSBIN/clang" "$SYSBIN/ld.lld"

SWIFTSRC="$WORK/swift-src/swift-6.4.3"
mkdir -p "$SWIFTSRC/bin" "$SWIFTSRC/share/man/man1"
printf '#!/bin/sh\necho bundled-swift-clang-6.4.3\n' > "$SWIFTSRC/bin/clang"
printf '#!/bin/sh\necho bundled-clangxx\n' > "$SWIFTSRC/bin/clang++"
printf '#!/bin/sh\necho bundled-lld\n' > "$SWIFTSRC/bin/ld.lld"
printf '#!/bin/sh\necho bundled-ar\n' > "$SWIFTSRC/bin/llvm-ar"
printf '#!/bin/sh\necho swiftc-ok\n' > "$SWIFTSRC/bin/swiftc"
printf '#!/bin/sh\necho lsp-ok\n' > "$SWIFTSRC/bin/sourcekit-lsp"
# Mock swift driver that invokes its adjacent bundled clang via /proc/self/exe (readlink -f "$0")
cat > "$SWIFTSRC/bin/swift" << 'EOF'
#!/bin/sh
SELF_DIR="$(dirname "$(readlink -f "$0")")"
echo "swift->$( "$SELF_DIR/clang" )"
EOF
chmod 0755 "$SWIFTSRC/bin/"*
printf '.TH SWIFT 1\n' > "$SWIFTSRC/share/man/man1/swift.1"
printf '.TH CLANG 1\n' > "$SWIFTSRC/share/man/man1/clang.1"
tar -czf "$WORK/swift-6.4.3-linux-x86_64.tar.gz" -C "$WORK/swift-src" swift-6.4.3

# 14a. Unfiltered install initially exposes bundled clang
"$BOLT" -r "$ROOT" "$WORK/swift-6.4.3-linux-x86_64.tar.gz"
[ -L "$ROOT/bin/clang" ] || fail "unfiltered swift should initially link bin/clang"
[ -L "$ROOT/share/man/man1/clang.1" ] || fail "unfiltered swift should initially link clang.1"

# 14b. Live post-install --no-shadow hides supplementary binaries already on system PATH
#      even when $ROOT/bin is already prepended to PATH!
PATH="$ROOT/bin:$SYSBIN:$PATH" "$BOLT" -r "$ROOT" filter swift --no-shadow
[ ! -e "$ROOT/bin/clang" ] || fail "--no-shadow did not unlink bin/clang"
[ ! -e "$ROOT/bin/ld.lld" ] || fail "--no-shadow did not unlink bin/ld.lld"
[ ! -e "$ROOT/share/man/man1/clang.1" ] || fail "--no-shadow did not unlink man1/clang.1"
[ -L "$ROOT/bin/swift" ] || fail "--no-shadow unlinked swift"
[ -L "$ROOT/share/man/man1/swift.1" ] || fail "--no-shadow unlinked swift.1"
assert_eq "$(PATH="$ROOT/bin:$SYSBIN:$PATH" clang)" "system-clang" "system clang restored on PATH"
assert_eq "$("$ROOT/bin/swift")" "swift->bundled-swift-clang-6.4.3" "swift still finds adjacent bundled clang"

# 14c. Glob --exclude and --only filtering + typo guard
"$BOLT" -r "$ROOT" filter swift --exclude 'clang*,*lld*,llvm-*'
[ ! -e "$ROOT/bin/clang++" ] || fail "--exclude did not hide clang++"
[ ! -e "$ROOT/bin/llvm-ar" ] || fail "--exclude did not hide llvm-ar"
[ -L "$ROOT/bin/sourcekit-lsp" ] || fail "--exclude hid sourcekit-lsp"

"$BOLT" -r "$ROOT" filter swift --only 'swift,swiftc'
[ ! -e "$ROOT/bin/sourcekit-lsp" ] || fail "--only did not hide sourcekit-lsp"
[ -L "$ROOT/bin/swift" ] && [ -L "$ROOT/bin/swiftc" ] || fail "--only hid swift/swiftc"
"$BOLT" -r "$ROOT" info swift | grep -q "filter:   only=swift,swiftc" || fail "bolt info missing filter line"
"$BOLT" -r "$ROOT" info swift | grep -q "filtered: clang clang++ ld.lld llvm-ar sourcekit-lsp" || fail "bolt info missing filtered list"

if "$BOLT" -r "$ROOT" filter swift --only 'swfit*' 2>/dev/null; then
	fail "0-match filter typo should have failed without --force"
fi
[ -L "$ROOT/bin/swift" ] || fail "failed filter mutated active links"

# 14d. Filter persists automatically when installing a new version of the same package
printf '#!/bin/sh\necho bundled-swift-clang-6.5.0\n' > "$SWIFTSRC/bin/clang"
chmod 0755 "$SWIFTSRC/bin/clang"
tar -czf "$WORK/swift-6.5.0-linux-x86_64.tar.gz" -C "$WORK/swift-src" swift-6.4.3
"$BOLT" -r "$ROOT" "$WORK/swift-6.5.0-linux-x86_64.tar.gz"
[ ! -e "$ROOT/bin/clang" ] || fail "saved package filter did not persist to 6.5.0 upgrade"
assert_eq "$("$ROOT/bin/swift")" "swift->bundled-swift-clang-6.5.0" "6.5.0 swift uses 6.5.0 bundled clang"

# 14e. --reset restores all binaries; versioned rm cleans up .bolt-filter
"$BOLT" -r "$ROOT" filter swift --reset
[ -L "$ROOT/bin/clang" ] && [ -L "$ROOT/bin/sourcekit-lsp" ] || fail "--reset did not re-expose all binaries"
"$BOLT" -r "$ROOT" filter swift --only 'swift'
"$BOLT" -r "$ROOT" rm swift 6.5.0
"$BOLT" -r "$ROOT" rm swift 6.4.3
[ ! -e "$ROOT/packages/swift" ] || fail "packages/swift directory not cleaned up after last version removed"

echo "==> 15. Testing llvm + swift co-installation, 'bolt prefer', and automatic failover"
LLVMSRC="$WORK/llvm-src/llvm-19.1.0"
mkdir -p "$LLVMSRC/bin" "$LLVMSRC/share/man/man1"
printf '#!/bin/sh\necho llvm-clang-19\n' > "$LLVMSRC/bin/clang"
printf '#!/bin/sh\necho llvm-lldb-19\n' > "$LLVMSRC/bin/lldb"
printf '#!/bin/sh\necho llvm-opt-19\n' > "$LLVMSRC/bin/opt"
chmod 0755 "$LLVMSRC/bin/"*
printf '.TH CLANG 1 "LLVM 19"\n' > "$LLVMSRC/share/man/man1/clang.1"
tar -czf "$WORK/llvm-19.1.0-linux-x86_64.tar.gz" -C "$WORK/llvm-src" llvm-19.1.0

SWCO="$WORK/swco-src/swift-6.4.3"
mkdir -p "$SWCO/bin" "$SWCO/share/man/man1"
printf '#!/bin/sh\necho swift-clang-6.4.3\n' > "$SWCO/bin/clang"
printf '#!/bin/sh\necho swift-lldb-6.4.3\n' > "$SWCO/bin/lldb"
printf '#!/bin/sh\necho swift-driver-6.4.3\n' > "$SWCO/bin/swift"
chmod 0755 "$SWCO/bin/"*
printf '.TH CLANG 1 "Swift 6.4.3"\n' > "$SWCO/share/man/man1/clang.1"
printf '.TH SWIFT 1 "Swift 6.4.3"\n' > "$SWCO/share/man/man1/swift.1"
tar -czf "$WORK/swift-6.4.3-coexist.tar.gz" -C "$WORK/swco-src" swift-6.4.3

"$BOLT" -r "$ROOT" "$WORK/llvm-19.1.0-linux-x86_64.tar.gz"
"$BOLT" -r "$ROOT" "$WORK/swift-6.4.3-coexist.tar.gz"

# Both packages installed cleanly; llvm keeps default clang & lldb while prefixed aliases exist for both
assert_eq "$("$ROOT/bin/clang")" "llvm-clang-19" "llvm keeps default clang"
assert_eq "$("$ROOT/bin/lldb")" "llvm-lldb-19" "llvm keeps default lldb"
assert_eq "$("$ROOT/bin/llvm-clang")" "llvm-clang-19" "llvm-clang alias works"
assert_eq "$("$ROOT/bin/swift-clang")" "swift-clang-6.4.3" "swift-clang alias works"
assert_eq "$("$ROOT/bin/swift")" "swift-driver-6.4.3" "non-colliding swift binary works"
[ ! -e "$ROOT/bin/swift-swift" ] || fail "non-colliding binary should not create swift-swift clutter"
assert_eq "$(readlink "$ROOT/share/man/man1/clang.1")" "../../../current/llvm/share/man/man1/clang.1" "clang.1 tracks llvm"

# Granular per-binary preference: prefer swift only for lldb, keep llvm for clang!
"$BOLT" -r "$ROOT" prefer swift lldb
assert_eq "$("$ROOT/bin/lldb")" "swift-lldb-6.4.3" "lldb switched to swift"
assert_eq "$("$ROOT/bin/llvm-lldb")" "llvm-lldb-19" "llvm-lldb still callable"
assert_eq "$("$ROOT/bin/clang")" "llvm-clang-19" "clang stayed on llvm"
"$BOLT" -r "$ROOT" prefer | grep -q "lldb.*-> swift" || fail "'bolt prefer' status output"

# Package-wide preference: prefer swift for all its binaries (and manpages follow!)
"$BOLT" -r "$ROOT" prefer swift
assert_eq "$("$ROOT/bin/clang")" "swift-clang-6.4.3" "clang switched to swift"
assert_eq "$(readlink "$ROOT/share/man/man1/clang.1")" "../../../current/swift/share/man/man1/clang.1" "clang.1 switched to swift"

# Switch back to llvm, then remove llvm and verify swift automatically inherits default clang & prunes aliases
"$BOLT" -r "$ROOT" prefer llvm
assert_eq "$("$ROOT/bin/clang")" "llvm-clang-19" "clang switched back to llvm"
"$BOLT" -r "$ROOT" rm llvm
assert_eq "$("$ROOT/bin/clang")" "swift-clang-6.4.3" "swift automatically inherited default clang after llvm removal"
[ ! -e "$ROOT/bin/swift-clang" ] || fail "swift-clang disambiguation alias should be pruned once sole provider"
[ ! -e "$ROOT/bin/llvm-clang" ] || fail "llvm-clang not cleaned up"

echo "==> 16. Testing 'bolt clean' (dead .staging-*, recycled PIDs, broken --link, dangling links & --dry-run)"
# 16a. Clean root initially reports nothing to clean and preserves inactive versions (odin@dev-2026.11)
"$BOLT" -r "$ROOT" clean | grep -q "nothing to clean" || fail "expected nothing to clean on healthy root"
[ -d "$ROOT/packages/odin/dev-2026.11" ] || fail "clean should never delete valid inactive versions"

# 16b. Seed dead staging dirs (including read-only 0555 dir & recycled PID $$ shell which is not 'bolt'),
#      dead .bolt-tmp symlinks, orphaned package dir, broken --link build dir, and dangling symlinks
mkdir -p "$ROOT/packages/.staging-999999/ro-sub"
dd if=/dev/zero of="$ROOT/packages/.staging-999999/ro-sub/payload.bin" bs=1024 count=64 2>/dev/null
chmod 0555 "$ROOT/packages/.staging-999999/ro-sub" "$ROOT/packages/.staging-999999"

# Recycled PID test: $$ is alive, but /proc/$$/comm is sh/dash/bash (NOT 'bolt'), so it MUST be cleaned!
mkdir -p "$ROOT/packages/.staging-$$"
printf 'recycled\n' > "$ROOT/packages/.staging-$$/junk"

mkdir -p "$ROOT/packages/orphan_pkg"
printf 'only ghost\n' > "$ROOT/packages/orphan_pkg/.bolt-filter"
ln -s /nonexistent "$ROOT/current/.bolt-tmp-999999-ghost"
ln -s ../packages/ghost/1.0.0 "$ROOT/current/ghost"
ln -s ../current/ghost/bin/ghost "$ROOT/bin/ghost"

mkdir -p "$WORK/ephemeral-build/bin"
printf '#!/bin/sh\necho eph\n' > "$WORK/ephemeral-build/bin/ephtool"
chmod 0755 "$WORK/ephemeral-build/bin/ephtool"
"$BOLT" -r "$ROOT" --link "$WORK/ephemeral-build" -n ephtool -v dev
rm -rf "$WORK/ephemeral-build"

# Dry run previews without deleting
"$BOLT" -r "$ROOT" clean --dry-run | grep -q "dry run:" || fail "clean --dry-run summary missing"
[ -d "$ROOT/packages/.staging-999999" ] || fail "--dry-run deleted .staging-999999"

# Real clean sweeps everything useless while leaving active & valid inactive packages intact
"$BOLT" -r "$ROOT" clean | grep -q "cleaned " || fail "clean summary missing"
[ ! -e "$ROOT/packages/.staging-999999" ] || fail ".staging-999999 not removed"
[ ! -e "$ROOT/packages/.staging-$$" ] || fail "recycled-PID .staging-$$ not removed"
[ ! -e "$ROOT/packages/orphan_pkg" ] || fail "orphaned package dir not removed"
[ ! -e "$ROOT/packages/ephtool" ] || fail "broken --link package dir not removed"
[ ! -L "$ROOT/current/ephtool" ] && [ ! -L "$ROOT/bin/ephtool" ] || fail "broken --link symlinks not removed"
[ ! -L "$ROOT/current/ghost" ] && [ ! -L "$ROOT/bin/ghost" ] || fail "dangling ghost symlinks not removed"
[ ! -L "$ROOT/current/.bolt-tmp-999999-ghost" ] || fail ".bolt-tmp symlink not removed"
[ -d "$ROOT/packages/odin/dev-2026.11" ] || fail "inactive odin@dev-2026.11 was harmed by clean"
assert_eq "$("$ROOT/bin/swift")" "swift-driver-6.4.3" "active packages unaffected by clean"

# Second run is idempotent ('prune' alias also works)
"$BOLT" -r "$ROOT" prune | grep -q "nothing to clean" || fail "second clean/prune should have nothing left"

echo "ALL TESTS PASSED!"
