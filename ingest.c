/* clang-format off */
#include "bolt.h"
/* clang-format on */

#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static bool is_safe_archive_relpath(const char* p, const char** cleaned_out)
{
	while (*p == '/' || (p[0] == '.' && p[1] == '/')) {
		if (*p == '/') p++;
		else p += 2;
	}
	if (*p == '\0') {
		*cleaned_out = "";
		return true;
	}
	const char* seg = p;
	while (*seg) {
		const char* slash = strchr(seg, '/');
		size_t len = slash ? (size_t)(slash - seg) : strlen(seg);
		if (len == 2 && seg[0] == '.' && seg[1] == '.') return false;
		if (!slash) break;
		seg = slash + 1;
	}
	*cleaned_out = p;
	return true;
}

static int extract_archive_to_dir(
	const char* archive_path,
	const char* dest_dir,
	const char* raw_pkg_name
)
{
	struct archive* a = archive_read_new();
	struct archive* ext = archive_write_disk_new();
	if (!a || !ext) {
		if (a) archive_read_free(a);
		if (ext) archive_write_free(ext);
		return -1;
	}
	archive_read_support_format_all(a);
	archive_read_support_format_raw(a);
	archive_read_support_filter_all(a);
	int flags = ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_SYMLINKS;
	archive_write_disk_set_options(ext, flags);
	archive_write_disk_set_standard_lookup(ext);
	if (archive_read_open_filename(a, archive_path, 65536) != ARCHIVE_OK) {
		fprintf(
			stderr,
			"bolt: cannot open archive '%s': %s\n",
			archive_path,
			archive_error_string(a)
		);
		archive_read_free(a);
		archive_write_free(ext);
		return -1;
	}
	int rc = 0;
	size_t entries = 0;
	bool was_raw = false;
	char raw_dest[PATH_MAX] = {0};
	struct archive_entry* entry;
	while (1) {
		if (bolt_interrupted()) {
			rc = -1;
			break;
		}
		int r = archive_read_next_header(a, &entry);
		if (r == ARCHIVE_EOF) break;
		if (r < ARCHIVE_WARN) {
			if (!bolt_interrupted()) {
				fprintf(stderr, "bolt: archive read error: %s\n", archive_error_string(a));
			}
			rc = -1;
			break;
		}
		bool is_raw = (archive_format(a) == ARCHIVE_FORMAT_RAW);
		char full_dest[PATH_MAX];
		if (is_raw) {
			if (archive_filter_count(a) <= 1 || archive_filter_code(a, 0) == ARCHIVE_FILTER_NONE) {
				fprintf(stderr, "bolt: unsupported archive or file format: %s\n", archive_path);
				rc = -1;
				break;
			}
			char bin_dir[PATH_MAX];
			if (path_join(bin_dir, sizeof(bin_dir), dest_dir, "bin") < 0 ||
				path_join(full_dest, sizeof(full_dest), bin_dir, raw_pkg_name) < 0) {
				rc = -1;
				break;
			}
			archive_entry_set_pathname(entry, full_dest);
			archive_entry_set_perm(entry, 0755);
			snprintf(raw_dest, sizeof(raw_dest), "%s", full_dest);
			was_raw = true;
		}
		else {
			const char* raw_path = archive_entry_pathname(entry);
			const char* rel = NULL;
			if (!raw_path || !is_safe_archive_relpath(raw_path, &rel)) {
				fprintf(stderr, "bolt: unsafe path in archive: %s\n", raw_path ? raw_path : "(null)");
				rc = -1;
				break;
			}
			if (*rel == '\0') continue;
			if (path_join(full_dest, sizeof(full_dest), dest_dir, rel) < 0) {
				rc = -1;
				break;
			}
			archive_entry_set_pathname(entry, full_dest);
		}
		const char* hl = archive_entry_hardlink(entry);
		if (hl) {
			const char* hl_rel = NULL;
			if (!is_safe_archive_relpath(hl, &hl_rel) || *hl_rel == '\0') {
				fprintf(stderr, "bolt: unsafe hardlink in archive: %s\n", hl);
				rc = -1;
				break;
			}
			char full_hl[PATH_MAX];
			if (path_join(full_hl, sizeof(full_hl), dest_dir, hl_rel) < 0) {
				rc = -1;
				break;
			}
			archive_entry_set_hardlink(entry, full_hl);
		}
		r = archive_write_header(ext, entry);
		if (r < ARCHIVE_WARN) {
			fprintf(stderr, "bolt: extract header failed: %s\n", archive_error_string(ext));
			rc = -1;
			break;
		}
		bool can_have_data = is_raw || archive_entry_filetype(entry) == AE_IFREG;
		bool has_payload = is_raw || !archive_entry_size_is_set(entry) || archive_entry_size(entry) > 0;
		if (!hl && can_have_data && has_payload) {
			const void* buff;
			size_t size;
			la_int64_t offset;
			while (1) {
				if (bolt_interrupted()) {
					rc = -1;
					break;
				}
				int dr = archive_read_data_block(a, &buff, &size, &offset);
				if (dr == ARCHIVE_EOF) break;
				if (dr < ARCHIVE_WARN) {
					if (!bolt_interrupted()) {
						fprintf(stderr, "bolt: archive data error: %s\n", archive_error_string(a));
					}
					rc = -1;
					break;
				}
				if (archive_write_data_block(ext, buff, size, offset) < ARCHIVE_WARN) {
					if (!bolt_interrupted()) {
						fprintf(stderr, "bolt: disk write error: %s\n", archive_error_string(ext));
					}
					rc = -1;
					break;
				}
			}
			if (rc < 0) break;
		}
		if (archive_write_finish_entry(ext) < ARCHIVE_WARN) {
			fprintf(stderr, "bolt: finish entry failed: %s\n", archive_error_string(ext));
			rc = -1;
			break;
		}
		entries++;
	}
	archive_read_close(a);
	archive_read_free(a);
	archive_write_close(ext);
	archive_write_free(ext);
	if (rc == 0 && entries == 0) {
		fprintf(stderr, "bolt: archive '%s' was empty\n", archive_path);
		return -1;
	}
	if (rc == 0 && was_raw && !is_installable_executable(raw_dest)) {
		fprintf(
			stderr,
			"bolt: compressed file '%s' is not an executable ELF or script\n",
			archive_path
		);
		return -1;
	}
	return rc;
}

