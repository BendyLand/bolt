#include "bolt.h"

/* keep includes in this order */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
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

static void collect_callable_bins(const bolt_paths_t* paths, const char* pkg, strlist_t* out)
{
	strlist_t direct;
	strlist_t aliases;
	strlist_init(&direct);
	strlist_init(&aliases);
	collect_pkg_bin_links(paths, pkg, &direct, &aliases);
	for (size_t i = 0; i < direct.count; i++) strlist_push(out, direct.items[i]);
	for (size_t i = 0; i < aliases.count; i++) {
		char lpath[PATH_MAX];
		char target[PATH_MAX];
		if (path_join(lpath, sizeof(lpath), paths->bin, aliases.items[i]) < 0) continue;
		ssize_t len = readlink(lpath, target, sizeof(target) - 1);
		if (len < 0) continue;
		target[len] = '\0';
		const char* tbase = strrchr(target, '/');
		tbase = tbase ? tbase + 1 : target;
		if (!strlist_contains(&direct, tbase)) strlist_push(out, aliases.items[i]);
	}
	strlist_sort(out);
	strlist_free(&direct);
	strlist_free(&aliases);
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

int cmd_list(const bolt_paths_t* paths, const char* filter_pkg, bool show_bins)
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
		strlist_init(&vers);
		list_dir_tokens(pkg_dir, &vers);
		printf("%-18s ", pkg);
		for (size_t v = 0; v < vers.count; v++) {
			bool is_cur = has_active && strcmp(vers.items[v], active_ver) == 0;
			printf("%s%s%s", v > 0 ? ", " : "", vers.items[v], is_cur ? "*" : "");
		}
		if (show_bins) {
			strlist_t bins;
			strlist_init(&bins);
			collect_callable_bins(paths, pkg, &bins);
			if (bins.count > 0) {
				printf("  [bin:");
				for (size_t b = 0; b < bins.count; b++) printf(" %s", bins.items[b]);
				printf("]");
			}
			strlist_free(&bins);
		}
		printf("\n");
		strlist_free(&vers);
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
		strlist_t aliases;
		strlist_init(&vers);
		strlist_init(&bins);
		strlist_init(&aliases);
		list_dir_tokens(pkg_dir, &vers);
		collect_callable_bins(paths, pkg, &bins);
		collect_pkg_bin_links(paths, pkg, NULL, &aliases);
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
		fputs("],\n    \"aliases\": [", stdout);
		for (size_t a = 0; a < aliases.count; a++) {
			if (a > 0) fputs(", ", stdout);
			print_json_str(aliases.items[a]);
		}
		printf("]\n  }%s\n", i + 1 < pkgs.count ? "," : "");
		strlist_free(&vers);
		strlist_free(&bins);
		strlist_free(&aliases);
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
	strlist_t direct_bins;
	strlist_t alias_bins;
	strlist_t all_exes;
	strlist_t exposed_exes;
	strlist_t filtered;
	strlist_t mans;
	bin_filter_t flt;
	strlist_init(&vers);
	strlist_init(&direct_bins);
	strlist_init(&alias_bins);
	strlist_init(&all_exes);
	strlist_init(&exposed_exes);
	strlist_init(&filtered);
	strlist_init(&mans);
	filter_init(&flt);
	filter_load(paths, pkg, &flt);
	list_dir_tokens(pkg_dir, &vers);
	collect_pkg_bin_links(paths, pkg, &direct_bins, &alias_bins);
	collect_owned_mans(paths, pkg, &mans);
	if (has_active) {
		char ver_dir[PATH_MAX];
		bool has_bin_dir = false;
		if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0 &&
			discover_package_assets(ver_dir, &has_bin_dir, &all_exes, NULL) == 0) {
			filter_apply(paths, pkg, &flt, &all_exes, &exposed_exes, &filtered);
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
	if (direct_bins.count == 0) {
		printf(" (none)");
	}
	else {
		for (size_t i = 0; i < direct_bins.count; i++) printf(" %s", direct_bins.items[i]);
	}
	printf("\n");
	if (alias_bins.count > 0) {
		printf("aliases: ");
		for (size_t i = 0; i < alias_bins.count; i++) printf(" %s", alias_bins.items[i]);
		printf("\n");
	}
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
	strlist_free(&direct_bins);
	strlist_free(&alias_bins);
	strlist_free(&all_exes);
	strlist_free(&exposed_exes);
	strlist_free(&filtered);
	strlist_free(&mans);
	return 0;
}

static int show_collision_preferences(const bolt_paths_t* paths)
{
	strlist_t pkgs;
	strlist_init(&pkgs);
	if (list_dir_tokens(paths->current, &pkgs) < 0) {
		perror("bolt: list current");
		strlist_free(&pkgs);
		return -1;
	}
	if (pkgs.count == 0) {
		puts("(no active packages)");
		strlist_free(&pkgs);
		return 0;
	}
	strlist_t* pkg_exes = (strlist_t*)calloc(pkgs.count, sizeof(strlist_t));
	if (!pkg_exes) {
		strlist_free(&pkgs);
		return -1;
	}
	strlist_t unique_exes;
	strlist_init(&unique_exes);
	for (size_t i = 0; i < pkgs.count; i++) {
		strlist_init(&pkg_exes[i]);
		char ver[128];
		char pkg_dir[PATH_MAX];
		char ver_dir[PATH_MAX];
		bool has_bin = false;
		strlist_t all_exes;
		bin_filter_t flt;
		strlist_init(&all_exes);
		filter_init(&flt);
		if (read_current_version(paths, pkgs.items[i], ver, sizeof(ver)) == 0             &&
			path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkgs.items[i]) == 0      &&
			path_join(ver_dir, sizeof(ver_dir), pkg_dir, ver) == 0                        &&
			discover_package_assets(ver_dir, &has_bin, &all_exes, NULL) == 0              &&
			filter_load(paths, pkgs.items[i], &flt) == 0) {
			filter_apply(paths, pkgs.items[i], &flt, &all_exes, &pkg_exes[i], NULL);
			for (size_t e = 0; e < pkg_exes[i].count; e++) {
				if (!strlist_contains(&unique_exes, pkg_exes[i].items[e])) {
					strlist_push(&unique_exes, pkg_exes[i].items[e]);
				}
			}
		}
		filter_free(&flt);
		strlist_free(&all_exes);
	}
	strlist_sort(&unique_exes);
	size_t collisions = 0;
	for (size_t e = 0; e < unique_exes.count; e++) {
		const char* exe = unique_exes.items[e];
		size_t nprov = 0;
		for (size_t p = 0; p < pkgs.count; p++) {
			if (strlist_contains(&pkg_exes[p], exe)) nprov++;
		}
		if (nprov < 2) continue;
		collisions++;
		char bin_link[PATH_MAX];
		char owner[256] = "(unmanaged)";
		if (path_join(bin_link, sizeof(bin_link), paths->bin, exe) == 0) {
			if (read_bin_owner(bin_link, owner, sizeof(owner)) != 1) {
				snprintf(owner, sizeof(owner), "(unmanaged)");
			}
		}
		printf("%-18s -> %-12s (aliases:", exe, owner);
		bool first = true;
		for (size_t p = 0; p < pkgs.count; p++) {
			if (!strlist_contains(&pkg_exes[p], exe)) continue;
			printf("%s %s-%s", first ? "" : ",", pkgs.items[p], exe);
			first = false;
		}
		printf(")\n");
	}
	if (collisions == 0) puts("(no colliding binaries across installed packages)");
	for (size_t i = 0; i < pkgs.count; i++) strlist_free(&pkg_exes[i]);
	free(pkg_exes);
	strlist_free(&unique_exes);
	strlist_free(&pkgs);
	return 0;
}

