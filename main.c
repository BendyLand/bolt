/* clang-format off */
#include "bolt.h"
/* clang-format on */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage(FILE* out)
{
	fprintf(
		out,
		"bolt %s - zero-registry binary & archive package manager\n\n"
		"Usage:\n"
		"  bolt [options] <target> [-n <name>] [-v <ver>] [--link] [-o <globs>] [-x <globs>] [-S]\n"
		"  bolt [options] prefer [<pkg> [<bin>...]]\n"
		"  bolt [options] filter <pkg> [-o <globs>] [-x <globs>] [-S|--no-shadow] [--reset]\n"
		"  bolt [options] list [<pkg>] [-b|--bins|--verbose]\n"
		"  bolt [options] export [<pkg>] [-a|--all] [-j|--json]\n"
		"  bolt [options] use <pkg> <ver> [-f|--force]\n"
		"  bolt [options] rm <pkg> [<ver>]\n"
		"  bolt [options] clean [-d|--dry-run]\n"
		"  bolt [options] info <pkg>\n\n"
		"Targets:\n"
		"  <archive>     Extract archive via libarchive, strip single root dir, slot & link\n"
		"  <elf>         Validate ELF executable (reject bare .so), chmod 0755, slot & link\n"
		"  <script>      Validate #! interpreter header, chmod 0755, slot & link\n"
		"  <directory>   Copy (or symlink with --link) directory into a version slot\n\n"
		"Options:\n"
		"  -n, --name <name>     Override inferred package name\n"
		"  -v, --version-tag <v> Override inferred package version\n"
		"  -l, --link            Symlink local build directory/binary instead of copying\n"
		"  -o, --only <globs>    Only expose binaries matching comma-separated globs (e.g. 'swift*')\n"
		"  -x, --exclude <globs> Hide binaries matching comma-separated globs (e.g. 'clang*,*lld*,llvm-*')\n"
		"  -S, --no-shadow       Skip supplementary binaries that already exist elsewhere on $PATH\n"
		"      --reset           Clear package binary filters and expose all package executables\n"
		"  -f, --force           Overwrite existing version slot or claim colliding default aliases\n"
		"  -b, --bins            Include exposed binaries in 'bolt list' (alias: --verbose)\n"
		"  -a, --all             Include inactive installed versions in 'bolt export'\n"
		"  -j, --json            Output structured JSON in 'bolt export'\n"
		"  -d, --dry-run         Preview items and space reclaimable by 'bolt clean'\n"
		"  -r, --root <dir>      Override bolt root (default: $BOLT_ROOT or ~/.local/share/bolt)\n"
		"  -h, --help            Show this help message\n"
		"  -V, --version         Show bolt version\n",
		BOLT_VERSION
	);
}

static bool is_reserved_subcommand(const char* arg)
{
	return strcmp(arg, "list") == 0 || strcmp(arg, "export") == 0 || strcmp(arg, "filter") == 0 ||
		strcmp(arg, "prefer") == 0 || strcmp(arg, "use") == 0 || strcmp(arg, "rm") == 0         ||
		strcmp(arg, "clean") == 0 || strcmp(arg, "prune") == 0 || strcmp(arg, "info") == 0      ||
		strcmp(arg, "help") == 0 || strcmp(arg, "version") == 0;
}

/*
 * Fast stat() + '/' routing check from idea.md:
 * 1. If candidate contains '/' (e.g. ./list or ~/Downloads/foo.tar.gz), it is
 *    unambiguously a filesystem target.
 * 2. Otherwise, if it does not collide with a reserved subcommand and stat()
 *    succeeds on disk, treat it directly as an install target.
 */
static bool should_route_as_target(const char* arg)
{
	if (strchr(arg, '/') != NULL) return true;
	if (is_reserved_subcommand(arg)) return false;
	struct stat st;
	return stat(arg, &st) == 0;
}