static bool is_fhs_subdir(const char* name)
{
	static const char* const fhs[] = {
		"bin", "sbin", "lib", "lib64", "libexec", "share", "include", "etc", "man"};
	for (size_t i = 0; i < sizeof(fhs) / sizeof(fhs[0]); i++) {
		if (strcmp(name, fhs[i]) == 0) return true;
	}
	return false;
}

/*
 * If staging_dir contains only a single non-FHS wrapper directory (e.g.
 * "nvim-linux64/"), unwrap it in place via O(1) rename on the same filesystem.
 */
static int strip_single_root_dir(const char* packages_dir, const char* staging_dir)
{
	for (int depth = 0; depth < 4; depth++) {
		DIR* d = opendir(staging_dir);
		if (!d) return -1;
		char single_name[NAME_MAX + 1] = {0};
		size_t count = 0;
		struct dirent* de;
		while ((de = readdir(d)) != NULL) {
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
			count++;
			if (count == 1) snprintf(single_name, sizeof(single_name), "%s", de->d_name);
			else break;
		}
		closedir(d);
		if (count != 1 || is_fhs_subdir(single_name)) return 0;
		char child[PATH_MAX];
		if (path_join(child, sizeof(child), staging_dir, single_name) < 0) return -1;
		struct stat st;
		if (lstat(child, &st) < 0 || !S_ISDIR(st.st_mode)) return 0;
		if ((st.st_mode & S_IRWXU) != S_IRWXU) chmod(child, st.st_mode | S_IRWXU);
		char unwrap_tmp[PATH_MAX];
		int n = snprintf(
			unwrap_tmp,
			sizeof(unwrap_tmp),
			"%s/.staging-unwrap-%d",
			packages_dir,
			(int)getpid()
		);
		if (n < 0 || (size_t)n >= sizeof(unwrap_tmp)) return -1;
		rm_rf(unwrap_tmp);
		if (rename(child, unwrap_tmp) < 0) return -1;
		if (rmdir(staging_dir) < 0) {
			/* Restore on unexpected failure */
			rename(unwrap_tmp, child);
			return -1;
		}
		if (rename(unwrap_tmp, staging_dir) < 0) return -1;
	}
	return 0;
}

static void scan_man_root(const char* pkg_dir, const char* rel_prefix, strlist_t* manpages)
{
	char man_root[PATH_MAX];
	if (path_join(man_root, sizeof(man_root), pkg_dir, rel_prefix) < 0) return;
	DIR* d = opendir(man_root);
	if (!d) return;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "man", 3) != 0 || de->d_name[3] < '1' || de->d_name[3] > '9') {
			continue;
		}
		char sect_dir[PATH_MAX];
		if (path_join(sect_dir, sizeof(sect_dir), man_root, de->d_name) < 0) continue;
		struct stat st;
		if (stat(sect_dir, &st) < 0 || !S_ISDIR(st.st_mode)) continue;
		DIR* sd = opendir(sect_dir);
		if (!sd) continue;
		struct dirent* fe;
		while ((fe = readdir(sd)) != NULL) {
			if (fe->d_name[0] == '.') continue;
			char fpath[PATH_MAX];
			if (path_join(fpath, sizeof(fpath), sect_dir, fe->d_name) < 0) continue;
			struct stat fst;
			if (stat(fpath, &fst) < 0 || !S_ISREG(fst.st_mode)) continue;
			char rel[PATH_MAX];
			int n = snprintf(rel, sizeof(rel), "%s/%s/%s", rel_prefix, de->d_name, fe->d_name);
			if (n > 0 && (size_t)n < sizeof(rel)) strlist_push(manpages, rel);
		}
		closedir(sd);
	}
	closedir(d);
}

/*
 * Scans a package directory for executables and man pages.
 * Restricts executable discovery strictly to bin/ when bin/ exists,
 * falling back to top-level ELF/script files only when no bin/ exists.
 */
int discover_package_assets(
	const char* pkg_ver_dir,
	bool* has_bin_dir,
	strlist_t* exes,
	strlist_t* manpages
)
{
	char bin_dir[PATH_MAX];
	if (path_join(bin_dir, sizeof(bin_dir), pkg_ver_dir, "bin") < 0) return -1;
	struct stat st;
	const char* scan_dir = pkg_ver_dir;
	*has_bin_dir = false;
	if (stat(bin_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
		scan_dir = bin_dir;
		*has_bin_dir = true;
	}
	DIR* d = opendir(scan_dir);
	if (!d) return -1;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char fpath[PATH_MAX];
		if (path_join(fpath, sizeof(fpath), scan_dir, de->d_name) < 0) continue;
		if (is_installable_executable(fpath)) {
			if (strlist_push(exes, de->d_name) < 0) {
				closedir(d);
				return -1;
			}
		}
	}
	closedir(d);
	strlist_sort(exes);
	if (manpages) {
		scan_man_root(pkg_ver_dir, "share/man", manpages);
		if (manpages->count == 0) scan_man_root(pkg_ver_dir, "man", manpages);
		strlist_sort(manpages);
	}
	return 0;
}

