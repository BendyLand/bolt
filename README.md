# bolt

`bolt` is a zero-registry local package and binary slotter for Linux. Point it at a downloaded tarball, `.zip`, `.AppImage`, standalone ELF binary, `#!` script, or local build directory—`bolt` detects the format via magic bytes, infers the package name and version, extracts or slots it, and wires executables (and man pages) through a single managed directory on your `$PATH`.

No SQLite database, no JSON manifest, and no wrapper scripts that break `/proc/self/exe` relative runtime lookups.

## Requirements & Build

- C11 compiler (`cc`, `clang`, or `gcc`)
- `libarchive` development headers (`libarchive-dev` / `libarchive`)

```bash
make
make test
```

(Or with [`lash`](https://github.com/BendyLand/lash): `lash build && lash test`.)

## Setup

Add `bolt`'s managed `bin` directory to your `$PATH` once (and optionally `share/man` to `$MANPATH`):

```bash
export PATH="$HOME/.local/share/bolt/bin:$PATH"
export MANPATH="$HOME/.local/share/bolt/share/man:${MANPATH:-}"
```

You can even let `bolt` manage itself:

```bash
./bolt ./bolt -v 0.1.5
```

## Usage

File ingestion is the default action—no `install` subcommand needed:

```bash
# Archives (.tar.gz, .tar.xz, .tar.zst, .zip, .7z) & raw compressed binaries (.gz, .xz, .zst)
bolt ~/Downloads/nvim-linux64-v0.11.0.tar.gz
bolt ~/Downloads/zig-linux-x86_64-0.14.0.tar.xz
bolt ~/Downloads/tree-sitter-linux-x64.gz

# Standalone ELF binaries, AppImages, and #! scripts (chmod 0755 applied automatically)
bolt ~/Downloads/jq-linux-amd64
bolt ~/Downloads/Blender-4.2.0.AppImage
bolt ./deploy.sh -n deploy -v 1.0.0

# Copy a directory into an immutable version slot
bolt ./dist/mytool -n mytool -v 1.2.0

# Symlink a local build directory in-place so rebuilds take effect immediately
bolt --link ./build -n mytool -v dev

# Filter fat toolchains (e.g. Swift bundling clang/lld/llvm) at install time:
bolt ~/Downloads/swift-6.4.3.tar.gz --only 'swift*,sourcekit-lsp'
bolt ~/Downloads/swift-6.4.3.tar.gz --exclude 'clang*,*lld*,llvm-*'
bolt ~/Downloads/swift-6.4.3.tar.gz --no-shadow
```

> **Path disambiguation:** If an argument contains `/` (e.g. `./list`) or exists on disk without colliding with a reserved subcommand (`list`, `export`, `filter`, `prefer`, `use`, `rm`, `clean`, `prune`, `info`, `help`, `version`), `bolt` treats it as an install target.

### Management Commands

```bash
# List all installed packages and versions (* = active)
bolt list
bolt list nvim
bolt list -b         # include exposed binaries (--bins / --verbose)

# Export active pkg@ver lines (like 'pip freeze'; silent when empty)
bolt export
bolt export > bolt-packages.txt
bolt export --all    # include inactive installed versions
bolt export --json   # structured JSON (versions, binaries, --link paths)

# Show active version, physical location, all versions, binaries, aliases, and man pages
bolt info nvim

# Inspect or switch which package owns shared binaries (e.g. llvm + swift both ship clang & lldb)
bolt prefer                      # list colliding binaries, active default owner, and <pkg>-<bin> aliases
bolt prefer llvm                 # prefer llvm for all shared binaries it provides
bolt prefer swift lldb           # prefer swift specifically for 'lldb' while keeping llvm for 'clang'

# Filter which binaries an already-installed package exposes on $PATH
# (unexposed binaries remain intact inside packages/<pkg>/<ver>/bin/ for internal use)
bolt filter swift                                  # inspect current filter & hidden binaries
bolt filter swift --only 'swift*,sourcekit-lsp'    # whitelist globs
bolt filter swift --exclude 'clang*,*lld*,llvm-*'  # blacklist globs
bolt filter swift --no-shadow                      # hide supplementary binaries already on $PATH
bolt filter swift --reset                          # clear filters and expose all binaries

# Atomically switch the active version of a package
bolt use nvim 0.10.4

# Remove a single version (auto-falls back if removing the active version)
bolt rm nvim 0.10.4

# Remove a package and all of its versions and symlinks
bolt rm nvim

# Sweep leftover .staging-* dirs from interrupted runs, broken --link slots, and dangling symlinks
bolt clean --dry-run
bolt clean
```

## Options & Environment

| Option | Description |
| --- | --- |
| `-n`, `--name <name>` | Override inferred package name |
| `-v`, `--version-tag <ver>` | Override inferred package version (defaults to filename version or file `mtime` `YYYY.MM.DD`) |
| `-l`, `--link` | Symlink a local directory, binary, or script instead of copying |
| `-o`, `--only <globs>` | Only expose binaries matching comma-separated globs (e.g. `'swift*,sourcekit-lsp'`) |
| `-x`, `--exclude <globs>` | Hide binaries matching comma-separated globs (e.g. `'clang*,*lld*,llvm-*'`) |
| `-S`, `--no-shadow` | Skip supplementary binaries that already exist elsewhere on `$PATH` (or belong to another `bolt` package) |
| `--reset` | Clear saved package binary filters and expose all package executables |
| `-f`, `--force` | Overwrite an existing `<pkg>@<ver>` slot or claim colliding default binary aliases on install |
| `-b`, `--bins`, `--verbose` | Include exposed binaries (`[bin: ...]`) in `bolt list` |
| `-a`, `--all` | Include inactive installed version slots in `bolt export` |
| `-j`, `--json` | Emit structured JSON array in `bolt export` |
| `-d`, `--dry-run` | Preview items and disk space reclaimable by `bolt clean` without deleting |
| `-r`, `--root <dir>` | Override root directory for this invocation |
| `-h`, `--help` | Show usage help |
| `-V`, `--version` | Print `bolt` version |

**Root resolution order:**
1. `-r` / `--root <dir>`
2. `$BOLT_ROOT`
3. `$XDG_DATA_HOME/bolt`
4. `~/.local/share/bolt`

## How It Works

### 1. Magic-Byte Classification
Instead of trusting file extensions, `bolt` inspects `stat()` and the first 64 bytes of the target:
- **Directory (`S_ISDIR`)**: Scans `bin/` (or top-level executables when no `bin/` directory exists) and copies or `--link`s into a version slot.
- **ELF (`\x7fELF`)**: Inspects ELF headers and program headers (`PT_INTERP` / `DF_1_PIE` vs `DT_SONAME`) to accept executables and PIEs while rejecting bare `.so` shared libraries and `.o` objects.
- **Script (`#!`)**: Validates the shebang interpreter path and sets `0755`.
- **Archive**: Streams extraction via `libarchive` into `packages/.staging-<pid>` on the same filesystem, strips redundant single top-level wrapper folders, filters out internal `libexec/` helpers and `.so` files, atomically renames into place, and reconciles symlinks.

### 2. Overlapping Toolchains: `prefer` vs. `filter`
Fat bundles like `swift` often ship an entire copy of `clang`, `lld`, `lldb`, and `llvm-*` inside `bin/`. `bolt` gives you two ways to handle overlap without wrapper scripts or removing packages:

- **Coexist & switch defaults (`bolt prefer`):** Installing `swift` alongside `llvm` succeeds automatically. The incumbent package keeps the general command while every colliding provider gets a `<pkg>-<bin>` alias:
  ```text
  ~/.local/share/bolt/bin/
  ├── clang       -> ../current/llvm/bin/clang    # active default (switch with 'bolt prefer')
  ├── llvm-clang  -> ../current/llvm/bin/clang    # explicit llvm binary
  ├── swift-clang -> ../current/swift/bin/clang   # explicit swift binary
  └── swift       -> ../current/swift/bin/swift   # non-colliding (no swift-swift clutter)
  ```
  - Prefixing `<pkg>-<bin>` (rather than suffixing) preserves both `/proc/self/exe` relative lookups and `argv[0]` multicall driver suffixes like `swift-clang++` and `swift-ld.lld`.
  - Run `bolt prefer swift` to switch all shared defaults to `swift`, or `bolt prefer swift lldb` to switch only `lldb` while keeping `llvm` for `clang`. Colliding man pages (e.g. `man1/clang.1`) follow the active binary owner automatically.
  - Uninstalling or filtering one provider automatically promotes the surviving package to the general command and prunes the `<pkg>-<bin>` links.

- **Hide supplementary binaries (`bolt filter`):** When you don't want a bundle's extra binaries on `$PATH` at all (for example, so `clang` falls through to `/usr/bin/clang`), filter them at install time or post-install with `--only`, `--exclude`, or `--no-shadow`. Hidden executables remain intact with `0755` permissions inside `packages/<pkg>/<ver>/bin/` so internal toolchain calls still work, and rules persist across upgrades in `packages/<pkg>/.bolt-filter`.

### 3. Two-Hop Symlink Layout

```text
~/.local/share/bolt/
├── bin/
│   └── nvim -> ../current/nvim/bin/nvim
├── share/
│   └── man/man1/
│       └── nvim.1 -> ../../../current/nvim/share/man/man1/nvim.1
├── current/
│   └── nvim -> ../packages/nvim/0.11.0
└── packages/
    └── nvim/
        ├── 0.10.4/
        └── 0.11.0/
            ├── bin/nvim
            └── share/nvim/runtime/...
```

- **Atomic `O(1)` version switching:** Switching versions flips `current/<pkg>` via `renameat2()`. Symlinks inside `bin/` remain untouched unless executables were added or removed between versions.
- **Relocatable bundle compatibility:** Programs like Neovim, Zig, and Blender locate bundled runtimes via `readlink("/proc/self/exe")`. Because the kernel resolves both symlink hops down to `packages/<pkg>/<ver>/bin/<exe>`, adjacent `lib/` and `share/` directories work natively without wrapper scripts or `LD_LIBRARY_PATH`.
