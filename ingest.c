/* clang-format off */
#include "bolt.h"
/* clang-format on */

#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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
		int r = archive_read_next_header(a, &entry);
		if (r == ARCHIVE_EOF) break;
		if (r < ARCHIVE_WARN) {
			fprintf(stderr, "bolt: archive read error: %s\n", archive_error_string(a));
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
				int dr = archive_read_data_block(a, &buff, &size, &offset);
				if (dr == ARCHIVE_EOF) break;
				if (dr < ARCHIVE_WARN) {
					fprintf(stderr, "bolt: archive data error: %s\n", archive_error_string(a));
					rc = -1;
					break;
				}
				if (archive_write_data_block(ext, buff, size, offset) < ARCHIVE_WARN) {
					fprintf(stderr, "bolt: disk write error: %s\n", archive_error_string(ext));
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

static int check_bin_collisions(
	const bolt_paths_t* paths,
	const char* pkg,
	const strlist_t* exes,
	bool force
)
{
	if (force) return 0;
	for (size_t i = 0; i < exes->count; i++) {
		char linkpath[PATH_MAX];
		if (path_join(linkpath, sizeof(linkpath), paths->bin, exes->items[i]) < 0) return -1;
		char owner[256];
		int rc = read_bin_owner(linkpath, owner, sizeof(owner));
		if (rc == 1 && strcmp(owner, pkg) != 0) {
			fprintf(
				stderr,
				"bolt: binary collision on '%s' (already owned by package '%s'; use --force to override)\n",
				exes->items[i],
				owner
			);
			return -1;
		}
		else if (rc == 0) {
			fprintf(
				stderr,
				"bolt: '%s' already exists in %s and is not managed by '%s' (use --force to override)\n",
				exes->items[i],
				paths->bin,
				pkg
			);
			return -1;
		}
	}
	return 0;
}

static bool symlink_matches(const char* linkpath, const char* expected_target)
{
	char actual[PATH_MAX];
	ssize_t len = readlink(linkpath, actual, sizeof(actual) - 1);
	if (len < 0) return false;
	actual[len] = '\0';
	return strcmp(actual, expected_target) == 0;
}

static void prune_stale_bin_links(
	const bolt_paths_t* paths,
	const char* pkg,
	const strlist_t* keep_exes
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
		if (read_bin_owner(lpath, owner, sizeof(owner)) == 1 && strcmp(owner, pkg) == 0) {
			if (!keep_exes || !strlist_contains(keep_exes, de->d_name)) unlink(lpath);
		}
	}
	closedir(d);
}

/* Extracts "man1/nvim.1" from "share/man/man1/nvim.1" or "man/man1/nvim.1" */

static const char* man_rel_tail(const char* rel_man_path)
{
	if (strncmp(rel_man_path, "share/man/", 10) == 0) return rel_man_path + 10;
	if (strncmp(rel_man_path, "man/", 4) == 0) return rel_man_path + 4;
	return rel_man_path;
}

static void prune_stale_man_links(
	const bolt_paths_t* paths,
	const char* pkg,
	const strlist_t* keep_tails
)
{
	DIR* d = opendir(paths->man);
	if (!d) return;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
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
			if (read_bin_owner(lpath, owner, sizeof(owner)) == 1 && strcmp(owner, pkg) == 0) {
				char tail[PATH_MAX];
				snprintf(tail, sizeof(tail), "%s/%s", de->d_name, fe->d_name);
				if (!keep_tails || !strlist_contains(keep_tails, tail)) unlink(lpath);
			}
		}
		closedir(sd);
	}
	closedir(d);
}