static void ensure_staging_exec_perms(
	const char* staging_dir,
	bool has_bin_dir,
	const strlist_t* exes
)
{
	char base[PATH_MAX];
	if (has_bin_dir) {
		if (path_join(base, sizeof(base), staging_dir, "bin") < 0) return;
	}
	else {
		snprintf(base, sizeof(base), "%s", staging_dir);
	}
	char abs_staging[PATH_MAX] = {0};
	if (!realpath(staging_dir, abs_staging)) abs_staging[0] = '\0';
	size_t slen = strlen(abs_staging);
	for (size_t i = 0; i < exes->count; i++) {
		char fpath[PATH_MAX];
		if (path_join(fpath, sizeof(fpath), base, exes->items[i]) < 0) continue;
		struct stat lst;
		if (lstat(fpath, &lst) != 0) continue;
		if (S_ISREG(lst.st_mode)) {
			chmod(fpath, 0755);
		}
		else if (S_ISLNK(lst.st_mode) && slen > 0) {
			char abs_target[PATH_MAX];
			if (realpath(fpath, abs_target) && strncmp(abs_target, abs_staging, slen) == 0 &&
				abs_target[slen] == '/') {
				struct stat tst;
				if (stat(abs_target, &tst) == 0 && S_ISREG(tst.st_mode)) chmod(abs_target, 0755);
			}
		}
	}
}

static bool symlink_matches(const char* linkpath, const char* expected_target)
{
	char actual[PATH_MAX];
	ssize_t len = readlink(linkpath, actual, sizeof(actual) - 1);
	if (len < 0) return false;
	actual[len] = '\0';
	return strcmp(actual, expected_target) == 0;
}

/* Extracts "man1/nvim.1" from "share/man/man1/nvim.1" or "man/man1/nvim.1" */

static const char* man_rel_tail(const char* rel_man_path)
{
	if (strncmp(rel_man_path, "share/man/", 10) == 0) return rel_man_path + 10;
	if (strncmp(rel_man_path, "man/", 4) == 0) return rel_man_path + 4;
	return rel_man_path;
}

static void extract_man_stem(const char* rel_man_path, char* stem, size_t size)
{
	const char* base = strrchr(rel_man_path, '/');
	base = base ? base + 1 : rel_man_path;
	snprintf(stem, size, "%s", base);
	static const char* const comp_exts[] = {".gz", ".xz", ".bz2", ".zst", ".lz4", ".lz"};
	size_t len = strlen(stem);
	for (size_t i = 0; i < sizeof(comp_exts) / sizeof(comp_exts[0]); i++) {
		size_t elen = strlen(comp_exts[i]);
		if (len > elen && strcasecmp(stem + len - elen, comp_exts[i]) == 0) {
			stem[len - elen] = '\0';
			break;
		}
	}
	char* dot = strrchr(stem, '.');
	if (dot && dot > stem && isdigit((unsigned char)dot[1])) *dot = '\0';
}

void collect_pkg_bin_links(
	const bolt_paths_t* paths,
	const char* pkg,
	strlist_t* direct_out,
	strlist_t* alias_out
)
{
	DIR* d = opendir(paths->bin);
	if (!d) return;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char lpath[PATH_MAX];
		if (path_join(lpath, sizeof(lpath), paths->bin, de->d_name) < 0) continue;
		char owner[256];
		if (read_bin_owner(lpath, owner, sizeof(owner)) != 1 || strcmp(owner, pkg) != 0) continue;
		char target[PATH_MAX];
		ssize_t len = readlink(lpath, target, sizeof(target) - 1);
		if (len < 0) continue;
		target[len] = '\0';
		const char* tbase = strrchr(target, '/');
		tbase = tbase ? tbase + 1 : target;
		if (strcmp(de->d_name, tbase) == 0) {
			if (direct_out) strlist_push(direct_out, de->d_name);
		}
		else {
			if (alias_out) strlist_push(alias_out, de->d_name);
		}
	}
	closedir(d);
	if (direct_out) strlist_sort(direct_out);
	if (alias_out) strlist_sort(alias_out);
}

typedef struct
{
	char name[256];
	char ver[128];
	bool has_bin_dir;
	strlist_t exes;
	strlist_t hidden_exes;
	strlist_t manpages;
} active_pkg_t;

static void free_active_pkgs(active_pkg_t* pkgs, size_t count)
{
	if (!pkgs) return;
	for (size_t i = 0; i < count; i++) {
		strlist_free(&pkgs[i].exes);
		strlist_free(&pkgs[i].hidden_exes);
		strlist_free(&pkgs[i].manpages);
	}
	free(pkgs);
}

static int find_strlist_idx(const strlist_t* list, const char* s)
{
	for (size_t i = 0; i < list->count; i++) {
		if (strcmp(list->items[i], s) == 0) return (int)i;
	}
	return -1;
}

static int format_pkg_bin_target(
	const active_pkg_t* p,
	const char* exe,
	char* buf,
	size_t size
)
{
	int n = p->has_bin_dir
		? snprintf(buf, size, "../current/%s/bin/%s", p->name, exe)
		: snprintf(buf, size, "../current/%s/%s", p->name, exe);
	return (n > 0 && (size_t)n < size) ? 0 : -1;
}

/*
 * Reconciles all symlinks in <root>/bin and <root>/share/man across every
 * active package in <root>/current:
 * - Sole-provider executables get <root>/bin/<exe>.
 * - Multi-provider (colliding) executables keep their incumbent or preferred
 *   owner on <root>/bin/<exe> AND expose <root>/bin/<pkg>-<exe> for every
 *   provider so co-installed toolchains (e.g. llvm + swift) coexist cleanly.
 * - Removing or filtering a package automatically promotes surviving providers
 *   and prunes no-longer-needed <pkg>-<exe> disambiguation aliases.
 */