int main(int argc, char** argv)
{
	if (argc < 2) {
		print_usage(stderr);
		return 1;
	}
	const char* root_override = NULL;
	install_opts_t opts = {0};
	export_opts_t exp_opts = {0};
	bool list_bins = false;
	bool dry_run = false;
	strlist_t pos;
	filter_init(&opts.filter);
	strlist_init(&pos);
	int exit_code = 1;
	/* Collect positional arguments while parsing flags in any position */
	for (int i = 1; i < argc; i++) {
		const char* a = argv[i];
		if (strcmp(a, "--") == 0) {
			for (int j = i + 1; j < argc; j++) {
				if (strlist_push(&pos, argv[j]) < 0) goto done;
			}
			break;
		}
		if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			print_usage(stdout);
			exit_code = 0;
			goto done;
		}
		if (strcmp(a, "-V") == 0 || strcmp(a, "--version") == 0) {
			printf("bolt %s\n", BOLT_VERSION);
			exit_code = 0;
			goto done;
		}
		if (strcmp(a, "-r") == 0 || strcmp(a, "--root") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "bolt: %s requires a directory argument\n", a);
				goto done;
			}
			root_override = argv[++i];
			opts.root_override = root_override;
			continue;
		}
		if (strcmp(a, "-n") == 0 || strcmp(a, "--name") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "bolt: %s requires a name argument\n", a);
				goto done;
			}
			opts.name_override = argv[++i];
			continue;
		}
		if (strcmp(a, "-v") == 0 || strcmp(a, "--version-tag") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "bolt: %s requires a version argument\n", a);
				goto done;
			}
			opts.ver_override = argv[++i];
			continue;
		}
		if (strcmp(a, "-o") == 0 || strcmp(a, "--only") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "bolt: %s requires a glob pattern argument\n", a);
				goto done;
			}
			if (filter_add_csv(&opts.filter.only, argv[++i]) < 0) goto done;
			opts.has_filter_opts = true;
			continue;
		}
		if (strcmp(a, "-x") == 0 || strcmp(a, "--exclude") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "bolt: %s requires a glob pattern argument\n", a);
				goto done;
			}
			if (filter_add_csv(&opts.filter.exclude, argv[++i]) < 0) goto done;
			opts.has_filter_opts = true;
			continue;
		}
		if (strcmp(a, "-S") == 0 || strcmp(a, "--no-shadow") == 0) {
			opts.filter.no_shadow = true;
			opts.has_filter_opts = true;
			continue;
		}
		if (strcmp(a, "--reset") == 0) {
			opts.reset_filter = true;
			continue;
		}
		if (strcmp(a, "-l") == 0 || strcmp(a, "--link") == 0) {
			opts.link_mode = true;
			continue;
		}
		if (strcmp(a, "-f") == 0 || strcmp(a, "--force") == 0) {
			opts.force = true;
			continue;
		}
		if (strcmp(a, "-b") == 0 || strcmp(a, "--bins") == 0 || strcmp(a, "--verbose") == 0) {
			list_bins = true;
			continue;
		}
		if (strcmp(a, "-a") == 0 || strcmp(a, "--all") == 0) {
			exp_opts.all_versions = true;
			continue;
		}
		if (strcmp(a, "-j") == 0 || strcmp(a, "--json") == 0) {
			exp_opts.json = true;
			continue;
		}
		if (strcmp(a, "-d") == 0 || strcmp(a, "--dry-run") == 0) {
			dry_run = true;
			continue;
		}
		if (a[0] == '-' && a[1] != '\0') {
			fprintf(stderr, "bolt: unknown option '%s'\n", a);
			goto done;
		}
		if (strlist_push(&pos, a) < 0) goto done;
	}
	if (pos.count == 0) {
		print_usage(stderr);
		goto done;
	}
	if (opts.reset_filter && opts.has_filter_opts) {
		fprintf(stderr, "bolt: --reset cannot be combined with --only, --exclude, or --no-shadow\n");
		goto done;
	}
	bolt_paths_t paths;
	if (bolt_init_paths(&paths, root_override) < 0) {
		fprintf(stderr, "bolt: failed to initialize root paths\n");
		goto done;
	}
	const char* first = pos.items[0];
	bool is_target = should_route_as_target(first);
	if (list_bins && (is_target || strcmp(first, "list") != 0)) {
		fprintf(stderr, "bolt: -b/--bins/--verbose is only supported with 'bolt list'\n");
		goto done;
	}
	if ((exp_opts.all_versions || exp_opts.json) && (is_target || strcmp(first, "export") != 0)) {
		fprintf(stderr, "bolt: --all and --json are only supported with 'bolt export'\n");
		goto done;
	}
	if (dry_run && (is_target || (strcmp(first, "clean") != 0 && strcmp(first, "prune") != 0))) {
		fprintf(stderr, "bolt: --dry-run is only supported with 'bolt clean'\n");
		goto done;
	}
	if ((opts.has_filter_opts || opts.reset_filter) && !is_target &&
		strcmp(first, "filter") != 0 && strcmp(first, "use") != 0) {
		fprintf(
			stderr,
			"bolt: --only, --exclude, --no-shadow, and --reset are only supported when installing, 'bolt filter', or 'bolt use'\n"
		);
		goto done;
	}
	/* 1. Target ingestion route */
	if (is_target) {
		if (pos.count > 1) {
			fprintf(stderr, "bolt: unexpected extra argument '%s'\n", pos.items[1]);
			goto done;
		}
		exit_code = bolt_install(&paths, first, &opts) == 0 ? 0 : 1;
		goto done;
	}
	/* 2. Management subcommands */
	if (strcmp(first, "help") == 0) {
		print_usage(stdout);
		exit_code = 0;
		goto done;
	}
	if (strcmp(first, "version") == 0) {
		printf("bolt %s\n", BOLT_VERSION);
		exit_code = 0;
		goto done;
	}
	if (strcmp(first, "list") == 0) {
		if (pos.count > 2) {
			fprintf(stderr, "usage: bolt list [<pkg>] [-b|--bins|--verbose]\n");
			goto done;
		}
		exit_code = cmd_list(&paths, pos.count == 2 ? pos.items[1] : NULL, list_bins) == 0 ? 0 : 1;
		goto done;
	}
	if (strcmp(first, "export") == 0) {
		if (pos.count > 2) {
			fprintf(stderr, "usage: bolt export [<pkg>] [--all] [--json]\n");
			goto done;
		}
		exit_code = cmd_export(&paths, pos.count == 2 ? pos.items[1] : NULL, &exp_opts) == 0 ? 0 : 1;
		goto done;
	}
	if (strcmp(first, "prefer") == 0) {
		if (pos.count == 1) {
			exit_code = cmd_prefer(&paths, NULL, NULL, opts.force) == 0 ? 0 : 1;
			goto done;
		}
		strlist_t pbins;
		strlist_init(&pbins);
		for (size_t i = 2; i < pos.count; i++) strlist_push(&pbins, pos.items[i]);
		exit_code = cmd_prefer(&paths, pos.items[1], pbins.count > 0 ? &pbins : NULL, opts.force) == 0 ? 0 : 1;
		strlist_free(&pbins);
		goto done;
	}
	if (strcmp(first, "filter") == 0) {
		if (pos.count != 2) {
			fprintf(
				stderr,
				"usage: bolt filter <pkg> [--only <globs>] [--exclude <globs>] [--no-shadow] [--reset]\n"
			);
			goto done;
		}
		exit_code = cmd_filter(&paths, pos.items[1], &opts) == 0 ? 0 : 1;
		goto done;
	}
	if (strcmp(first, "info") == 0) {
		if (pos.count != 2) {
			fprintf(stderr, "usage: bolt info <pkg>\n");
			goto done;
		}
		exit_code = cmd_info(&paths, pos.items[1]) == 0 ? 0 : 1;
		goto done;
	}
	if (strcmp(first, "use") == 0) {
		if (pos.count != 3) {
			fprintf(stderr, "usage: bolt use <pkg> <ver> [--force]\n");
			goto done;
		}
		exit_code = cmd_use(&paths, pos.items[1], pos.items[2], &opts) == 0 ? 0 : 1;
		goto done;
	}
	if (strcmp(first, "rm") == 0) {
		if (pos.count < 2 || pos.count > 3) {
			fprintf(stderr, "usage: bolt rm <pkg> [<ver>]\n");
			goto done;
		}
		exit_code = cmd_rm(&paths, pos.items[1], pos.count == 3 ? pos.items[2] : NULL) == 0 ? 0 : 1;
		goto done;
	}
	if (strcmp(first, "clean") == 0 || strcmp(first, "prune") == 0) {
		if (pos.count != 1) {
			fprintf(stderr, "usage: bolt clean [--dry-run]\n");
			goto done;
		}
		exit_code = cmd_clean(&paths, dry_run) == 0 ? 0 : 1;
		goto done;
	}
	fprintf(stderr, "bolt: target not found or unknown command '%s'\n", first);
done:
	strlist_free(&pos);
	filter_free(&opts.filter);
	return exit_code;
}