int cmd_prefer(const bolt_paths_t* paths, const char* pkg, const strlist_t* bins, bool force)
{
	if (!pkg) return show_collision_preferences(paths);
	if (!is_valid_token(pkg)) {
		fprintf(stderr, "bolt: invalid package name '%s'\n", pkg);
		return -1;
	}
	char pkg_dir[PATH_MAX];
	char ver_dir[PATH_MAX];
	char active_ver[128];
	struct stat st;
	if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0 || stat(pkg_dir, &st) < 0 ||
		!S_ISDIR(st.st_mode)) {
		fprintf(stderr, "bolt: package '%s' is not installed\n", pkg);
		return -1;
	}
	if (read_current_version(paths, pkg, active_ver, sizeof(active_ver)) < 0 ||
		path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) < 0         ||
		stat(ver_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
		fprintf(stderr, "bolt: package '%s' has no active version\n", pkg);
		return -1;
	}
	bool has_bin = false;
	strlist_t all_exes;
	strlist_t exposed;
	strlist_t hidden;
	bin_filter_t flt;
	strlist_init(&all_exes);
	strlist_init(&exposed);
	strlist_init(&hidden);
	filter_init(&flt);
	if (discover_package_assets(ver_dir, &has_bin, &all_exes, NULL) < 0 ||
		filter_load(paths, pkg, &flt) < 0                               ||
		filter_apply(paths, pkg, &flt, &all_exes, &exposed, &hidden) < 0) {
		filter_free(&flt);
		strlist_free(&all_exes);
		strlist_free(&exposed);
		strlist_free(&hidden);
		return -1;
	}
	if (bins && bins->count > 0) {
		for (size_t i = 0; i < bins->count; i++) {
			const char* req = bins->items[i];
			if (!strlist_contains(&exposed, req)) {
				if (strlist_contains(&hidden, req)) {
					fprintf(
						stderr,
						"bolt: '%s' is currently filtered out in '%s' (update 'bolt filter %s' first)\n",
						req,
						pkg,
						pkg
					);
				}
				else {
					fprintf(stderr, "bolt: package '%s' does not provide '%s'\n", pkg, req);
				}
				filter_free(&flt);
				strlist_free(&all_exes);
				strlist_free(&exposed);
				strlist_free(&hidden);
				return -1;
			}
		}
	}
	filter_free(&flt);
	strlist_free(&all_exes);
	strlist_free(&exposed);
	strlist_free(&hidden);
	if (bolt_ensure_dirs(paths) < 0) return -1;
	if (reconcile_all_links(paths, pkg, bins, force) < 0) return -1;
	if (bins && bins->count > 0) {
		printf("bolt: preferred %s for:", pkg);
		for (size_t i = 0; i < bins->count; i++) printf(" %s", bins->items[i]);
		printf("\n");
	}
	else {
		strlist_t direct;
		strlist_init(&direct);
		collect_pkg_bin_links(paths, pkg, &direct, NULL);
		printf(
			"bolt: preferred %s (%zu default executable%s active)\n",
			pkg,
			direct.count,
			direct.count == 1 ? "" : "s"
		);
		strlist_free(&direct);
	}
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
		strlist_t exposed_exes;
		strlist_t filtered;
		strlist_init(&bins);
		strlist_init(&all_exes);
		strlist_init(&exposed_exes);
		strlist_init(&filtered);
		collect_callable_bins(paths, pkg, &bins);
		if (has_active) {
			char ver_dir[PATH_MAX];
			bool has_bin_dir = false;
			if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0 &&
				discover_package_assets(ver_dir, &has_bin_dir, &all_exes, NULL) == 0) {
				filter_apply(paths, pkg, &flt, &all_exes, &exposed_exes, &filtered);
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
		strlist_free(&exposed_exes);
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
	strlist_t exposed_exes;
	strlist_t filtered;
	bin_filter_t cur_flt;
	strlist_init(&bins);
	strlist_init(&all_exes);
	strlist_init(&exposed_exes);
	strlist_init(&filtered);
	filter_init(&cur_flt);
	filter_load(paths, pkg, &cur_flt);
	collect_callable_bins(paths, pkg, &bins);
	char ver_dir[PATH_MAX];
	bool has_bin_dir = false;
	if (path_join(ver_dir, sizeof(ver_dir), pkg_dir, active_ver) == 0 &&
		discover_package_assets(ver_dir, &has_bin_dir, &all_exes, NULL) == 0) {
		filter_apply(paths, pkg, &cur_flt, &all_exes, &exposed_exes, &filtered);
	}
	size_t hidden_count = filtered.count;
	if (opts->reset_filter) {
		printf(
			"bolt: cleared filter for %s@%s (%zu executable%s exposed)\n",
			pkg,
			active_ver,
			exposed_exes.count,
			exposed_exes.count == 1 ? "" : "s"
		);
	}
	else if (bins.count > 0 && bins.count <= 8) {
		printf("bolt: filtered %s@%s (%zu exposed:", pkg, active_ver, exposed_exes.count);
		for (size_t i = 0; i < bins.count; i++) printf(" %s", bins.items[i]);
		printf("; %zu filtered)\n", hidden_count);
	}
	else {
		printf(
			"bolt: filtered %s@%s (%zu exposed; %zu filtered)\n",
			pkg,
			active_ver,
			exposed_exes.count,
			hidden_count
		);
	}
	filter_free(&cur_flt);
	strlist_free(&bins);
	strlist_free(&all_exes);
	strlist_free(&exposed_exes);
	strlist_free(&filtered);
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

static bool is_live_bolt_pid(pid_t pid)
{
	if (pid <= 0) return false;
	if (pid == getpid()) return true;
	if (kill(pid, 0) < 0 && errno == ESRCH) return false;
	char comm_path[64];
	snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", (int)pid);
	FILE* fp = fopen(comm_path, "r");
	if (!fp) {
		/* Conservative fallback if /proc is unavailable */
		return kill(pid, 0) == 0 || errno == EPERM;
	}
	char comm[64] = {0};
	bool match = false;
	if (fgets(comm, sizeof(comm), fp)) {
		comm[strcspn(comm, "\r\n")] = '\0';
		match = (strcmp(comm, "bolt") == 0);
	}
	fclose(fp);
	return match;
}

/*
 * Matches bolt internal temporary entries and extracts their creator PID
 * (0 if no valid PID suffix is present).
 */
static bool match_temp_artifact(const char* name, pid_t* out_pid)
{
	static const char* const prefixes[] = {
		".staging-unwrap-",
		".staging-",
		".link-tmp-",
		".bolt-filter.tmp-",
		".bolt-tmp-",
	};
	*out_pid = 0;
	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		size_t plen = strlen(prefixes[i]);
		if (strncmp(name, prefixes[i], plen) == 0) {
			const char* p = name + plen;
			long val = 0;
			size_t digits = 0;
			while (*p && isdigit((unsigned char)*p) && digits < 10) {
				val = val * 10 + (*p - '0');
				p++;
				digits++;
			}
			if (digits > 0 && (*p == '\0' || *p == '-') && val > 0) {
				*out_pid = (pid_t)val;
			}
			return true;
		}
	}
	return false;
}