int reconcile_all_links(
	const bolt_paths_t* paths,
	const char* prefer_pkg,
	const strlist_t* prefer_bins,
	bool force
)
{
	strlist_t cur_names;
	strlist_init(&cur_names);
	DIR* cd = opendir(paths->current);
	if (cd) {
		struct dirent* de;
		while ((de = readdir(cd)) != NULL) {
			if (de->d_name[0] == '.') continue;
			if (strlist_push(&cur_names, de->d_name) < 0) {
				closedir(cd);
				strlist_free(&cur_names);
				return -1;
			}
		}
		closedir(cd);
	}
	else if (errno != ENOENT) {
		return -1;
	}
	strlist_sort(&cur_names);
	active_pkg_t* pkgs = NULL;
	size_t npkgs = 0;
	if (cur_names.count > 0) {
		pkgs = (active_pkg_t*)calloc(cur_names.count, sizeof(active_pkg_t));
		if (!pkgs) {
			strlist_free(&cur_names);
			return -1;
		}
	}
	for (size_t i = 0; i < cur_names.count; i++) {
		const char* pname = cur_names.items[i];
		char ver[128];
		char pkg_dir[PATH_MAX];
		char ver_dir[PATH_MAX];
		struct stat st;
		if (read_current_version(paths, pname, ver, sizeof(ver)) < 0             ||
			path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pname) < 0      ||
			path_join(ver_dir, sizeof(ver_dir), pkg_dir, ver) < 0                ||
			stat(ver_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
			continue;
		}
		active_pkg_t* p = &pkgs[npkgs];
		snprintf(p->name, sizeof(p->name), "%s", pname);
		snprintf(p->ver, sizeof(p->ver), "%s", ver);
		strlist_init(&p->exes);
		strlist_init(&p->hidden_exes);
		strlist_init(&p->manpages);
		strlist_t all_exes;
		strlist_t raw_mans;
		bin_filter_t flt;
		strlist_init(&all_exes);
		strlist_init(&raw_mans);
		filter_init(&flt);
		if (discover_package_assets(ver_dir, &p->has_bin_dir, &all_exes, &raw_mans) == 0 &&
			filter_load(paths, pname, &flt) == 0) {
			filter_apply(paths, pname, &flt, &all_exes, &p->exes, &p->hidden_exes);
			for (size_t m = 0; m < raw_mans.count; m++) {
				if (p->hidden_exes.count > 0) {
					char stem[256];
					extract_man_stem(raw_mans.items[m], stem, sizeof(stem));
					if (strlist_contains(&p->hidden_exes, stem) &&
						!strlist_contains(&p->exes, stem)) {
						continue;
					}
				}
				strlist_push(&p->manpages, raw_mans.items[m]);
			}
			npkgs++;
		}
		filter_free(&flt);
		strlist_free(&all_exes);
		strlist_free(&raw_mans);
	}
	strlist_free(&cur_names);
	/* Build sorted set of unique exposed executable names */
	strlist_t unique_exes;
	strlist_init(&unique_exes);
	for (size_t p = 0; p < npkgs; p++) {
		for (size_t e = 0; e < pkgs[p].exes.count; e++) {
			if (!strlist_contains(&unique_exes, pkgs[p].exes.items[e])) {
				strlist_push(&unique_exes, pkgs[p].exes.items[e]);
			}
		}
	}
	strlist_sort(&unique_exes);
	int* exe_winners = NULL;
	size_t* providers = NULL;
	if (unique_exes.count > 0) {
		exe_winners = (int*)malloc(unique_exes.count * sizeof(int));
	}
	if (npkgs > 0) {
		providers = (size_t*)malloc(npkgs * sizeof(size_t));
	}
	if ((unique_exes.count > 0 && !exe_winners) || (npkgs > 0 && !providers)) {
		free(exe_winners);
		free(providers);
		strlist_free(&unique_exes);
		free_active_pkgs(pkgs, npkgs);
		return -1;
	}
	strlist_t desired_bins;
	strlist_init(&desired_bins);
	/* 1. Wire general front-end links and <pkg>-<exe> collision aliases */
	for (size_t e = 0; e < unique_exes.count; e++) {
		const char* exe = unique_exes.items[e];
		size_t nprov = 0;
		for (size_t p = 0; p < npkgs; p++) {
			if (strlist_contains(&pkgs[p].exes, exe)) providers[nprov++] = p;
		}
		char bin_link[PATH_MAX];
		if (path_join(bin_link, sizeof(bin_link), paths->bin, exe) < 0) {
			exe_winners[e] = -1;
			continue;
		}
		char cur_owner[256] = {0};
		int orc = read_bin_owner(bin_link, cur_owner, sizeof(cur_owner));
		bool blocked_unmanaged = (orc == 0 && !force);
		int winner = -1;
		if (!blocked_unmanaged) {
			bool apply_prefer = (prefer_pkg != NULL) &&
				(!prefer_bins || prefer_bins->count == 0 || strlist_contains(prefer_bins, exe));
			if (apply_prefer) {
				for (size_t k = 0; k < nprov; k++) {
					if (strcmp(pkgs[providers[k]].name, prefer_pkg) == 0) {
						winner = (int)providers[k];
						break;
					}
				}
			}
			if (winner < 0 && orc == 1) {
				/* Keep incumbent owner only if link actually targeted /<exe> (not an alias) */
				char cur_target[PATH_MAX];
				ssize_t tlen = readlink(bin_link, cur_target, sizeof(cur_target) - 1);
				if (tlen > 0) {
					cur_target[tlen] = '\0';
					const char* tbase = strrchr(cur_target, '/');
					tbase = tbase ? tbase + 1 : cur_target;
					if (strcmp(tbase, exe) == 0) {
						for (size_t k = 0; k < nprov; k++) {
							if (strcmp(pkgs[providers[k]].name, cur_owner) == 0) {
								winner = (int)providers[k];
								break;
							}
						}
					}
				}
			}
			if (winner < 0) {
				/* Prefer a package whose name matches <exe>, else first active provider */
				for (size_t k = 0; k < nprov; k++) {
					if (strcmp(pkgs[providers[k]].name, exe) == 0) {
						winner = (int)providers[k];
						break;
					}
				}
				if (winner < 0 && nprov > 0) winner = (int)providers[0];
			}
		}
		exe_winners[e] = winner;
		if (winner >= 0) {
			char target[PATH_MAX];
			if (format_pkg_bin_target(&pkgs[winner], exe, target, sizeof(target)) == 0) {
				if (!symlink_matches(bin_link, target)) {
					if (symlink_atomic(target, bin_link) < 0) perror("bolt: symlink bin");
				}
				strlist_push(&desired_bins, exe);
			}
		}
		if (nprov > 1 || blocked_unmanaged) {
			for (size_t k = 0; k < nprov; k++) {
				const active_pkg_t* p = &pkgs[providers[k]];
				char alias[PATH_MAX];
				int an = snprintf(alias, sizeof(alias), "%s-%s", p->name, exe);
				if (an <= 0 || (size_t)an >= sizeof(alias)) continue;
				/* Never clobber a real unprefixed binary or already-claimed link */
				if (strlist_contains(&unique_exes, alias) ||
					strlist_contains(&desired_bins, alias)) {
					continue;
				}
				char alias_link[PATH_MAX];
				if (path_join(alias_link, sizeof(alias_link), paths->bin, alias) < 0) continue;
				char aowner[256];
				if (read_bin_owner(alias_link, aowner, sizeof(aowner)) == 0 && !force) continue;
				char target[PATH_MAX];
				if (format_pkg_bin_target(p, exe, target, sizeof(target)) == 0) {
					if (!symlink_matches(alias_link, target)) {
						if (symlink_atomic(target, alias_link) < 0) perror("bolt: symlink alias");
					}
					strlist_push(&desired_bins, alias);
				}
			}
		}
	}
	/* 2. Prune stale bolt-managed symlinks in <root>/bin */
	DIR* bd = opendir(paths->bin);
	if (bd) {
		struct dirent* de;
		while ((de = readdir(bd)) != NULL) {
			if (de->d_name[0] == '.') continue;
			char lpath[PATH_MAX];
			if (path_join(lpath, sizeof(lpath), paths->bin, de->d_name) < 0) continue;
			char owner[256];
			if (read_bin_owner(lpath, owner, sizeof(owner)) == 1 &&
				!strlist_contains(&desired_bins, de->d_name)) {
				unlink(lpath);
			}
		}
		closedir(bd);
	}
	/* 3. Reconcile manpages under <root>/share/man/manN */
	strlist_t unique_man_tails;
	strlist_t desired_man_tails;
	strlist_init(&unique_man_tails);
	strlist_init(&desired_man_tails);
	for (size_t p = 0; p < npkgs; p++) {
		for (size_t m = 0; m < pkgs[p].manpages.count; m++) {
			const char* tail = man_rel_tail(pkgs[p].manpages.items[m]);
			if (!strlist_contains(&unique_man_tails, tail)) {
				strlist_push(&unique_man_tails, tail);
			}
		}
	}
	strlist_sort(&unique_man_tails);
	for (size_t t = 0; t < unique_man_tails.count; t++) {
		const char* tail = unique_man_tails.items[t];
		char dst_link[PATH_MAX];
		if (path_join(dst_link, sizeof(dst_link), paths->man, tail) < 0) continue;
		char cur_owner[256] = {0};
		int orc = read_bin_owner(dst_link, cur_owner, sizeof(cur_owner));
		if (orc == 0 && !force) continue;
		size_t nprov = 0;
		for (size_t p = 0; p < npkgs; p++) {
			for (size_t m = 0; m < pkgs[p].manpages.count; m++) {
				if (strcmp(man_rel_tail(pkgs[p].manpages.items[m]), tail) == 0) {
					providers[nprov++] = p;
					break;
				}
			}
		}
		if (nprov == 0) continue;
		char stem[256];
		extract_man_stem(tail, stem, sizeof(stem));
		int mwinner = -1;
		/* Track whichever package owns the front-end binary for <stem> */
		int exe_idx = find_strlist_idx(&unique_exes, stem);
		if (exe_idx >= 0 && exe_winners[exe_idx] >= 0) {
			for (size_t k = 0; k < nprov; k++) {
				if ((int)providers[k] == exe_winners[exe_idx]) {
					mwinner = exe_winners[exe_idx];
					break;
				}
			}
		}
		if (mwinner < 0 && prefer_pkg != NULL &&
			(!prefer_bins || prefer_bins->count == 0 || strlist_contains(prefer_bins, stem))) {
			for (size_t k = 0; k < nprov; k++) {
				if (strcmp(pkgs[providers[k]].name, prefer_pkg) == 0) {
					mwinner = (int)providers[k];
					break;
				}
			}
		}
		if (mwinner < 0 && orc == 1) {
			for (size_t k = 0; k < nprov; k++) {
				if (strcmp(pkgs[providers[k]].name, cur_owner) == 0) {
					mwinner = (int)providers[k];
					break;
				}
			}
		}
		if (mwinner < 0) mwinner = (int)providers[0];
		const char* win_rel = NULL;
		for (size_t m = 0; m < pkgs[mwinner].manpages.count; m++) {
			if (strcmp(man_rel_tail(pkgs[mwinner].manpages.items[m]), tail) == 0) {
				win_rel = pkgs[mwinner].manpages.items[m];
				break;
			}
		}
		if (!win_rel) continue;
		char sect_dir[PATH_MAX];
		snprintf(sect_dir, sizeof(sect_dir), "%s", dst_link);
		char* slash = strrchr(sect_dir, '/');
		if (slash) {
			*slash = '\0';
			mkdir_p(sect_dir, 0755);
		}
		char man_target[PATH_MAX];
		int mn = snprintf(
			man_target,
			sizeof(man_target),
			"../../../current/%s/%s",
			pkgs[mwinner].name,
			win_rel
		);
		if (mn > 0 && (size_t)mn < sizeof(man_target)) {
			if (!symlink_matches(dst_link, man_target)) symlink_atomic(man_target, dst_link);
			strlist_push(&desired_man_tails, tail);
		}
	}
	/* 4. Prune stale bolt-managed symlinks in <root>/share/man/manN */
	DIR* md = opendir(paths->man);
	if (md) {
		struct dirent* de;
		while ((de = readdir(md)) != NULL) {
			if (strncmp(de->d_name, "man", 3) != 0) continue;
			char sect_dir[PATH_MAX];
			if (path_join(sect_dir, sizeof(sect_dir), paths->man, de->d_name) < 0) continue;
			DIR* sd = opendir(sect_dir);
			if (!sd) continue;
			struct dirent* fe;
			while ((fe = readdir(sd)) != NULL) {
				if (fe->d_name[0] == '.') continue;
				char lpath[PATH_MAX];
				if (path_join(lpath, sizeof(lpath), sect_dir, fe->d_name) < 0) continue;
				char owner[256];
				if (read_bin_owner(lpath, owner, sizeof(owner)) == 1) {
					char tail[PATH_MAX];
					snprintf(tail, sizeof(tail), "%s/%s", de->d_name, fe->d_name);
					if (!strlist_contains(&desired_man_tails, tail)) unlink(lpath);
				}
			}
			closedir(sd);
		}
		closedir(md);
	}
	strlist_free(&unique_man_tails);
	strlist_free(&desired_man_tails);
	strlist_free(&desired_bins);
	strlist_free(&unique_exes);
	free(exe_winners);
	free(providers);
	free_active_pkgs(pkgs, npkgs);
	return 0;
}

