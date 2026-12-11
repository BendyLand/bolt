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

echo "==> 4. Testing script ingestion & './list' subcommand disambiguation"
(
	cd "$WORK"
	printf '#!/bin/sh\necho custom-list-script\n' > list
	chmod 0644 list
	# 'bolt list' must invoke the subcommand, NOT ingest ./list
	"$BOLT" -r "$ROOT" list | grep -q "nvim" || fail "'bolt list' did not run subcommand"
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

echo "==> 6. Testing binary collision protection & clean staging rollback"
mkdir -p "$WORK/impostor/bin"
printf '#!/bin/sh\necho hijacked\n' > "$WORK/impostor/bin/nvim"
chmod 0755 "$WORK/impostor/bin/nvim"
tar -czf "$WORK/impostor-1.0.0.tar.gz" -C "$WORK" impostor

if "$BOLT" -r "$ROOT" "$WORK/impostor-1.0.0.tar.gz" 2>/dev/null; then
	fail "collision on bin/nvim should have failed without --force"
fi
assert_eq "$("$ROOT/bin/nvim")" "nvim-0.11.0-runtime-ok" "nvim not hijacked"
[ -z "$(find "$ROOT/packages" -maxdepth 1 -name '.staging-*')" ] || fail "leftover staging dir"

echo "==> 7. Testing info, version removal with fallback, and full package removal"
"$BOLT" -r "$ROOT" info nvim | grep -q "0.11.0\*" || fail "bolt info active marker"
"$BOLT" -r "$ROOT" rm nvim 0.11.0
assert_eq "$("$ROOT/bin/nvim")" "nvim-0.10.4-runtime-ok" "active version fell back to 0.10.4"

"$BOLT" -r "$ROOT" rm nvim
[ ! -L "$ROOT/bin/nvim" ] || fail "bin/nvim not cleaned up"
[ ! -L "$ROOT/current/nvim" ] || fail "current/nvim not cleaned up"
[ ! -L "$ROOT/share/man/man1/nvim.1" ] || fail "man1/nvim.1 not cleaned up"

echo "ALL TESTS PASSED!"