typedef struct
{
	bool dry_run;
	size_t items;
	uint64_t bytes;
	bool need_reconcile;
} clean_ctx_t;

static void record_clean_item(
	clean_ctx_t* ctx,
	const char* full_path,
	const char* label,
	const char* rel_display
)
{
	uint64_t sz = path_disk_usage(full_path);
	char sz_buf[64];
	format_bytes(sz, sz_buf, sizeof(sz_buf));
	if (ctx->dry_run) {
		if (sz > 0) printf("bolt: would remove %s %s (%s)\n", label, rel_display, sz_buf);
		else printf("bolt: would remove %s %s\n", label, rel_display);
		ctx->items++;
		ctx->bytes += sz;
		return;
	}
	if (rm_rf(full_path) == 0) {
		if (sz > 0) printf("bolt: removed %s %s (%s)\n", label, rel_display, sz_buf);
		else printf("bolt: removed %s %s\n", label, rel_display);
		ctx->items++;
		ctx->bytes += sz;
	}
	else {
		perror(full_path);
	}
}

static void sweep_temp_entries_in_dir(
	clean_ctx_t* ctx,
	const char* dir_path,
	const char* rel_prefix
)
{
	DIR* d = opendir(dir_path);
	if (!d) return;
	strlist_t names;
	strlist_init(&names);
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		strlist_push(&names, de->d_name);
	}
	closedir(d);
	strlist_sort(&names);
	for (size_t i = 0; i < names.count; i++) {
		const char* name = names.items[i];
		pid_t pid = 0;
		if (!match_temp_artifact(name, &pid)) continue;
		char full[PATH_MAX];
		char rel[PATH_MAX];
		if (path_join(full, sizeof(full), dir_path, name) < 0 ||
			path_join(rel, sizeof(rel), rel_prefix, name) < 0) {
			continue;
		}
		if (pid > 0 && is_live_bolt_pid(pid)) {
			printf("bolt: skipping active staging entry %s (pid %d running)\n", rel, (int)pid);
			continue;
		}
		record_clean_item(ctx, full, "leftover staging/temp", rel);
	}
	strlist_free(&names);
}