int unwire_package_links(const bolt_paths_t* paths, const char* pkg)
{
	prune_stale_bin_links(paths, pkg, NULL);
	prune_stale_man_links(paths, pkg, NULL);
	char cur_link[PATH_MAX];
	if (path_join(cur_link, sizeof(cur_link), paths->current, pkg) == 0) unlink(cur_link);
	return 0;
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

/*
 * Atomically points current/<pkg> -> ../packages/<pkg>/<ver> and reconciles
 * bin/ and share/man/ symlinks. Existing bin/ symlinks that already point
 * through ../current/<pkg>/... are left untouched for O(1) version switches.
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
	strlist_t hidden_exes;
	strlist_t manpages;
	strlist_t man_tails;
	bin_filter_t flt;
	strlist_init(&all_exes);
	strlist_init(&exes);
	strlist_init(&hidden_exes);
	strlist_init(&manpages);
	strlist_init(&man_tails);
	filter_init(&flt);
	int rc = -1;
	if (discover_package_assets(ver_dir, &has_bin_dir, &all_exes, &manpages) < 0) goto cleanup;
	if (all_exes.count == 0) {
		fprintf(stderr, "bolt: no executables found in %s@%s\n", pkg, ver);
		goto cleanup;
	}
	if (filter_load(paths, pkg, &flt) < 0 ||
		filter_apply(paths, pkg, &flt, &all_exes, &exes, &hidden_exes) < 0) {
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
	if (check_bin_collisions(paths, pkg, &exes, force) < 0) goto cleanup;
	/* 1. Flip current/<pkg> -> ../packages/<pkg>/<ver> atomically */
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
	/* 2. Ensure bin/<exe> -> ../current/<pkg>/[bin/]<exe> */
	for (size_t i = 0; i < exes.count; i++) {
		char bin_link[PATH_MAX];
		char bin_target[PATH_MAX];
		if (path_join(bin_link, sizeof(bin_link), paths->bin, exes.items[i]) < 0) continue;
		int n = has_bin_dir ? snprintf(bin_target, sizeof(bin_target), "../current/%s/bin/%s", pkg, exes.items[i]) : snprintf(
			bin_target,
			sizeof(bin_target),
			"../current/%s/%s",
			pkg,
			exes.items[i]
		);
		if (n < 0 || (size_t)n >= sizeof(bin_target)) continue;
		if (!symlink_matches(bin_link, bin_target)) {
			if (symlink_atomic(bin_target, bin_link) < 0) perror("bolt: symlink bin");
		}
	}
	/* 3. Remove any bin/ links owned by <pkg> that disappeared or were filtered out */
	prune_stale_bin_links(paths, pkg, &exes);
	/* 4. Wire man pages under share/man/manN/<page> (skipping filtered-out binary stems) */
	for (size_t i = 0; i < manpages.count; i++) {
		const char* rel = manpages.items[i];
		if (hidden_exes.count > 0) {
			char stem[256];
			extract_man_stem(rel, stem, sizeof(stem));
			if (strlist_contains(&hidden_exes, stem) && !strlist_contains(&exes, stem)) continue;
		}
		const char* tail = man_rel_tail(rel);
		strlist_push(&man_tails, tail);
		char dst_link[PATH_MAX];
		if (path_join(dst_link, sizeof(dst_link), paths->man, tail) < 0) continue;
		/* Ensure share/man/manN directory exists */
		char sect_dir[PATH_MAX];
		snprintf(sect_dir, sizeof(sect_dir), "%s", dst_link);
		char* slash = strrchr(sect_dir, '/');
		if (slash) {
			*slash = '\0';
			mkdir_p(sect_dir, 0755);
		}
		char owner[256];
		int orc = read_bin_owner(dst_link, owner, sizeof(owner));
		if (!force && ((orc == 1 && strcmp(owner, pkg) != 0) || orc == 0)) continue;
		char man_target[PATH_MAX];
		int n = snprintf(man_target, sizeof(man_target), "../../../current/%s/%s", pkg, rel);
		if (n < 0 || (size_t)n >= sizeof(man_target)) continue;
		if (!symlink_matches(dst_link, man_target)) symlink_atomic(man_target, dst_link);
	}
	prune_stale_man_links(paths, pkg, &man_tails);
	rc = 0;
cleanup:
	filter_free(&flt);
	strlist_free(&all_exes);
	strlist_free(&exes);
	strlist_free(&hidden_exes);
	strlist_free(&manpages);
	strlist_free(&man_tails);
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

static int commit_slot_entry(const char* staged_entry, const char* final_ver_dir, bool slot_exists)
{
	if (!slot_exists) return rename(staged_entry, final_ver_dir);
	if (renameat2(AT_FDCWD, staged_entry, AT_FDCWD, final_ver_dir, RENAME_EXCHANGE) == 0) {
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
		if (check_bin_collisions(paths, pkg, &exes, opts->force) < 0) goto link_cleanup;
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
		printf(
			"bolt: linked %s@%s (%zu executable%s",
			pkg,
			ver,
			exes.count,
			exes.count == 1 ? "" : "s"
		);
		if (hidden_exes.count > 0) printf("; %zu filtered", hidden_exes.count);
		printf(") -> %s\n", abs_target);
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
	if (rc < 0) {
		rm_rf(staging);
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
	if (check_bin_collisions(paths, pkg, &exes, opts->force) < 0) {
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
	printf(
		"bolt: installed %s@%s [%s] (%zu executable%s",
		pkg,
		ver,
		target_kind_str(kind),
		exes.count,
		exes.count == 1 ? "" : "s"
	);
	if (exes.count > 0) {
		printf(":");
		for (size_t i = 0; i < exes.count; i++) printf(" %s", exes.items[i]);
	}
	if (hidden_exes.count > 0) printf("; %zu filtered", hidden_exes.count);
	printf(")\n");
	irc = 0;
install_cleanup:
	filter_free(&eff_flt);
	strlist_free(&all_exes);
	strlist_free(&exes);
	strlist_free(&hidden_exes);
	return irc;
}

