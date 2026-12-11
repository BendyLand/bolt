/* clang-format off */
#include "bolt.h"
/* clang-format on */

#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

const char* target_kind_str(target_kind_t kind)
{
	switch (kind) {
	case TARGET_DIR:     return "directory";
	case TARGET_ELF:     return "elf";
	case TARGET_SCRIPT:  return "script";
	case TARGET_ARCHIVE: return "archive";
	default:             return "unknown";
	}
}

bool is_valid_token(const char* s)
{
	if (!s || !*s) return false;
	if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return false;
	if (s[0] == '.') return false;
	for (const char* p = s; *p; p++) {
		if (*p == '/' || isspace((unsigned char)*p) || iscntrl((unsigned char)*p)) return false;
	}
	return true;
}

static bool has_shared_lib_name(const char* path)
{
	const char* base = strrchr(path, '/');
	base = base ? base + 1 : path;
	size_t len = strlen(base);
	if (len >= 3 && strcmp(base + len - 3, ".so") == 0) return true;
	const char* p = base;
	while ((p = strstr(p, ".so.")) != NULL) {
		const char* after = p + 4;
		if (isdigit((unsigned char)*after)) return true;
		p += 3;
	}
	return false;
}

static bool is_compatible_elf_machine(uint16_t machine)
{
#if defined(__x86_64__)
	return machine == EM_X86_64 || machine == EM_386;
#elif defined(__i386__)
	return machine == EM_386;
#elif defined(__aarch64__)
	return machine == EM_AARCH64 || machine == EM_ARM;
#elif defined(__arm__)
	return machine == EM_ARM;
#elif defined(__riscv)
	return machine == EM_RISCV;
#elif defined(__powerpc64__)
	return machine == EM_PPC64 || machine == EM_PPC;
#elif defined(__s390x__)
	return machine == EM_S390;
#else
	(void)machine;
	return true;
#endif
}

/*
 * Validates an ELF file and distinguishes actual executables (ET_EXEC,
 * dynamic PIE with PT_INTERP, static PIE without DT_SONAME) from bare
 * shared libraries (.so), object files (.o), core dumps, and foreign-arch binaries.
 */
