#ifndef BOLT_H
#define BOLT_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#define BOLT_VERSION "0.1.5"

typedef enum
{
	TARGET_UNKNOWN = 0,
	TARGET_DIR,
	TARGET_ELF,
	TARGET_SCRIPT,
	TARGET_ARCHIVE,
} target_kind_t;

typedef struct
{
	char** items;
	size_t count;
	size_t cap;
} strlist_t;

typedef struct
{
	char root[PATH_MAX];     /* e.g. ~/.local/share/bolt */
	char bin[PATH_MAX];      /* <root>/bin */
	char share[PATH_MAX];    /* <root>/share */
	char man[PATH_MAX];      /* <root>/share/man */
	char current[PATH_MAX];  /* <root>/current */
	char packages[PATH_MAX]; /* <root>/packages */
} bolt_paths_t;

typedef struct
{
	strlist_t only;
	strlist_t exclude;
	bool no_shadow;
} bin_filter_t;

typedef struct
{
	const char* root_override;
	const char* name_override;
	const char* ver_override;
	bool link_mode;
	bool force;
	bin_filter_t filter;
	bool has_filter_opts;
	bool reset_filter;
} install_opts_t;

typedef struct
{
	bool all_versions;
	bool json;
} export_opts_t;

/* util.c */
void strlist_init(strlist_t* list);
void strlist_free(strlist_t* list);
int strlist_push(strlist_t* list, const char* s);
bool strlist_contains(const strlist_t* list, const char* s);
void strlist_sort(strlist_t* list);
int path_join(char* buf, size_t size, const char* a, const char* b);
int bolt_init_paths(bolt_paths_t* paths, const char* root_override);
int bolt_ensure_dirs(const bolt_paths_t* paths);
int mkdir_p(const char* path, mode_t mode);
int rm_rf(const char* path);
int copy_file(const char* src, const char* dst, mode_t mode);
int copy_tree(const char* src, const char* dst);
uint64_t path_disk_usage(const char* path);
void format_bytes(uint64_t bytes, char* buf, size_t size);
void bolt_sigguard_begin(void);
int bolt_sigguard_end(void);
bool bolt_interrupted(void);
int symlink_atomic(const char* target, const char* linkpath);
int bolt_renameat2(int olddirfd, const char* oldpath, int newdirfd, const char* newpath, unsigned int flags);
int read_bin_owner(const char* linkpath, char* owner_buf, size_t owner_size);
int read_current_version(
	const bolt_paths_t* paths,
	const char* pkg,
	char* ver_buf,
	size_t ver_size
);
void filter_init(bin_filter_t* f);
void filter_free(bin_filter_t* f);
bool filter_is_active(const bin_filter_t* f);
int filter_add_csv(strlist_t* list, const char* csv);
int filter_load(const bolt_paths_t* paths, const char* pkg, bin_filter_t* out);
int filter_save(const bolt_paths_t* paths, const char* pkg, const bin_filter_t* f);
int filter_clear(const bolt_paths_t* paths, const char* pkg);
void filter_format(const bin_filter_t* f, char* buf, size_t size);
int filter_apply(
	const bolt_paths_t* paths,
	const char* pkg,
	const bin_filter_t* f,
	const strlist_t* all_exes,
	strlist_t* exposed_out,
	strlist_t* hidden_out
);
/* detect.c */
int classify_target(const char* path, const struct stat* st, target_kind_t* out_kind);
bool is_installable_executable(const char* path);
int infer_name_version(
	const char* target_path,
	const struct stat* st,
	target_kind_t kind,
	char* name_buf,
	size_t name_size,
	char* ver_buf,
	size_t ver_size
);
bool is_valid_token(const char* s);
const char* target_kind_str(target_kind_t kind);
/* ingest.c */
int bolt_install(const bolt_paths_t* paths, const char* target, const install_opts_t* opts);
int discover_package_assets(
	const char* pkg_ver_dir,
	bool* has_bin_dir,
	strlist_t* exes,
	strlist_t* manpages
);
int wire_package_links(const bolt_paths_t* paths, const char* pkg, const char* ver, bool force);
int unwire_package_links(const bolt_paths_t* paths, const char* pkg);
int reconcile_all_links(
	const bolt_paths_t* paths,
	const char* prefer_pkg,
	const strlist_t* prefer_bins,
	bool force
);
void collect_pkg_bin_links(
	const bolt_paths_t* paths,
	const char* pkg,
	strlist_t* direct_out,
	strlist_t* alias_out
);
int cmd_list(const bolt_paths_t* paths, const char* filter_pkg, bool show_bins);
int cmd_export(const bolt_paths_t* paths, const char* filter_pkg, const export_opts_t* opts);
int cmd_info(const bolt_paths_t* paths, const char* pkg);
int cmd_prefer(const bolt_paths_t* paths, const char* pkg, const strlist_t* bins, bool force);
int cmd_use(
	const bolt_paths_t* paths,
	const char* pkg,
	const char* ver,
	const install_opts_t* opts
);
int cmd_filter(const bolt_paths_t* paths, const char* pkg, const install_opts_t* opts);
int cmd_rm(const bolt_paths_t* paths, const char* pkg, const char* ver);
int cmd_clean(const bolt_paths_t* paths, bool dry_run);

#endif /* BOLT_H */