int unwire_package_links(const bolt_paths_t* paths, const char* pkg)
{
	char cur_link[PATH_MAX];
	if (path_join(cur_link, sizeof(cur_link), paths->current, pkg) == 0) unlink(cur_link);
	return reconcile_all_links(paths, NULL, NULL, false);
}

/*
 * Atomically points current/<pkg> -> ../packages/<pkg>/<ver> and reconciles
 * bin/ and share/man/ symlinks across all installed packages.
 */
int wire_package_links(const bolt_paths_t* paths, const char* pkg, const char* ver, bool force)
{
	char pkg_dir[PATH_MAX];
	char ver_dir[PATH_MAX];
	if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0 ||
		path_join(ver_dir, sizeof(ver_dir), pkg_dir, ver) < 0) {
		return -1;
	}
	bool has_bin_dir = false;
	strlist_t all_exes;
	strlist_t exes;
	bin_filter_t flt;
	strlist_init(&all_exes);
	strlist_init(&exes);
	filter_init(&flt);
	int rc = -1;
	if (discover_package_assets(ver_dir, &has_bin_dir, &all_exes, NULL) < 0) goto cleanup;
	if (all_exes.count == 0) {
		fprintf(stderr, "bolt: no executables found in %s@%s\n", pkg, ver);
		goto cleanup;
	}
	if (filter_load(paths, pkg, &flt) < 0 ||
		filter_apply(paths, pkg, &flt, &all_exes, &exes, NULL) < 0) {
		goto cleanup;
	}
	if (exes.count == 0 && !force) {
		fprintf(
			stderr,
			"bolt: filter leaves 0 exposed executables for %s@%s (out of %zu available)\n",
			pkg,
			ver,
			all_exes.count
		);
		goto cleanup;
	}
	char cur_link[PATH_MAX];
	char cur_target[PATH_MAX];
	if (path_join(cur_link, sizeof(cur_link), paths->current, pkg) < 0 ||
		snprintf(cur_target, sizeof(cur_target), "../packages/%s/%s", pkg,
			ver) >= (int)sizeof(cur_target)) {
		goto cleanup;
	}
	if (symlink_atomic(cur_target, cur_link) < 0) {
		perror("bolt: symlink current");
		goto cleanup;
	}
	if (reconcile_all_links(paths, force ? pkg : NULL, NULL, force) < 0) goto cleanup;
	rc = 0;
