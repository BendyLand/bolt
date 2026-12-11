/* clang-format off */
#include "bolt.h"
/* clang-format on */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int list_dir_tokens(const char* dir_path, strlist_t* out)
{
	DIR* d = opendir(dir_path);
	if (!d) {
		if (errno == ENOENT) return 0;
		return -1;
	}
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		if (strlist_push(out, de->d_name) < 0) {
			closedir(d);
			return -1;
		}
	}
	closedir(d);
	strlist_sort(out);
	return 0;
}

static void collect_owned_bins(const bolt_paths_t* paths, const char* pkg, strlist_t* bins)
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
			strlist_push(bins, de->d_name);
		}
	}
	closedir(d);
	strlist_sort(bins);
}

static void collect_owned_mans(const bolt_paths_t* paths, const char* pkg, strlist_t* mans)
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
				char rel[PATH_MAX];
				snprintf(rel, sizeof(rel), "%s/%s", de->d_name, fe->d_name);
				strlist_push(mans, rel);
			}
		}
		closedir(sd);
	}
	closedir(d);
	strlist_sort(mans);
}

int cmd_list(const bolt_paths_t* paths, const char* filter_pkg)
{
	if (filter_pkg && !is_valid_token(filter_pkg)) {
		fprintf(stderr, "bolt: invalid package name '%s'\n", filter_pkg);
		return -1;
	}
	strlist_t pkgs;
	strlist_init(&pkgs);
	if (filter_pkg) {
		char pkg_dir[PATH_MAX];
		struct stat st;
		if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, filter_pkg) < 0 ||
			stat(pkg_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
			fprintf(stderr, "bolt: package '%s' is not installed\n", filter_pkg);
			strlist_free(&pkgs);
			return -1;
		}
		strlist_push(&pkgs, filter_pkg);
	}
	else {
		if (list_dir_tokens(paths->packages, &pkgs) < 0) {
			perror("bolt: list packages");
			strlist_free(&pkgs);
			return -1;
		}
	}
	if (pkgs.count == 0) {
		printf("(no packages installed in %s)\n", paths->root);
		strlist_free(&pkgs);
		return 0;
	}
	for (size_t i = 0; i < pkgs.count; i++) {
		const char* pkg = pkgs.items[i];
		char pkg_dir[PATH_MAX];
		if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0) continue;
		char active_ver[128] = {0};
		bool has_active = (read_current_version(paths, pkg, active_ver, sizeof(active_ver)) == 0);
		strlist_t vers;
		strlist_t bins;
		strlist_init(&vers);
		strlist_init(&bins);
		list_dir_tokens(pkg_dir, &vers);
		collect_owned_bins(paths, pkg, &bins);
		printf("%-18s ", pkg);
		for (size_t v = 0; v < vers.count; v++) {
			bool is_cur = has_active && strcmp(vers.items[v], active_ver) == 0;
			printf("%s%s%s", v > 0 ? ", " : "", vers.items[v], is_cur ? "*" : "");
		}
		if (bins.count > 0) {
			printf("  [bin:");
			for (size_t b = 0; b < bins.count; b++) printf(" %s", bins.items[b]);
			printf("]");
		}
		printf("\n");
		strlist_free(&vers);
		strlist_free(&bins);
	}
	strlist_free(&pkgs);
	return 0;
}

