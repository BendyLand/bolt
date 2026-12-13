#include "bolt.h"

/* keep includes in this order */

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

static bool read_slot_link_target(
	const char* pkg_dir,
	const char* pkg,
	const char* ver,
	char* out,
	size_t out_size
)
{
	char ver_dir[PATH_MAX];
	if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, ver) < 0) return false;
	struct stat st;
	if (lstat(ver_dir, &st) < 0) return false;
	if (S_ISLNK(st.st_mode)) {
		ssize_t len = readlink(ver_dir, out, out_size - 1);
		if (len < 0) return false;
		out[len] = '\0';
		return true;
	}
	if (S_ISDIR(st.st_mode)) {
		char bin_path[PATH_MAX];
		char exe_path[PATH_MAX];
		if (path_join(bin_path, sizeof(bin_path), ver_dir, "bin") == 0 &&
			path_join(exe_path, sizeof(exe_path), bin_path, pkg) == 0  &&
			lstat(exe_path, &st) == 0 && S_ISLNK(st.st_mode)) {
			ssize_t len = readlink(exe_path, out, out_size - 1);
			if (len > 0 && out[0] == '/') {
				out[len] = '\0';
				return true;
			}
		}
	}
	return false;
}

static void print_json_str(const char* s)
{
	putchar('"');
	for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
		switch (*p) {
		case '"':
			fputs("\\\"", stdout);
			break;
		case '\\':
			fputs("\\\\", stdout);
			break;
		case '\b':
			fputs("\\b", stdout);
			break;
		case '\f':
			fputs("\\f", stdout);
			break;
		case '\n':
			fputs("\\n", stdout);
			break;
		case '\r':
			fputs("\\r", stdout);
			break;
		case '\t':
			fputs("\\t", stdout);
			break;
		default:
			if (*p < 0x20) printf("\\u%04x", (unsigned int)*p);
			else putchar(*p);
			break;
		}
	}
	putchar('"');
}