cleanup:
	filter_free(&flt);
	strlist_free(&all_exes);
	strlist_free(&exes);
	return rc;
}

static int resolve_install_filter(
	const bolt_paths_t* paths,
	const char* pkg,
	const install_opts_t* opts,
	bin_filter_t* out
)
{
	filter_init(out);
	if (opts->reset_filter) return 0;
	if (opts->has_filter_opts) {
		for (size_t i = 0; i < opts->filter.only.count; i++) {
			if (strlist_push(&out->only, opts->filter.only.items[i]) < 0) return -1;
		}
		for (size_t i = 0; i < opts->filter.exclude.count; i++) {
			if (strlist_push(&out->exclude, opts->filter.exclude.items[i]) < 0) return -1;
		}
		out->no_shadow = opts->filter.no_shadow;
		return 0;
	}
	return filter_load(paths, pkg, out);
}

static int persist_install_filter(
	const bolt_paths_t* paths,
	const char* pkg,
	const install_opts_t* opts
)
{
	if (opts->reset_filter) return filter_clear(paths, pkg);
	if (opts->has_filter_opts) return filter_save(paths, pkg, &opts->filter);
	return 0;
}

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE (1U << 1)
#endif

static int commit_slot_entry(const char* staged_entry, const char* final_ver_dir, bool slot_exists)
{
	if (!slot_exists) return rename(staged_entry, final_ver_dir);
	if (bolt_renameat2(AT_FDCWD, staged_entry, AT_FDCWD, final_ver_dir, RENAME_EXCHANGE) == 0) {
		rm_rf(staged_entry);
		return 0;
	}
	/* Fallback if filesystem does not support RENAME_EXCHANGE (EINVAL/ENOSYS) */
	if (rm_rf(final_ver_dir) < 0) return -1;
	return rename(staged_entry, final_ver_dir);
}