static int check_elf_executable(int fd, const char* path)
{
	if (has_shared_lib_name(path)) return 0;
	unsigned char ident[EI_NIDENT];
	if (pread(fd, ident, sizeof(ident), 0) != (ssize_t)sizeof(ident)) return 0;
	if (memcmp(ident, ELFMAG, SELFMAG) != 0) return 0;
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
	if (ident[EI_DATA] != ELFDATA2LSB) return 0;
#elif defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
	if (ident[EI_DATA] != ELFDATA2MSB) return 0;
#endif
	if (ident[EI_CLASS] == ELFCLASS64) {
		Elf64_Ehdr eh;
		if (pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh)) return 0;
		if (!is_compatible_elf_machine(eh.e_machine)) return 0;
		if (eh.e_type == ET_EXEC) return 1;
		if (eh.e_type != ET_DYN) return 0;
		/* ET_DYN: either a PIE executable or a shared library */
		if (eh.e_phnum == 0 || eh.e_phentsize < sizeof(Elf64_Phdr) || eh.e_phnum > 1024) return 0;
		bool has_interp = false;
		Elf64_Off dyn_off = 0;
		Elf64_Xword dyn_sz = 0;
		for (uint16_t i = 0; i < eh.e_phnum; i++) {
			Elf64_Phdr ph;
			off_t off = (off_t)(eh.e_phoff + (Elf64_Off)i * eh.e_phentsize);
			if (pread(fd, &ph, sizeof(ph), off) != (ssize_t)sizeof(ph)) return 0;
			if (ph.p_type == PT_INTERP) has_interp = true;
			else if (ph.p_type == PT_DYNAMIC) {
				dyn_off = ph.p_offset;
				dyn_sz = ph.p_filesz;
			}
		}
		if (has_interp) return 1;
		/* Check PT_DYNAMIC for DF_1_PIE or DT_SONAME (static-PIE vs .so) */
		if (dyn_off > 0 && dyn_sz >= sizeof(Elf64_Dyn) && dyn_sz <= 65536) {
			size_t count = dyn_sz / sizeof(Elf64_Dyn);
			bool is_pie = false;
			bool has_soname = false;
			for (size_t i = 0; i < count; i++) {
				Elf64_Dyn dyn;
				if (pread(fd, &dyn, sizeof(dyn),
					(off_t)(dyn_off + i * sizeof(Elf64_Dyn))) != (ssize_t)sizeof(dyn)) {
					break;
				}
				if (dyn.d_tag == DT_NULL) break;
				if (dyn.d_tag == DT_SONAME) has_soname = true;
				if (dyn.d_tag == DT_FLAGS_1 && (dyn.d_un.d_val & DF_1_PIE)) is_pie = true;
			}
			if (has_soname) return 0;
			if (is_pie) return 1;
		}
		return 0;
	}
	else if (ident[EI_CLASS] == ELFCLASS32) {
		Elf32_Ehdr eh;
		if (pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh)) return 0;
		if (!is_compatible_elf_machine(eh.e_machine)) return 0;
		if (eh.e_type == ET_EXEC) return 1;
		if (eh.e_type != ET_DYN) return 0;
		if (eh.e_phnum == 0 || eh.e_phentsize < sizeof(Elf32_Phdr) || eh.e_phnum > 1024) return 0;
		for (uint16_t i = 0; i < eh.e_phnum; i++) {
			Elf32_Phdr ph;
			off_t off = (off_t)(eh.e_phoff + (Elf32_Off)i * eh.e_phentsize);
			if (pread(fd, &ph, sizeof(ph), off) != (ssize_t)sizeof(ph)) return 0;
			if (ph.p_type == PT_INTERP) return 1;
		}
		return 0;
	}
	return 0;
}

static bool check_shebang_buf(const unsigned char* buf, ssize_t n)
{
	if (n < 4 || buf[0] != '#' || buf[1] != '!') return false;
	/* Reject binary data masquerading behind '#!' */
	ssize_t line_end = n;
	for (ssize_t i = 2; i < n; i++) {
		if (buf[i] == '\0') return false;
		if (buf[i] == '\n' || buf[i] == '\r') {
			line_end = i;
			break;
		}
	}
	ssize_t p = 2;
	while (p < line_end && (buf[p] == ' ' || buf[p] == '\t')) p++;
	/* Must start with '/' (e.g. /bin/sh or /usr/bin/env) */
	if (p >= line_end || buf[p] != '/') return false;
	/* Must have at least one character after '/' */
	return (p + 1 < line_end && !isspace(buf[p + 1]));
}

int classify_target(const char* path, const struct stat* st, target_kind_t* out_kind)
{
	if (S_ISDIR(st->st_mode)) {
		*out_kind = TARGET_DIR;
		return 0;
	}
	if (!S_ISREG(st->st_mode)) {
		fprintf(stderr, "bolt: unsupported file type: %s\n", path);
		return -1;
	}
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		perror(path);
		return -1;
	}
	unsigned char magic[64];
	ssize_t n = read(fd, magic, sizeof(magic));
	if (n < 0) {
		perror(path);
		close(fd);
		return -1;
	}
	if (n >= 4 && memcmp(magic, ELFMAG, SELFMAG) == 0) {
		int ok = check_elf_executable(fd, path);
		close(fd);
		if (!ok) {
			fprintf(
				stderr,
				"bolt: refusing to install incompatible, shared-library, or non-executable ELF: %s\n",
				path
			);
			return -1;
		}
		*out_kind = TARGET_ELF;
		return 0;
	}
	close(fd);
	if (n >= 2 && magic[0] == '#' && magic[1] == '!') {
		if (!check_shebang_buf(magic, n)) {
			fprintf(stderr, "bolt: invalid script interpreter header in %s\n", path);
			return -1;
		}
		*out_kind = TARGET_SCRIPT;
		return 0;
	}
	*out_kind = TARGET_ARCHIVE;
	return 0;
}