int cmd_clean(const bolt_paths_t* paths, bool dry_run)
{
	clean_ctx_t ctx = {0};
	ctx.dry_run = dry_run;
	strlist_t removed_cur_pkgs;
	strlist_init(&removed_cur_pkgs);
	/* 1. Sweep packages/.staging-* and inspect packages/<pkg>/ slots */
	sweep_temp_entries_in_dir(&ctx, paths->packages, "packages");
	strlist_t pkgs;
	strlist_init(&pkgs);
	list_dir_tokens(paths->packages, &pkgs);
	for (size_t i = 0; i < pkgs.count; i++) {
		const char* pkg = pkgs.items[i];
		char pkg_dir[PATH_MAX];
		char pkg_rel[PATH_MAX];
		if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0 ||
			path_join(pkg_rel, sizeof(pkg_rel), "packages", pkg) < 0) {
			continue;
		}
		struct stat pst;
		if (lstat(pkg_dir, &pst) < 0 || !S_ISDIR(pst.st_mode)) continue;
		sweep_temp_entries_in_dir(&ctx, pkg_dir, pkg_rel);
		/* Check version entries inside packages/<pkg>/ for broken --link slots */
		strlist_t vers;
		strlist_init(&vers);
		list_dir_tokens(pkg_dir, &vers);
		size_t valid_versions = 0;
		for (size_t v = 0; v < vers.count; v++) {
			char ver_path[PATH_MAX];
			char ver_rel[PATH_MAX];
			if (path_join(ver_path, sizeof(ver_path), pkg_dir, vers.items[v]) < 0 ||
				path_join(ver_rel, sizeof(ver_rel), pkg_rel, vers.items[v]) < 0) {
				continue;
			}
			struct stat lst;
			struct stat tst;
			if (lstat(ver_path, &lst) < 0) continue;
			if (S_ISLNK(lst.st_mode) && (stat(ver_path, &tst) < 0 || !S_ISDIR(tst.st_mode))) {
				record_clean_item(&ctx, ver_path, "broken --link slot", ver_rel);
				ctx.need_reconcile = true;
				continue;
			}
			if (stat(ver_path, &tst) == 0 && S_ISDIR(tst.st_mode)) valid_versions++;
		}
		strlist_free(&vers);
		if (valid_versions == 0) {
			record_clean_item(&ctx, pkg_dir, "orphaned package directory", pkg_rel);
			ctx.need_reconcile = true;
		}
	}
	strlist_free(&pkgs);
	/* 2. Sweep current/.bolt-tmp-* and dangling current/<pkg> symlinks */
	sweep_temp_entries_in_dir(&ctx, paths->current, "current");
	strlist_t cur_entries;
	strlist_init(&cur_entries);
	list_dir_tokens(paths->current, &cur_entries);
	for (size_t i = 0; i < cur_entries.count; i++) {
		const char* pkg = cur_entries.items[i];
		char cur_link[PATH_MAX];
		char cur_rel[PATH_MAX];
		if (path_join(cur_link, sizeof(cur_link), paths->current, pkg) < 0 ||
			path_join(cur_rel, sizeof(cur_rel), "current", pkg) < 0) {
			continue;
		}
		/* Check if target exists (or was flagged as broken --link slot in dry-run) */
		struct stat tst;
		bool broken = (stat(cur_link, &tst) < 0 || !S_ISDIR(tst.st_mode));
		if (broken) {
			record_clean_item(&ctx, cur_link, "dangling symlink", cur_rel);
			strlist_push(&removed_cur_pkgs, pkg);
			ctx.need_reconcile = true;
		}
	}
	strlist_free(&cur_entries);
	/* 3. Sweep bin/.bolt-tmp-* and dangling bolt-managed symlinks in bin/ */
	sweep_temp_entries_in_dir(&ctx, paths->bin, "bin");
	strlist_t bin_entries;
	strlist_init(&bin_entries);
	list_dir_tokens(paths->bin, &bin_entries);
	for (size_t i = 0; i < bin_entries.count; i++) {
		const char* bname = bin_entries.items[i];
		char lpath[PATH_MAX];
		char brel[PATH_MAX];
		if (path_join(lpath, sizeof(lpath), paths->bin, bname) < 0 ||
			path_join(brel, sizeof(brel), "bin", bname) < 0) {
			continue;
		}
		char owner[256];
		if (read_bin_owner(lpath, owner, sizeof(owner)) != 1) continue;
		struct stat tst;
		if (stat(lpath, &tst) < 0 || strlist_contains(&removed_cur_pkgs, owner)) {
			record_clean_item(&ctx, lpath, "dangling symlink", brel);
			ctx.need_reconcile = true;
		}
	}
	strlist_free(&bin_entries);
	/* 4. Sweep share/man/manN temp files, dangling links, and empty section dirs */
	strlist_t man_sects;
	strlist_init(&man_sects);
	list_dir_tokens(paths->man, &man_sects);
	for (size_t s = 0; s < man_sects.count; s++) {
		const char* sect = man_sects.items[s];
		if (strncmp(sect, "man", 3) != 0) continue;
		char sect_dir[PATH_MAX];
		char sect_rel[PATH_MAX];
		if (path_join(sect_dir, sizeof(sect_dir), paths->man, sect) < 0 ||
			path_join(sect_rel, sizeof(sect_rel), "share/man", sect) < 0) {
			continue;
		}
		struct stat sst;
		if (lstat(sect_dir, &sst) < 0 || !S_ISDIR(sst.st_mode)) continue;
		sweep_temp_entries_in_dir(&ctx, sect_dir, sect_rel);
		strlist_t pages;
		strlist_init(&pages);
		list_dir_tokens(sect_dir, &pages);
		size_t kept_pages = 0;
		for (size_t p = 0; p < pages.count; p++) {
			char lpath[PATH_MAX];
			char prel[PATH_MAX];
			if (path_join(lpath, sizeof(lpath), sect_dir, pages.items[p]) < 0 ||
				path_join(prel, sizeof(prel), sect_rel, pages.items[p]) < 0) {
				continue;
			}
			char owner[256];
			struct stat tst;
			if (read_bin_owner(lpath, owner, sizeof(owner)) == 1 &&
				(stat(lpath, &tst) < 0 || strlist_contains(&removed_cur_pkgs, owner))) {
				record_clean_item(&ctx, lpath, "dangling symlink", prel);
				ctx.need_reconcile = true;
			}
			else {
				kept_pages++;
			}
		}
		strlist_free(&pages);
		if (kept_pages == 0 && !dry_run) rmdir(sect_dir);
	}
	strlist_free(&man_sects);
	strlist_free(&removed_cur_pkgs);
	if (!dry_run && ctx.need_reconcile) {
		reconcile_all_links(paths, NULL, NULL, false);
	}
	if (ctx.items == 0) {
		puts("bolt: nothing to clean");
	}
	else {
		char total_buf[64];
		format_bytes(ctx.bytes, total_buf, sizeof(total_buf));
		if (dry_run) {
			printf(
				"bolt: dry run: %zu item%s (%s reclaimable)\n",
				ctx.items,
				ctx.items == 1 ? "" : "s",
				total_buf
			);
		}
		else {
			printf(
				"bolt: cleaned %zu item%s (%s reclaimed)\n",
				ctx.items,
				ctx.items == 1 ? "" : "s",
				total_buf
			);
		}
	}
	return 0;
}