int cmd_export(const bolt_paths_t* paths, const char* filter_pkg, const export_opts_t* opts)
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
			perror("bolt: export packages");
			strlist_free(&pkgs);
			return -1;
		}
	}
	if (!opts->json) {
		for (size_t i = 0; i < pkgs.count; i++) {
			const char* pkg = pkgs.items[i];
			char pkg_dir[PATH_MAX];
			if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0) continue;
			if (opts->all_versions) {
				strlist_t vers;
				strlist_init(&vers);
				list_dir_tokens(pkg_dir, &vers);
				for (size_t v = 0; v < vers.count; v++) {
					printf("%s@%s\n", pkg, vers.items[v]);
				}
				strlist_free(&vers);
			}
			else {
				char active_ver[128] = {0};
				char ver_dir[PATH_MAX];
				struct stat st;
				if (read_current_version(paths, pkg, active_ver, sizeof(active_ver)) == 0 &&
					path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0         &&
					stat(ver_dir, &st) == 0) {
					printf("%s@%s\n", pkg, active_ver);
				}
			}
		}
		strlist_free(&pkgs);
		return 0;
	}
	/* JSON export */
	if (pkgs.count == 0) {
		puts("[]");
		strlist_free(&pkgs);
		return 0;
	}
	puts("[");
	for (size_t i = 0; i < pkgs.count; i++) {
		const char* pkg = pkgs.items[i];
		char pkg_dir[PATH_MAX];
		if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0) continue;
		char active_ver[128] = {0};
		char ver_dir[PATH_MAX];
		struct stat st;
		bool has_active = (read_current_version(paths, pkg, active_ver, sizeof(active_ver)) == 0 &&
			path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0                        &&
			stat(ver_dir, &st) == 0);
		char link_target[PATH_MAX] = {0};
		bool is_linked = has_active &&
			read_slot_link_target(pkg_dir, pkg, active_ver, link_target, sizeof(link_target));
		strlist_t vers;
		strlist_t bins;
		strlist_init(&vers);
		strlist_init(&bins);
		list_dir_tokens(pkg_dir, &vers);
		collect_owned_bins(paths, pkg, &bins);
		fputs("  {\n    \"name\": ", stdout);
		print_json_str(pkg);
		fputs(",\n    \"active\": ", stdout);
		if (has_active) print_json_str(active_ver);
		else fputs("null", stdout);
		fputs(",\n    \"linked_to\": ", stdout);
		if (is_linked) print_json_str(link_target);
		else fputs("null", stdout);
		fputs(",\n    \"versions\": [", stdout);
		for (size_t v = 0; v < vers.count; v++) {
			if (v > 0) fputs(", ", stdout);
			print_json_str(vers.items[v]);
		}
		fputs("],\n    \"binaries\": [", stdout);
		for (size_t b = 0; b < bins.count; b++) {
			if (b > 0) fputs(", ", stdout);
			print_json_str(bins.items[b]);
		}
		printf("]\n  }%s\n", i + 1 < pkgs.count ? "," : "");
		strlist_free(&vers);
		strlist_free(&bins);
	}
	puts("]");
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
	strlist_t all_exes;
	strlist_t filtered;
	strlist_t mans;
	bin_filter_t flt;
	strlist_init(&vers);
	strlist_init(&bins);
	strlist_init(&all_exes);
	strlist_init(&filtered);
	strlist_init(&mans);
	filter_init(&flt);
	filter_load(paths, pkg, &flt);
	list_dir_tokens(pkg_dir, &vers);
	collect_owned_bins(paths, pkg, &bins);
	collect_owned_mans(paths, pkg, &mans);
	if (has_active) {
		char ver_dir[PATH_MAX];
		bool has_bin_dir = false;
		if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0) {
			discover_package_assets(ver_dir, &has_bin_dir, &all_exes, NULL);
			for (size_t i = 0; i < all_exes.count; i++) {
				if (!strlist_contains(&bins, all_exes.items[i])) {
					strlist_push(&filtered, all_exes.items[i]);
				}
			}
		}
	}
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
	if (filter_is_active(&flt)) {
		char fdesc[512];
		filter_format(&flt, fdesc, sizeof(fdesc));
		printf("filter:   %s\n", fdesc);
	}
	printf("binaries:");
	if (bins.count == 0) {
		printf(" (none)");
	}
	else {
		for (size_t i = 0; i < bins.count; i++) printf(" %s", bins.items[i]);
	}
	printf("\n");
	if (filtered.count > 0) {
		printf("filtered:");
		for (size_t i = 0; i < filtered.count; i++) printf(" %s", filtered.items[i]);
		printf("\n");
	}
	if (mans.count > 0) {
		printf("manpages:");
		for (size_t i = 0; i < mans.count; i++) printf(" %s", mans.items[i]);
		printf("\n");
	}
	filter_free(&flt);
	strlist_free(&vers);
	strlist_free(&bins);
	strlist_free(&all_exes);
	strlist_free(&filtered);
	strlist_free(&mans);
	return 0;
}

static int apply_filter_and_wire(
	const bolt_paths_t* paths,
	const char* pkg,
	const char* ver,
	const install_opts_t* opts
)
{
	bin_filter_t prev_flt;
	filter_init(&prev_flt);
	filter_load(paths, pkg, &prev_flt);
	int save_rc = opts->reset_filter ? filter_clear(paths, pkg) : filter_save(paths, pkg, &opts->filter);
	if (save_rc < 0) {
		perror("bolt: save filter");
		filter_free(&prev_flt);
		return -1;
	}
	if (wire_package_links(paths, pkg, ver, opts->force) < 0) {
		filter_save(paths, pkg, &prev_flt);
		filter_free(&prev_flt);
		return -1;
	}
	filter_free(&prev_flt);
	return 0;
}

int cmd_use(
	const bolt_paths_t* paths,
	const char* pkg,
	const char* ver,
	const install_opts_t* opts
)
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
	if (opts->has_filter_opts || opts->reset_filter) {
		if (apply_filter_and_wire(paths, pkg, ver, opts) < 0) return -1;
	}
	else {
		if (wire_package_links(paths, pkg, ver, opts->force) < 0) return -1;
	}
	printf("bolt: active %s -> %s\n", pkg, ver);
	return 0;
}

