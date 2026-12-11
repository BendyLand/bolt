Yes—that exact mental model works cleanly, and making file ingestion the default action (`bolt <target>`) removes almost all friction. You add a single managed `bin/` directory to `$PATH` once, and from then on `bolt` owns unpacking, layout detection, version slotting, and symlink wiring.

### 1. Routing `bolt <target>` Without Subcommand Clutter

In C, `main()` can distinguish a target path from management commands (`list`, `use`, `rm`, `info`) with a fast `stat()` check before parsing subcommands:

1. If `argv[1]` contains a `/` (e.g., `./list` or `~/Downloads/foo.tar.gz`) or `stat(argv[1], &st)` succeeds on disk and doesn't collide with a reserved subcommand name, treat it straight as an install target.
2. Inspect the `stat` mode and the **first 64 bytes** of the file rather than trusting file extensions:

| Input Detected via `stat()` + Magic Bytes | What `bolt` Does |
| --- | --- |
| **Directory** (`S_ISDIR`) | Scans for `bin/` or top-level executables; copies (or links with `--link` for local builds) into a version slot. |
| **ELF Binary or `.AppImage**` (`\x7fELF` header) | Sets `0755` permissions, checks `Elf64_Ehdr.e_type` to ensure it isn't a bare `.so` library, and slots it directly. |
| **Script** (`#!` header) | Verifies the interpreter line, sets `0755`, and slots it as a single executable. |
| **Archive** (everything else handed to `libarchive`) | Streams extraction into a temporary staging folder on the same filesystem, strips any redundant single root folder, classifies executables, and moves it into place. |

---

### 2. The "Filesystem-as-Registry" Two-Hop Trick

You don't even need a SQLite or JSON registry file to track active versions. A two-hop symlink layout gives you instant queries, zero-race switching, and full compatibility with relocatable Linux bundles:

```text
~/.local/share/bolt/
├── bin/                        # The ONLY directory added to $PATH
│   └── nvim -> ../current/nvim/bin/nvim
├── share/
│   └── man/man1/               # Optional: added to $MANPATH
│       └── nvim.1 -> ../../../current/nvim/share/man/man1/nvim.1
├── current/                    # Active version pointers (1 symlink per package)
│   └── nvim -> ../packages/nvim/0.11.0
└── packages/                   # Immutable extracted payloads
    └── nvim/
        ├── 0.10.4/
        └── 0.11.0/
            ├── bin/nvim
            └── share/nvim/runtime/...

```

Why the intermediate `current/<pkg>` hop matters:

* **O(1) multi-binary version switching:** If an archive like LLVM or Go exposes 15 binaries and 20 man pages, switching versions only flips **one** symlink (`current/llvm` -> `../packages/llvm/19.1.0`) via `renameat2()`. None of the symlinks inside `bin/` need to be touched unless the new version adds or removes executable names.
* **Preserves `/proc/self/exe` relative lookups:** Portable tarballs like Neovim, Zig, and Blender find their bundled `lib/` or `runtime/` directories by calling `readlink("/proc/self/exe")` at startup. Because the Linux kernel resolves *all* symlink hops down to the real physical path (`.../packages/nvim/0.11.0/bin/nvim`), those programs still find their adjacent data directories automatically without wrapper scripts or `LD_LIBRARY_PATH` hacks.

---

### 3. Three Edge Cases Worth Solving Early in C

* **Messy vendor filenames:** Real-world downloads look like `nvim-linux64-v0.11.0.tar.gz`, `zig-linux-x86_64-0.14.0.tar.xz`, or just `discord.tar.gz`. A simple C tokenizer that strips archive extensions and known OS/arch tokens (`linux`, `linux64`, `x86_64`, `amd64`, `aarch64`, `gnu`, `musl`) cleanly isolates `nvim` + `0.11.0` in 95% of cases. When no version string exists in the filename, you can fall back to `latest` (or the file's `mtime` date like `2026.12.11`) and allow `-n <name> -v <ver>` overrides.
* **Executable over-matching inside tarballs:** Tarballs often leave `0755` permissions on bundled `.so` files, internal helper binaries inside `libexec/`, or Python scripts inside `share/`. Restricting auto-linking strictly to `bin/` when a `bin/` directory exists—and falling back to top-level directory ELF/script files only when no `bin/` directory exists—prevents polluting `$PATH` with internal helpers.
* **Staging and binary collisions:** Always extract into `packages/.staging-<pid>` first. Before committing, iterate over the discovered executables and check `readlinkat()` on `bolt/bin/<exe>`: if a symlink already exists and points to `../current/<other_pkg>/...`, abort cleanly (or require `--force`) so installing one tarball never silently hijacks an executable owned by another package.

Do you want to target user-space by default (`~/.local/share/bolt`) with an optional system-wide root mode (`/opt/bolt` + `/usr/local/bin`), or design it strictly around a single global root directory?