bool is_installable_executable(const char* path)
{
	if (has_shared_lib_name(path)) return false;
	struct stat st;
	if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) return false;
	int fd = open(path, O_RDONLY);
	if (fd < 0) return false;
	unsigned char magic[64];
	ssize_t n = read(fd, magic, sizeof(magic));
	bool ok = false;
	if (n >= 4 && memcmp(magic, ELFMAG, SELFMAG) == 0) {
		ok = check_elf_executable(fd, path) == 1;
	}
	else if (n >= 4 && magic[0] == '#' && magic[1] == '!') {
		ok = check_shebang_buf(magic, n);
	}
	close(fd);
	return ok;
}

static bool strip_suffix_list(char* stem, const char* const* list, size_t count)
{
	size_t len = strlen(stem);
	for (size_t i = 0; i < count; i++) {
		size_t slen = strlen(list[i]);
		if (len > slen && strcasecmp(stem + len - slen, list[i]) == 0) {
			stem[len - slen] = '\0';
			return true;
		}
	}
	return false;
}

static bool strip_known_suffix(char* stem)
{
	static const char* const archive_suffixes[] = {
		".tar.gz", ".tar.xz", ".tar.bz2", ".tar.zst", ".tar.lz4", ".tar.lz", ".tgz", ".txz",
		".tbz2", ".tbz", ".tzst", ".tar", ".zip", ".7z"};
	static const char* const raw_comp_suffixes[] = {
		".gz", ".xz", ".bz2", ".zst", ".lz4", ".lz"};
	static const char* const exe_suffixes[] = {
		".AppImage", ".appimage", ".sh", ".run", ".bin"};
	if (strip_suffix_list(stem, archive_suffixes, sizeof(archive_suffixes) / sizeof(archive_suffixes[0]))) {
		return true;
	}
	bool stripped_raw = strip_suffix_list(
		stem,
		raw_comp_suffixes,
		sizeof(raw_comp_suffixes) / sizeof(raw_comp_suffixes[0])
	);
	bool stripped_exe = strip_suffix_list(
		stem,
		exe_suffixes,
		sizeof(exe_suffixes) / sizeof(exe_suffixes[0])
	);
	return stripped_raw || stripped_exe;
}

static bool is_os_arch_token(const char* tok)
{
	static const char* const noise[] = {
		"linux", "linux64", "linux32", "x86_64", "x86", "64", "32", "x64", "amd64", "aarch64",
		"arm64", "armv7l", "armv7", "armv6l", "armhf", "arm", "riscv64", "ppc64le", "s390x", "i386",
		"i686", "gnu", "gnueabihf", "gnueabi", "musl", "musleabihf", "unknown", "pc", "static",
		"portable", "generic", "elf"};
	for (size_t i = 0; i < sizeof(noise) / sizeof(noise[0]); i++) {
		if (strcasecmp(tok, noise[i]) == 0) return true;
	}
	return false;
}

static bool is_prerelease_token(const char* tok)
{
	static const char* const pre[] = {"rc", "alpha", "beta", "pre", "dev", "nightly", "canary"};
	for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++) {
		size_t plen = strlen(pre[i]);
		if (strncasecmp(tok, pre[i], plen) == 0 &&
			(tok[plen] == '\0' || isdigit((unsigned char)tok[plen]) || tok[plen] == '.')) {
			return true;
		}
	}
	return false;
}

/*
 * Checks if token looks like a version (e.g. "0.11.0", "v0.11.0", "19.1",
 * "20260401", "v2"). Strips leading 'v'/'V' into out_ver.
 */