int cmd_filter(const bolt_paths_t* paths, const char* pkg, const install_opts_t* opts)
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
	char active_ver[128] = {0};
	bool has_active = (read_current_version(paths, pkg, active_ver, sizeof(active_ver)) == 0);
	/* Inspection mode: 'bolt filter <pkg>' */
	if (!opts->has_filter_opts && !opts->reset_filter) {
		bin_filter_t flt;
		filter_init(&flt);
		filter_load(paths, pkg, &flt);
		char fdesc[512];
		filter_format(&flt, fdesc, sizeof(fdesc));
		strlist_t bins;
		strlist_t all_exes;
		strlist_t filtered;
		strlist_init(&bins);
		strlist_init(&all_exes);
		strlist_init(&filtered);
		collect_owned_bins(paths, pkg, &bins);
		if (has_active) {
			char ver_dir[PATH_MAX];
			bool has_bin_dir = false;
			if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0) {
				discover_package_assets(ver_dir, &has_bin_dir, &all_exes, NULL);
				for (size_t i = 0; i < all_exes.count; i++) {
					if (!strlist_contains(&bins, all_exes.items[i])) {
						strlist_push(&filtered, all_exes.items[i]);
					}
				}
			}
		}
		printf("package:  %s\n", pkg);
		printf("filter:   %s\n", fdesc);
		printf("exposed:");
		if (bins.count == 0) printf("  (none)");
		else {
			printf(" ");
			for (size_t i = 0; i < bins.count; i++) printf(" %s", bins.items[i]);
		}
		printf("\n");
		printf("filtered:");
		if (filtered.count == 0) printf(" (none)");
		else {
			for (size_t i = 0; i < filtered.count; i++) printf(" %s", filtered.items[i]);
		}
		printf("\n");
		filter_free(&flt);
		strlist_free(&bins);
		strlist_free(&all_exes);
		strlist_free(&filtered);
		return 0;
	}
	/* Mutation mode */
	if (bolt_ensure_dirs(paths) < 0) return -1;
	if (!has_active) {
		int rc = opts->reset_filter ? filter_clear(paths, pkg) : filter_save(paths, pkg, &opts->filter);
		if (rc < 0) {
			perror("bolt: save filter");
			return -1;
		}
		printf("bolt: updated filter for %s (no active version)\n", pkg);
		return 0;
	}
	if (apply_filter_and_wire(paths, pkg, active_ver, opts) < 0) return -1;
	strlist_t bins;
	strlist_t all_exes;
	strlist_init(&bins);
	strlist_init(&all_exes);
	collect_owned_bins(paths, pkg, &bins);
	char ver_dir[PATH_MAX];
	bool has_bin_dir = false;
	if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0) {
		discover_package_assets(ver_dir, &has_bin_dir, &all_exes, NULL);
	}
	size_t hidden_count = all_exes.count >= bins.count ? all_exes.count - bins.count : 0;
	if (opts->reset_filter) {
		printf(
			"bolt: cleared filter for %s@%s (%zu executable%s exposed)\n",
			pkg,
			active_ver,
			bins.count,
			bins.count == 1 ? "" : "s"
		);
	}
	else if (bins.count > 0 && bins.count <= 8) {
		printf("bolt: filtered %s@%s (%zu exposed:", pkg, active_ver, bins.count);
		for (size_t i = 0; i < bins.count; i++) printf(" %s", bins.items[i]);
		printf("; %zu filtered)\n", hidden_count);
	}
	else {
		printf(
			"bolt: filtered %s@%s (%zu exposed; %zu filtered)\n",
			pkg,
			active_ver,
			bins.count,
			hidden_count
		);
	}
	strlist_free(&bins);
	strlist_free(&all_exes);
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
		rm_rf(pkg_dir);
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