int bolt_install(const bolt_paths_t* paths, const char* target, const install_opts_t* opts)
{
	struct stat st;
	if (stat(target, &st) < 0) {
		perror(target);
		return -1;
	}
	target_kind_t kind = TARGET_UNKNOWN;
	if (classify_target(target, &st, &kind) < 0) return -1;
	char pkg[256];
	char ver[128];
	if (infer_name_version(target, &st, kind, pkg, sizeof(pkg), ver, sizeof(ver)) < 0) return -1;
	if (opts->name_override) {
		if (!is_valid_token(opts->name_override)) {
			fprintf(stderr, "bolt: invalid package name '%s'\n", opts->name_override);
			return -1;
		}
		snprintf(pkg, sizeof(pkg), "%s", opts->name_override);
	}
	if (opts->ver_override) {
		if (!is_valid_token(opts->ver_override)) {
			fprintf(stderr, "bolt: invalid version '%s'\n", opts->ver_override);
			return -1;
		}
		snprintf(ver, sizeof(ver), "%s", opts->ver_override);
	}
	if (opts->link_mode && kind == TARGET_ARCHIVE) {
		fprintf(stderr, "bolt: --link is only supported for directories, binaries, or scripts\n");
		return -1;
	}
	if (bolt_ensure_dirs(paths) < 0) return -1;
	char pkg_dir[PATH_MAX];
	char final_ver_dir[PATH_MAX];
	if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0 ||
		path_join(final_ver_dir, sizeof(final_ver_dir), pkg_dir, ver) < 0) {
		return -1;
	}
	struct stat existing_st;
	bool slot_exists = (lstat(final_ver_dir, &existing_st) == 0);
	if (slot_exists && !opts->force) {
		fprintf(stderr, "bolt: %s@%s is already installed (use --force to overwrite)\n", pkg, ver);
		return -1;
	}
	/* Direct directory --link mode: slot points straight at realpath(target) */
	if (opts->link_mode && kind == TARGET_DIR) {
		char abs_target[PATH_MAX];
		if (!realpath(target, abs_target)) {
			perror(target);
			return -1;
		}
		bool has_bin = false;
		strlist_t all_exes;
		strlist_t exes;
		strlist_t hidden_exes;
		bin_filter_t eff_flt;
		strlist_init(&all_exes);
		strlist_init(&exes);
		strlist_init(&hidden_exes);
		if (resolve_install_filter(paths, pkg, opts, &eff_flt) < 0) {
			filter_free(&eff_flt);
			return -1;
		}
		int lrc = -1;
		if (discover_package_assets(abs_target, &has_bin, &all_exes, NULL) < 0 ||
			all_exes.count == 0) {
			fprintf(stderr, "bolt: no executables found in directory '%s'\n", target);
			goto link_cleanup;
		}
		if (filter_apply(paths, pkg, &eff_flt, &all_exes, &exes, &hidden_exes) < 0) {
			goto link_cleanup;
		}
		if (exes.count == 0 && !opts->force) {
			fprintf(
				stderr,
				"bolt: filter leaves 0 exposed executables for %s@%s (out of %zu available)\n",
				pkg,
				ver,
				all_exes.count
			);
			goto link_cleanup;
		}
		if (mkdir_p(pkg_dir, 0755) < 0) {
			perror("bolt: mkdir");
			goto link_cleanup;
		}
		char tmp_link[PATH_MAX];
		int ln = snprintf(tmp_link, sizeof(tmp_link), "%s/.link-tmp-%d", pkg_dir, (int)getpid());
		if (ln < 0 || (size_t)ln >= sizeof(tmp_link)) goto link_cleanup;
		rm_rf(tmp_link);
		if (symlink(abs_target, tmp_link) < 0 ||
			commit_slot_entry(tmp_link, final_ver_dir, slot_exists) < 0) {
			perror("bolt: symlink package slot");
			rm_rf(tmp_link);
			goto link_cleanup;
		}
		if (persist_install_filter(paths, pkg, opts) < 0 ||
			wire_package_links(paths, pkg, ver, opts->force) < 0) {
			goto link_cleanup;
		}
		strlist_t direct_bins;
		strlist_init(&direct_bins);
		collect_pkg_bin_links(paths, pkg, &direct_bins, NULL);
		size_t aliased_count = exes.count > direct_bins.count ? exes.count - direct_bins.count : 0;
		strlist_free(&direct_bins);
		printf(
			"bolt: linked %s@%s (%zu executable%s",
			pkg,
			ver,
			exes.count,
			exes.count == 1 ? "" : "s"
		);
		if (aliased_count > 0) printf("; %zu aliased as %s-*", aliased_count, pkg);
		if (hidden_exes.count > 0) printf("; %zu filtered", hidden_exes.count);
		printf(") -> %s\n", abs_target);
		if (aliased_count > 0) {
			printf(
				"bolt: note: %zu colliding binar%s kept existing default (run 'bolt prefer %s' to switch)\n",
				aliased_count,
				aliased_count == 1 ? "y" : "ies",
				pkg
			);
		}
		lrc = 0;
link_cleanup:
		filter_free(&eff_flt);
		strlist_free(&all_exes);
		strlist_free(&exes);
		strlist_free(&hidden_exes);
		return lrc;
	}
	/* Stage inside packages/.staging-<pid> on the same filesystem */
	char staging[PATH_MAX];
	int sn = snprintf(staging, sizeof(staging), "%s/.staging-%d", paths->packages, (int)getpid());
	if (sn < 0 || (size_t)sn >= sizeof(staging)) return -1;
	rm_rf(staging);
	if (mkdir_p(staging, 0755) < 0) {
		perror("bolt: mkdir staging");
		return -1;
	}
	bolt_sigguard_begin();
	int rc = 0;
	if (kind == TARGET_ELF || kind == TARGET_SCRIPT) {
		char stage_bin[PATH_MAX];
		char dst_exe[PATH_MAX];
		if (path_join(stage_bin, sizeof(stage_bin), staging, "bin") < 0 ||
			mkdir_p(stage_bin, 0755) < 0                                ||
			path_join(dst_exe, sizeof(dst_exe), stage_bin, pkg) < 0) {
			rc = -1;
		}
		else if (opts->link_mode) {
			char abs_target[PATH_MAX];
			if (!realpath(target, abs_target) || symlink(abs_target, dst_exe) < 0) {
				perror("bolt: symlink executable");
				rc = -1;
			}
		}
		else {
			if (copy_file(target, dst_exe, 0755) < 0) {
				perror("bolt: copy executable");
				rc = -1;
			}
		}
	}
	else if (kind == TARGET_DIR) {
		char abs_target[PATH_MAX];
		if (!realpath(target, abs_target) || copy_tree(abs_target, staging) < 0) {
			perror("bolt: copy directory");
			rc = -1;
		}
	}
	else if (kind == TARGET_ARCHIVE) {
		if (extract_archive_to_dir(target, staging, pkg) < 0 ||
			strip_single_root_dir(paths->packages, staging) < 0) {
			rc = -1;
		}
	}
	if (rc < 0 || bolt_interrupted()) {
		rm_rf(staging);
		int sig = bolt_sigguard_end();
		if (sig != 0) {
			fprintf(stderr, "\nbolt: interrupted; cleaned up staging directory\n");
			raise(sig);
		}
		return -1;
	}
	int early_sig = bolt_sigguard_end();
	if (early_sig != 0) {
		rm_rf(staging);
		raise(early_sig);
		return -1;
	}
	bool has_bin = false;
	strlist_t all_exes;
	strlist_t exes;
	strlist_t hidden_exes;
	bin_filter_t eff_flt;
	strlist_init(&all_exes);
	strlist_init(&exes);
	strlist_init(&hidden_exes);
	if (resolve_install_filter(paths, pkg, opts, &eff_flt) < 0) {
		rm_rf(staging);
		filter_free(&eff_flt);
		return -1;
	}
	int irc = -1;
	if (discover_package_assets(staging, &has_bin, &all_exes, NULL) < 0) {
		rm_rf(staging);
		goto install_cleanup;
	}
	if (all_exes.count == 0) {
		fprintf(stderr, "bolt: no executables found in '%s'\n", target);
		rm_rf(staging);
		goto install_cleanup;
	}
	ensure_staging_exec_perms(staging, has_bin, &all_exes);
	if (filter_apply(paths, pkg, &eff_flt, &all_exes, &exes, &hidden_exes) < 0) {
		rm_rf(staging);
		goto install_cleanup;
	}
	if (exes.count == 0 && !opts->force) {
		fprintf(
			stderr,
			"bolt: filter leaves 0 exposed executables for %s@%s (out of %zu available)\n",
			pkg,
			ver,
			all_exes.count
		);
		rm_rf(staging);
		goto install_cleanup;
	}
	if (mkdir_p(pkg_dir, 0755) < 0) {
		perror("bolt: mkdir package");
		rm_rf(staging);
		goto install_cleanup;
	}
	if (commit_slot_entry(staging, final_ver_dir, slot_exists) < 0) {
		perror("bolt: commit package");
		rm_rf(staging);
		goto install_cleanup;
	}
	if (persist_install_filter(paths, pkg, opts) < 0 ||
		wire_package_links(paths, pkg, ver, opts->force) < 0) {
		goto install_cleanup;
	}
	strlist_t direct_bins;
	strlist_init(&direct_bins);
	collect_pkg_bin_links(paths, pkg, &direct_bins, NULL);
	size_t aliased_count = exes.count > direct_bins.count ? exes.count - direct_bins.count : 0;
	printf(
		"bolt: installed %s@%s [%s] (%zu executable%s",
		pkg,
		ver,
		target_kind_str(kind),
		exes.count,
		exes.count == 1 ? "" : "s"
	);
	if (exes.count > 0 && exes.count <= 12) {
		printf(":");
		for (size_t i = 0; i < exes.count; i++) {
			const char* exe = exes.items[i];
			if (strlist_contains(&direct_bins, exe)) printf(" %s", exe);
			else printf(" %s-%s", pkg, exe);
		}
	}
	if (aliased_count > 0) printf("; %zu aliased", aliased_count);
	if (hidden_exes.count > 0) printf("; %zu filtered", hidden_exes.count);
	printf(")\n");
	if (aliased_count > 0) {
		printf(
			"bolt: note: %zu colliding binar%s kept existing default (run 'bolt prefer %s' to switch)\n",
			aliased_count,
			aliased_count == 1 ? "y" : "ies",
			pkg
		);
	}
	strlist_free(&direct_bins);
	irc = 0;
install_cleanup:
	filter_free(&eff_flt);
	strlist_free(&all_exes);
	strlist_free(&exes);
	strlist_free(&hidden_exes);
	return irc;
}