int cmd_info(const bolt_paths_t* paths, const char* pkg)
{
	if (!is_valid_token(pkg)) {
		fprintf(stderr, "bolt: invalid package name '%s'\n", pkg);
		return -1;
	}
	char pkg_dir[PATH_MAX];
	struct stat st;
	if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0 || stat(pkg_dir, &st) < 0 ||
		!S_ISDIR(st.st_mode)) {
		fprintf(stderr, "bolt: package '%s' is not installed\n", pkg);
		return -1;
	}
	char active_ver[128] = "(none)";
	bool has_active = (read_current_version(paths, pkg, active_ver, sizeof(active_ver)) == 0);
	strlist_t vers;
	strlist_t bins;
	strlist_t mans;
	strlist_init(&vers);
	strlist_init(&bins);
	strlist_init(&mans);
	list_dir_tokens(pkg_dir, &vers);
	collect_owned_bins(paths, pkg, &bins);
	collect_owned_mans(paths, pkg, &mans);
	printf("package:  %s\n", pkg);
	printf("active:   %s\n", has_active ? active_ver : "(none)");
	if (has_active) {
		char cur_link[PATH_MAX];
		char resolved[PATH_MAX];
		if (path_join(cur_link, sizeof(cur_link), paths->current, pkg) == 0 &&
			realpath(cur_link, resolved)) {
			printf("location: %s\n", resolved);
		}
	}
	printf("versions:");
	for (size_t i = 0; i < vers.count; i++) {
		bool is_cur = has_active && strcmp(vers.items[i], active_ver) == 0;
		printf(" %s%s", vers.items[i], is_cur ? "*" : "");
	}
	printf("\n");
	printf("binaries:");
	if (bins.count == 0) {
		printf(" (none)");
	}
	else {
		for (size_t i = 0; i < bins.count; i++) printf(" %s", bins.items[i]);
	}
	printf("\n");
	if (mans.count > 0) {
		printf("manpages:");
		for (size_t i = 0; i < mans.count; i++) printf(" %s", mans.items[i]);
		printf("\n");
	}
	strlist_free(&vers);
	strlist_free(&bins);
	strlist_free(&mans);
	return 0;
}

int cmd_use(const bolt_paths_t* paths, const char* pkg, const char* ver, bool force)
{
	if (!is_valid_token(pkg) || !is_valid_token(ver)) {
		fprintf(stderr, "bolt: invalid package or version\n");
		return -1;
	}
	char pkg_dir[PATH_MAX];
	char ver_dir[PATH_MAX];
	struct stat st;
	if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0                   ||
		path_join(ver_dir, sizeof(ver_dir), pkg_dir, ver) < 0 || stat(ver_dir, &st) < 0 ||
		!S_ISDIR(st.st_mode)) {
		fprintf(stderr, "bolt: %s@%s is not installed\n", pkg, ver);
		return -1;
	}
	if (bolt_ensure_dirs(paths) < 0) return -1;
	if (wire_package_links(paths, pkg, ver, force) < 0) return -1;
	printf("bolt: active %s -> %s\n", pkg, ver);
	return 0;
}

int cmd_rm(const bolt_paths_t* paths, const char* pkg, const char* ver)
{
	if (!is_valid_token(pkg) || (ver && !is_valid_token(ver))) {
		fprintf(stderr, "bolt: invalid package or version\n");
		return -1;
	}
	char pkg_dir[PATH_MAX];
	struct stat st;
	if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0 || lstat(pkg_dir, &st) < 0 ||
		!S_ISDIR(st.st_mode)) {
		fprintf(stderr, "bolt: package '%s' is not installed\n", pkg);
		return -1;
	}
	/* Remove entire package */
	if (!ver) {
		unwire_package_links(paths, pkg);
		if (rm_rf(pkg_dir) < 0) {
			perror("bolt: remove package");
			return -1;
		}
		printf("bolt: removed %s\n", pkg);
		return 0;
	}
	/* Remove a single version */
	char ver_dir[PATH_MAX];
	if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, ver) < 0 || lstat(ver_dir, &st) < 0) {
		fprintf(stderr, "bolt: %s@%s is not installed\n", pkg, ver);
		return -1;
	}
	char active_ver[128] = {0};
	bool was_active = (read_current_version(paths, pkg, active_ver, sizeof(active_ver)) == 0 &&
		strcmp(active_ver, ver) == 0);
	if (rm_rf(ver_dir) < 0) {
		perror("bolt: remove version");
		return -1;
	}
	strlist_t remaining;
	strlist_init(&remaining);
	list_dir_tokens(pkg_dir, &remaining);
	if (remaining.count == 0) {
		unwire_package_links(paths, pkg);
		rmdir(pkg_dir);
		printf("bolt: removed %s@%s (no versions remaining)\n", pkg, ver);
	}
	else if (was_active) {
		const char* fallback = remaining.items[remaining.count - 1];
		if (wire_package_links(paths, pkg, fallback, false) == 0) {
			printf("bolt: removed %s@%s (switched active to %s)\n", pkg, ver, fallback);
		}
		else {
			unwire_package_links(paths, pkg);
			printf("bolt: removed %s@%s (unwired active links)\n", pkg, ver);
		}
	}
	else {
		printf("bolt: removed %s@%s\n", pkg, ver);
	}
	strlist_free(&remaining);
	return 0;
}

