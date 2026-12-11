/* clang-format off */
#include "bolt.h"
/* clang-format on */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
		char* p = buf;
		ssize_t rem = r;
		while (rem > 0) {
			ssize_t w = write(out_fd, p, (size_t)rem);
			if (w < 0) {
				if (errno == EINTR) continue;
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
	if (renameat2(AT_FDCWD, tmp, AT_FDCWD, linkpath, 0) < 0) {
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