static bool parse_version_token(const char* tok, char* out_ver, size_t out_size)
{
	const char* p = tok;
	if ((*p == 'v' || *p == 'V') && isdigit((unsigned char)p[1])) p++;
	if (!isdigit((unsigned char)*p)) return false;
	/* Reject bare arch bits like "64" or "32" (handled earlier too) */
	if (strcmp(p, "64") == 0 || strcmp(p, "32") == 0 || strcmp(p, "86") == 0) return false;
	bool has_dot = false;
	size_t digits = 0;
	for (const char* c = p; *c; c++) {
		if (isdigit((unsigned char)*c)) {
			digits++;
		}
		else if (*c == '.') {
			has_dot = true;
		}
		else if (isalnum((unsigned char)*c) || *c == '+') {
			/* allow e.g. 1.2.0rc1 or 0.14.0+dev */
		}
		else {
			return false;
		}
	}
	/* Accept dotted versions (1.0, 0.11.0), v-prefixed (v2), or date stamps (20261211) */
	if (!has_dot && !(tok[0] == 'v' || tok[0] == 'V') && digits < 6) return false;
	if (snprintf(out_ver, out_size, "%s", p) >= (int)out_size) return false;
	return true;
}

static bool is_digits_in_range(const char* s, size_t exact_len, int min_val, int max_val)
{
	int val = 0;
	size_t n = 0;
	for (const char* p = s; *p; p++) {
		if (!isdigit((unsigned char)*p)) return false;
		val = val * 10 + (*p - '0');
		n++;
	}
	return n == exact_len && val >= min_val && val <= max_val;
}

static bool is_channel_token(const char* tok)
{
	return strcasecmp(tok, "dev") == 0 || strcasecmp(tok, "nightly") == 0 ||
		strcasecmp(tok, "canary") == 0;
}

static size_t try_consume_version(
	char* const* tokens,
	size_t ntok,
	size_t idx,
	bool allow_channel,
	char* ver_out,
	size_t ver_size
)
{
	const char* tok = tokens[idx];
	/* 1. YYYY-MM or YYYY-MM-DD split across '-' or '_' */
	if (is_digits_in_range(tok, 4, 1970, 2099) && idx + 1 < ntok &&
		is_digits_in_range(tokens[idx + 1], 2, 1, 12)) {
		if (idx + 2 < ntok && is_digits_in_range(tokens[idx + 2], 2, 1, 31)) {
			if (snprintf(ver_out, ver_size, "%s.%s.%s", tok, tokens[idx + 1],
				tokens[idx + 2]) >= (int)ver_size) {
				return 0;
			}
			return 3;
		}
		if (snprintf(ver_out, ver_size, "%s.%s", tok, tokens[idx + 1]) >= (int)ver_size) return 0;
		return 2;
	}
	/* 2. Leading channel tag like "dev-2026-12", "nightly-20261211", or bare "nightly" */
	if (allow_channel && is_channel_token(tok)) {
		if (idx + 1 < ntok) {
			char sub[128];
			size_t sub_n = try_consume_version(tokens, ntok, idx + 1, false, sub, sizeof(sub));
			if (sub_n > 0) {
				if (snprintf(ver_out, ver_size, "%s-%s", tok, sub) >= (int)ver_size) return 0;
				return 1 + sub_n;
			}
		}
		if (snprintf(ver_out, ver_size, "%s", tok) >= (int)ver_size) return 0;
		return 1;
	}
	/* 3. Standard semver / v-prefixed / 8-digit date token (+ optional -rc1 / -beta.2) */
	char parsed_v[128];
	if (parse_version_token(tok, parsed_v, sizeof(parsed_v))) {
		if (idx + 1 < ntok && is_prerelease_token(tokens[idx + 1])) {
			if (snprintf(ver_out, ver_size, "%s-%s", parsed_v,
				tokens[idx + 1]) >= (int)ver_size) {
				return 0;
			}
			return 2;
		}
		if (snprintf(ver_out, ver_size, "%s", parsed_v) >= (int)ver_size) return 0;
		return 1;
	}
	return 0;
}

