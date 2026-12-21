/* clang-format off */
#include "bolt.h"
/* clang-format on */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

void strlist_init(strlist_t* list)
{
	list->items = NULL;
	list->count = 0;
	list->cap = 0;
}

void strlist_free(strlist_t* list)
{
	if (!list) return;
	for (size_t i = 0; i < list->count; i++) free(list->items[i]);
	free(list->items);
	list->items = NULL;
	list->count = 0;
	list->cap = 0;
}

int strlist_push(strlist_t* list, const char* s)
{
	if (list->count == list->cap) {
		size_t next = list->cap ? list->cap * 2 : 8;
		char** nitems = (char**)realloc(list->items, next * sizeof(char*));
		if (!nitems) return -1;
		list->items = nitems;
		list->cap = next;
	}
	char* dup = strdup(s);
	if (!dup) return -1;
	list->items[list->count++] = dup;
	return 0;
}

bool strlist_contains(const strlist_t* list, const char* s)
{
	for (size_t i = 0; i < list->count; i++) {
		if (strcmp(list->items[i], s) == 0) return true;
	}
	return false;
}

static int cmp_cstr_ptr(const void* a, const void* b)
{
	const char* sa = *(const char* const*)a;
	const char* sb = *(const char* const*)b;
	return strverscmp(sa, sb);
}

void strlist_sort(strlist_t* list)
{
	if (list->count > 1) qsort(list->items, list->count, sizeof(char*), cmp_cstr_ptr);
}