int infer_name_version(
	const char* target_path,
	const struct stat* st,
	target_kind_t kind,
	char* name_buf,
	size_t name_size,
	char* ver_buf,
	size_t ver_size
)
{
	(void)kind;
	char clean[PATH_MAX];
	if (snprintf(clean, sizeof(clean), "%s", target_path) >= (int)sizeof(clean)) return -1;
	size_t clen = strlen(clean);
	while (clen > 1 && clean[clen - 1] == '/') clean[--clen] = '\0';
	/* If caller passed "." or "..", resolve realpath to get directory name */
	const char* base = strrchr(clean, '/');
	base = base ? base + 1 : clean;
	char resolved[PATH_MAX];
	if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
		if (realpath(target_path, resolved)) {
			base = strrchr(resolved, '/');
			base = base ? base + 1 : resolved;
		}
	}
	char stem[PATH_MAX];
	if (snprintf(stem, sizeof(stem), "%s", base) >= (int)sizeof(stem)) return -1;
	strip_known_suffix(stem);
	/* Tokenize on '-' and '_', recording original separators */
	char* raw_tokens[64];
	char raw_seps[64];
	size_t nraw = 0;
	char* p = stem;
	char prev_sep = '\0';
	while (*p && nraw < 64) {
		while (*p == '-' || *p == '_') {
			prev_sep = *p;
			*p++ = '\0';
		}
		if (!*p) break;
		raw_seps[nraw] = prev_sep;
		raw_tokens[nraw++] = p;
		while (*p && *p != '-' && *p != '_') p++;
	}
	/* Strip OS/arch tokens upfront (never dropping token 0) so e.g. nightly-linux64-2026-12 joins */
	char* tokens[64];
	char seps[64];
	size_t ntok = 0;
	for (size_t i = 0; i < nraw; i++) {
		if (i > 0 && is_os_arch_token(raw_tokens[i])) continue;
		tokens[ntok] = raw_tokens[i];
		seps[ntok] = raw_seps[i];
		ntok++;
	}
	char name_acc[256] = {0};
	char ver_acc[128] = {0};
	bool found_ver = false;
	for (size_t i = 0; i < ntok; i++) {
		if (!found_ver && name_acc[0] != '\0') {
			size_t consumed = try_consume_version(tokens, ntok, i, true, ver_acc, sizeof(ver_acc));
			if (consumed > 0) {
				found_ver = true;
				i += consumed - 1;
				continue;
			}
		}
		if (!found_ver) {
			size_t cur = strlen(name_acc);
			if (cur > 0 && cur + 1 < sizeof(name_acc)) {
				name_acc[cur++] = seps[i] ? seps[i] : '-';
			}
			snprintf(name_acc + cur, sizeof(name_acc) - cur, "%s", tokens[i]);
		}
	}
	if (name_acc[0] == '\0') {
		/* Fallback if all tokens were filtered */
		snprintf(name_acc, sizeof(name_acc), "%s", ntok > 0 ? tokens[0] : "pkg");
	}
	if (!found_ver) {
		if (st && st->st_mtime > 0) {
			struct tm tm_val;
			if (localtime_r(&st->st_mtime, &tm_val)) {
				strftime(ver_acc, sizeof(ver_acc), "%Y.%m.%d", &tm_val);
			}
			else {
				snprintf(ver_acc, sizeof(ver_acc), "latest");
			}
		}
		else {
			snprintf(ver_acc, sizeof(ver_acc), "latest");
		}
	}
	if (!is_valid_token(name_acc) || !is_valid_token(ver_acc)) {
		fprintf(stderr, "bolt: could not infer valid package/version from '%s'\n", target_path);
		return -1;
	}
	if (snprintf(name_buf, name_size, "%s", name_acc) >= (int)name_size ||
		snprintf(ver_buf, ver_size, "%s", ver_acc) >= (int)ver_size) {
		return -1;
	}
	return 0;
}