int path_join(char* buf, size_t size, const char* a, const char* b)
{
	size_t alen = strlen(a);
	while (alen > 1 && a[alen - 1] == '/') alen--;
	while (*b == '/') b++;
	int n;
	if (alen == 1 && a[0] == '/') n = snprintf(buf, size, "/%s", b);
	else if (*b == '\0') n = snprintf(buf, size, "%.*s", (int)alen, a);
	else n = snprintf(buf, size, "%.*s/%s", (int)alen, a, b);
	if (n < 0 || (size_t)n >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

int bolt_init_paths(bolt_paths_t* paths, const char* root_override)
{
	memset(paths, 0, sizeof(*paths));
	const char* env_root = root_override ? root_override : getenv("BOLT_ROOT");
	if (env_root && *env_root) {
		if (snprintf(paths->root, sizeof(paths->root), "%s",
			env_root) >= (int)sizeof(paths->root)) {
			return -1;
		}
	}
	else {
		const char* xdg = getenv("XDG_DATA_HOME");
		if (xdg && *xdg) {
			if (path_join(paths->root, sizeof(paths->root), xdg, "bolt") < 0) return -1;
		}
		else {
			const char* home = getenv("HOME");
			if (!home || !*home) {
				struct passwd* pw = getpwuid(getuid());
				if (pw) home = pw->pw_dir;
			}
			if (!home || !*home) {
				fprintf(stderr, "bolt: cannot determine HOME directory\n");
				return -1;
			}
			if (path_join(paths->root, sizeof(paths->root), home, ".local/share/bolt") < 0) {
				return -1;
			}
		}
	}
	/* Strip trailing slashes on root (except "/") */
	size_t rlen = strlen(paths->root);
	while (rlen > 1 && paths->root[rlen - 1] == '/') paths->root[--rlen] = '\0';
	if (path_join(paths->bin, sizeof(paths->bin), paths->root, "bin") < 0             ||
		path_join(paths->share, sizeof(paths->share), paths->root, "share") < 0       ||
		path_join(paths->man, sizeof(paths->man), paths->share, "man") < 0            ||
		path_join(paths->current, sizeof(paths->current), paths->root, "current") < 0 ||
		path_join(paths->packages, sizeof(paths->packages), paths->root, "packages") < 0) {
		return -1;
	}
	return 0;
}

int mkdir_p(const char* path, mode_t mode)
{
	char tmp[PATH_MAX];
	int n = snprintf(tmp, sizeof(tmp), "%s", path);
	if (n < 0 || (size_t)n >= sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	size_t len = (size_t)n;
	if (len == 0) return 0;
	while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
	for (char* p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
	return 0;
}

int bolt_ensure_dirs(const bolt_paths_t* paths)
{
	if (mkdir_p(paths->bin, 0755) < 0 || mkdir_p(paths->man, 0755) < 0 ||
		mkdir_p(paths->current, 0755) < 0 || mkdir_p(paths->packages, 0755) < 0) {
		perror("bolt: mkdir");
		return -1;
	}
	return 0;
}

int rm_rf(const char* path)
{
	struct stat st;
	if (lstat(path, &st) < 0) {
		if (errno == ENOENT) return 0;
		return -1;
	}
	if (!S_ISDIR(st.st_mode)) return unlink(path);
	if ((st.st_mode & S_IRWXU) != S_IRWXU) chmod(path, st.st_mode | S_IRWXU);
	DIR* d = opendir(path);
	if (!d) return -1;
	struct dirent* de;
	int ret = 0;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		char child[PATH_MAX];
		if (path_join(child, sizeof(child), path, de->d_name) < 0) {
			ret = -1;
			break;
		}
		if (rm_rf(child) < 0) {
			ret = -1;
			break;
		}
	}
	closedir(d);
	if (ret == 0 && rmdir(path) < 0) ret = -1;
	return ret;
}

int copy_file(const char* src, const char* dst, mode_t mode)
{
	int in_fd = open(src, O_RDONLY);
	if (in_fd < 0) return -1;
	int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode & 07777);
	if (out_fd < 0) {
		close(in_fd);
		return -1;
	}
	char buf[65536];
	ssize_t r;
	int rc = 0;
	while ((r = read(in_fd, buf, sizeof(buf))) > 0) {
		if (bolt_interrupted()) {
			rc = -1;
			break;
		}
		char* p = buf;
		ssize_t rem = r;
		while (rem > 0) {
			ssize_t w = write(out_fd, p, (size_t)rem);
			if (w < 0) {
				if (errno == EINTR && !bolt_interrupted()) continue;
				rc = -1;
				break;
			}
			p += w;
			rem -= w;
		}
		if (rc < 0) break;
	}
	if (r < 0) rc = -1;
	if (rc == 0 && fchmod(out_fd, mode & 07777) < 0) rc = -1;
	close(out_fd);
	close(in_fd);
	return rc;
}

int copy_tree(const char* src, const char* dst)
{
	struct stat st;
	if (lstat(src, &st) < 0) return -1;
	if (S_ISLNK(st.st_mode)) {
		char target[PATH_MAX];
		ssize_t len = readlink(src, target, sizeof(target) - 1);
		if (len < 0) return -1;
		target[len] = '\0';
		unlink(dst);
		return symlink(target, dst);
	}
	if (S_ISREG(st.st_mode)) return copy_file(src, dst, st.st_mode);
	if (S_ISDIR(st.st_mode)) {
		if (mkdir_p(dst, st.st_mode | 0700) < 0) return -1;
		DIR* d = opendir(src);
		if (!d) return -1;
		struct dirent* de;
		int rc = 0;
		while ((de = readdir(d)) != NULL) {
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
			char s_child[PATH_MAX];
			char d_child[PATH_MAX];
			if (path_join(s_child, sizeof(s_child), src, de->d_name) < 0 ||
				path_join(d_child, sizeof(d_child), dst, de->d_name) < 0 ||
				copy_tree(s_child, d_child) < 0) {
				rc = -1;
				break;
			}
		}
		closedir(d);
		chmod(dst, st.st_mode & 07777);
		return rc;
	}
	/* Ignore FIFOs/sockets/devices */
	return 0;
}

static volatile sig_atomic_t g_caught_sig = 0;
static struct sigaction g_old_sigint;
static struct sigaction g_old_sigterm;
static bool g_installed_sigint = false;
static bool g_installed_sigterm = false;

static void bolt_sig_handler(int sig)
{
	if (!g_caught_sig) g_caught_sig = sig;
}

void bolt_sigguard_begin(void)
{
	g_caught_sig = 0;
	g_installed_sigint = false;
	g_installed_sigterm = false;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = bolt_sig_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESETHAND;
	if (sigaction(SIGINT, NULL, &g_old_sigint) == 0 && g_old_sigint.sa_handler != SIG_IGN) {
		if (sigaction(SIGINT, &sa, NULL) == 0) g_installed_sigint = true;
	}
	if (sigaction(SIGTERM, NULL, &g_old_sigterm) == 0 && g_old_sigterm.sa_handler != SIG_IGN) {
		if (sigaction(SIGTERM, &sa, NULL) == 0) g_installed_sigterm = true;
	}
}

int bolt_sigguard_end(void)
{
	int sig = (int)g_caught_sig;
	if (g_installed_sigint) {
		sigaction(SIGINT, &g_old_sigint, NULL);
		g_installed_sigint = false;
	}
	if (g_installed_sigterm) {
		sigaction(SIGTERM, &g_old_sigterm, NULL);
		g_installed_sigterm = false;
	}
	g_caught_sig = 0;
	return sig;
}

bool bolt_interrupted(void)
{
	return g_caught_sig != 0;
}

uint64_t path_disk_usage(const char* path)
{
	struct stat st;
	if (lstat(path, &st) < 0) return 0;
	uint64_t total = (uint64_t)st.st_blocks * 512ULL;
	if (!S_ISDIR(st.st_mode)) return total;
	DIR* d = opendir(path);
	if (!d) return total;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		char child[PATH_MAX];
		if (path_join(child, sizeof(child), path, de->d_name) == 0) {
			total += path_disk_usage(child);
		}
	}
	closedir(d);
	return total;
}

void format_bytes(uint64_t bytes, char* buf, size_t size)
{
	const double kib = 1024.0;
	const double mib = 1024.0 * 1024.0;
	const double gib = 1024.0 * 1024.0 * 1024.0;
	if (bytes >= (uint64_t)gib) {
		snprintf(buf, size, "%.2f GiB", (double)bytes / gib);
	}
	else if (bytes >= (uint64_t)mib) {
		snprintf(buf, size, "%.1f MiB", (double)bytes / mib);
	}
	else if (bytes >= (uint64_t)kib) {
		snprintf(buf, size, "%.1f KiB", (double)bytes / kib);
	}
	else {
		snprintf(buf, size, "%llu B", (unsigned long long)bytes);
	}
}

int bolt_renameat2(
	int olddirfd,
	const char* oldpath,
	int newdirfd,
	const char* newpath,
	unsigned int flags
)
{
	return (int)syscall(SYS_renameat2, olddirfd, oldpath, newdirfd, newpath, flags);
}

/*
 * Atomically create or replace a symlink at linkpath -> target by staging
 * a temporary symlink in the same directory and calling renameat2().
 */
int symlink_atomic(const char* target, const char* linkpath)
{
	char tmp[PATH_MAX];
	const char* slash = strrchr(linkpath, '/');
	int n;
	if (slash) {
		int dirlen = (int)(slash - linkpath);
		if (dirlen == 0) dirlen = 1;
		n = snprintf(
			tmp,
			sizeof(tmp),
			"%.*s/.bolt-tmp-%d-%s",
			dirlen,
			linkpath,
			(int)getpid(),
			slash + 1
		);
	}
	else {
		n = snprintf(tmp, sizeof(tmp), ".bolt-tmp-%d-%s", (int)getpid(), linkpath);
	}
	if (n < 0 || (size_t)n >= sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	unlink(tmp);
	if (symlink(target, tmp) < 0) return -1;
	if (bolt_renameat2(AT_FDCWD, tmp, AT_FDCWD, linkpath, 0) < 0) {
		int saved = errno;
		unlink(tmp);
		errno = saved;
		return -1;
	}
	return 0;
}

/*
 * Inspects a symlink in bolt/bin or bolt/share/man/manN to extract the owning
 * package name when its target passes through "../current/<pkg>/...".
 * Returns:
 *   1 if symlink points to a bolt-managed package (writes pkg into owner_buf)
 *   0 if symlink exists (or non-symlink file exists) and is NOT a bolt current/<pkg> link
 *  -1 if linkpath does not exist (ENOENT) or error
 */
int read_bin_owner(const char* linkpath, char* owner_buf, size_t owner_size)
{
	struct stat st;
	if (lstat(linkpath, &st) < 0) return -1;
	if (!S_ISLNK(st.st_mode)) return 0;
	char target[PATH_MAX];
	ssize_t len = readlink(linkpath, target, sizeof(target) - 1);
	if (len < 0) return -1;
	target[len] = '\0';
	const char* needle = "/current/";
	const char* pos = strstr(target, needle);
	if (pos) {
		pos += strlen(needle);
	}
	else if (strncmp(target, "current/", 8) == 0) {
		pos = target + 8;
	}
	else {
		return 0;
	}
	const char* end = strchr(pos, '/');
	size_t pkglen = end ? (size_t)(end - pos) : strlen(pos);
	if (pkglen == 0 || pkglen >= owner_size) return 0;
	memcpy(owner_buf, pos, pkglen);
	owner_buf[pkglen] = '\0';
	return 1;
}

/*
 * Reads <root>/current/<pkg> symlink -> "../packages/<pkg>/<ver>" (or absolute
 * path for --link slots if stored inside packages/<pkg>/<ver>) and extracts <ver>.
 */
int read_current_version(const bolt_paths_t* paths, const char* pkg, char* ver_buf, size_t ver_size)
{
	char cur_link[PATH_MAX];
	if (path_join(cur_link, sizeof(cur_link), paths->current, pkg) < 0) return -1;
	char target[PATH_MAX];
	ssize_t len = readlink(cur_link, target, sizeof(target) - 1);
	if (len < 0) return -1;
	target[len] = '\0';
	while (len > 1 && target[len - 1] == '/') target[--len] = '\0';
	const char* slash = strrchr(target, '/');
	const char* ver = slash ? slash + 1 : target;
	if (!*ver || strlen(ver) >= ver_size) return -1;
	snprintf(ver_buf, ver_size, "%s", ver);
	return 0;
}

void filter_init(bin_filter_t* f)
{
	strlist_init(&f->only);
	strlist_init(&f->exclude);
	f->no_shadow = false;
}

void filter_free(bin_filter_t* f)
{
	if (!f) return;
	strlist_free(&f->only);
	strlist_free(&f->exclude);
	f->no_shadow = false;
}

bool filter_is_active(const bin_filter_t* f)
{
	if (!f) return false;
	return f->only.count > 0 || f->exclude.count > 0 || f->no_shadow;
}

static bool is_valid_glob_token(const char* s)
{
	if (!s || !*s) return false;
	for (const char* p = s; *p; p++) {
		if (*p == '/' || iscntrl((unsigned char)*p)) return false;
	}
	return true;
}

int filter_add_csv(strlist_t* list, const char* csv)
{
	if (!csv || !*csv) {
		fprintf(stderr, "bolt: empty binary filter pattern\n");
		return -1;
	}
	const char* p = csv;
	size_t added = 0;
	while (*p) {
		const char* comma = strchr(p, ',');
		size_t len = comma ? (size_t)(comma - p) : strlen(p);
		while (len > 0 && (p[0] == ' ' || p[0] == '\t')) {
			p++;
			len--;
		}
		while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
		if (len == 0 || len >= 256) {
			fprintf(stderr, "bolt: invalid binary filter pattern in '%s'\n", csv);
			return -1;
		}
		char pat[256];
		memcpy(pat, p, len);
		pat[len] = '\0';
		if (!is_valid_glob_token(pat)) {
			fprintf(stderr, "bolt: invalid binary filter pattern '%s'\n", pat);
			return -1;
		}
		if (!strlist_contains(list, pat)) {
			if (strlist_push(list, pat) < 0) return -1;
		}
		added++;
		if (!comma) break;
		p = comma + 1;
	}
	return added > 0 ? 0 : -1;
}

static int filter_file_path(const bolt_paths_t* paths, const char* pkg, char* buf, size_t size)
{
	char pkg_dir[PATH_MAX];
	if (path_join(pkg_dir, sizeof(pkg_dir), paths->packages, pkg) < 0) return -1;
	return path_join(buf, size, pkg_dir, ".bolt-filter");
}

int filter_load(const bolt_paths_t* paths, const char* pkg, bin_filter_t* out)
{
	filter_free(out);
	filter_init(out);
	char fpath[PATH_MAX];
	if (filter_file_path(paths, pkg, fpath, sizeof(fpath)) < 0) return -1;
	FILE* fp = fopen(fpath, "r");
	if (!fp) {
		if (errno == ENOENT) return 0;
		return -1;
	}
	char line[512];
	while (fgets(line, sizeof(line), fp)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '\0' || line[0] == '#') continue;
		if (strncmp(line, "only ", 5) == 0) {
			if (is_valid_glob_token(line + 5) && !strlist_contains(&out->only, line + 5)) {
				strlist_push(&out->only, line + 5);
			}
		}
		else if (strncmp(line, "exclude ", 8) == 0) {
			if (is_valid_glob_token(line + 8) && !strlist_contains(&out->exclude, line + 8)) {
				strlist_push(&out->exclude, line + 8);
			}
		}
		else if (strcmp(line, "no-shadow") == 0) {
			out->no_shadow = true;
		}
	}
	fclose(fp);
	return 0;
}

int filter_clear(const bolt_paths_t* paths, const char* pkg)
{
	char fpath[PATH_MAX];
	if (filter_file_path(paths, pkg, fpath, sizeof(fpath)) < 0) return -1;
	if (unlink(fpath) < 0 && errno != ENOENT) return -1;
	return 0;
}

int filter_save(const bolt_paths_t* paths, const char* pkg, const bin_filter_t* f)
{
	if (!filter_is_active(f)) return filter_clear(paths, pkg);
	char fpath[PATH_MAX];
	char tmp_path[PATH_MAX];
	if (filter_file_path(paths, pkg, fpath, sizeof(fpath)) < 0) return -1;
	int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp-%d", fpath, (int)getpid());
	if (n < 0 || (size_t)n >= sizeof(tmp_path)) return -1;
	FILE* fp = fopen(tmp_path, "w");
	if (!fp) return -1;
	for (size_t i = 0; i < f->only.count; i++) fprintf(fp, "only %s\n", f->only.items[i]);
	for (size_t i = 0; i < f->exclude.count; i++) fprintf(fp, "exclude %s\n", f->exclude.items[i]);
	if (f->no_shadow) fprintf(fp, "no-shadow\n");
	if (fclose(fp) != 0) {
		unlink(tmp_path);
		return -1;
	}
	if (rename(tmp_path, fpath) < 0) {
		unlink(tmp_path);
		return -1;
	}
	return 0;
}

void filter_format(const bin_filter_t* f, char* buf, size_t size)
{
	if (!size) return;
	if (!filter_is_active(f)) {
		snprintf(buf, size, "(none)");
		return;
	}
	size_t off = 0;
	buf[0] = '\0';
	if (f->only.count > 0) {
		int n = snprintf(buf + off, size - off, "only=");
		if (n > 0 && off + (size_t)n < size) off += (size_t)n;
		for (size_t i = 0; i < f->only.count && off + 1 < size; i++) {
			n = snprintf(buf + off, size - off, "%s%s", i > 0 ? "," : "", f->only.items[i]);
			if (n > 0 && off + (size_t)n < size) off += (size_t)n;
			else break;
		}
	}
	if (f->exclude.count > 0 && off + 1 < size) {
		int n = snprintf(buf + off, size - off, "%sexclude=", off > 0 ? "  " : "");
		if (n > 0 && off + (size_t)n < size) off += (size_t)n;
		for (size_t i = 0; i < f->exclude.count && off + 1 < size; i++) {
			n = snprintf(buf + off, size - off, "%s%s", i > 0 ? "," : "", f->exclude.items[i]);
			if (n > 0 && off + (size_t)n < size) off += (size_t)n;
			else break;
		}
	}
	if (f->no_shadow && off + 1 < size) {
		snprintf(buf + off, size - off, "%sno-shadow", off > 0 ? "  " : "");
	}
}

static bool matches_any_glob(const strlist_t* globs, const char* name)
{
	for (size_t i = 0; i < globs->count; i++) {
		if (fnmatch(globs->items[i], name, 0) == 0) return true;
	}
	return false;
}

static bool is_exe_shadowed(
	const bolt_paths_t* paths,
	const char* abs_bolt_bin,
	const char* pkg,
	const char* exe
)
{
	/* Never treat the package's primary namesake binary as supplementary */
	if (strcmp(exe, pkg) == 0) return false;
	/* Also skip colliding with binaries already owned by another bolt package */
	char bolt_link[PATH_MAX];
	if (path_join(bolt_link, sizeof(bolt_link), paths->bin, exe) == 0) {
		char owner[256];
		int orc = read_bin_owner(bolt_link, owner, sizeof(owner));
		if (orc == 0 || (orc == 1 && strcmp(owner, pkg) != 0)) return true;
	}
	const char* path_env = getenv("PATH");
	if (!path_env || !*path_env) return false;
	const char* p = path_env;
	while (*p) {
		const char* colon = strchr(p, ':');
		size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
		while (dlen > 1 && p[dlen - 1] == '/') dlen--;
		if (dlen > 0 && dlen < PATH_MAX) {
			char dir[PATH_MAX];
			memcpy(dir, p, dlen);
			dir[dlen] = '\0';
			bool is_self_bin = (strcmp(dir, paths->bin) == 0);
			if (!is_self_bin && abs_bolt_bin[0] != '\0') {
				char abs_dir[PATH_MAX];
				if (realpath(dir, abs_dir) && strcmp(abs_dir, abs_bolt_bin) == 0) {
					is_self_bin = true;
				}
			}
			if (!is_self_bin) {
				char cand[PATH_MAX];
				struct stat st;
				if (path_join(cand, sizeof(cand), dir, exe) == 0 && stat(cand, &st) == 0 &&
					S_ISREG(st.st_mode) && access(cand, X_OK) == 0) {
					return true;
				}
			}
		}
		if (!colon) break;
		p = colon + 1;
	}
	return false;
}

int filter_apply(
	const bolt_paths_t* paths,
	const char* pkg,
	const bin_filter_t* f,
	const strlist_t* all_exes,
	strlist_t* exposed_out,
	strlist_t* hidden_out
)
{
	char abs_bolt_bin[PATH_MAX] = {0};
	if (f && f->no_shadow) {
		if (!realpath(paths->bin, abs_bolt_bin)) abs_bolt_bin[0] = '\0';
	}
	for (size_t i = 0; i < all_exes->count; i++) {
		const char* exe = all_exes->items[i];
		bool keep = true;
		if (f) {
			if (f->only.count > 0 && !matches_any_glob(&f->only, exe)) keep = false;
			if (keep && f->exclude.count > 0 && matches_any_glob(&f->exclude, exe)) keep = false;
			if (keep && f->no_shadow && is_exe_shadowed(paths, abs_bolt_bin, pkg, exe)) {
				keep = false;
			}
		}
		if (keep) {
			if (exposed_out && strlist_push(exposed_out, exe) < 0) return -1;
		}
		else {
			if (hidden_out && strlist_push(hidden_out, exe) < 0) return -1;
		}
	}
	return 0;
}

