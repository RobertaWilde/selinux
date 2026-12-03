/*
 * Module dependency ordering for CIL input files.
 *
 * CIL itself resolves declarations globally, but policy module sets are often
 * assembled by tools that load modules one at a time.  Those tools need to
 * know which module provides an interface before a dependent module is
 * loaded.  This file extracts that information from the existing CIL syntax
 * without adding a new module header:
 *
 *   - a top-level (block NAME ...) names the module interface namespace
 *   - (call NAME.symbol ...), (in NAME ...), (blockinherit NAME ...), and
 *     other qualified NAME.symbol references depend on the module providing
 *     NAME
 *
 * Dependencies are ordered with a stable Kahn topological sort.  A cycle is
 * reported as the complete module path, not just as a generic failure.
 */

#include <stdlib.h>
#include <string.h>

#ifdef ANDROID
#include <cil/cil.h>
#else
#include <sepol/cil/cil.h>
#endif

#include "cil_log.h"
#include "cil_mem.h"

struct module_info {
	const char *path;
	char *name;
	char **blocks;
	size_t num_blocks;
	char **refs;
	size_t num_refs;
	unsigned char *deps;
	size_t num_deps;
};

static char *module_basename(const char *path)
{
	char *copy;
	char *base;
	char *sep;
	char *slash;
	char *name;
	int from_parent = 0;

	if (path == NULL) {
		return cil_strdup("module");
	}

	copy = cil_strdup(path);
	base = strrchr(copy, '/');
	base = base ? base + 1 : copy;

	/*
	 * Module stores name the CIL cache file "cil" and the module itself
	 * is the parent directory.  Use that directory for diagnostics.
	 */
	if (strcmp(base, "cil") == 0 || strcmp(base, "hll") == 0) {
		slash = strrchr(copy, '/');
		if (slash != NULL) {
			*slash = '\0';
			slash = strrchr(copy, '/');
			base = slash ? slash + 1 : copy;
			from_parent = 1;
		}
	}

	if (!from_parent) {
		sep = strrchr(base, '.');
		if (sep != NULL && sep != base) {
			*sep = '\0';
		}
	}

	name = cil_strdup(base[0] != '\0' ? base : "module");
	free(copy);
	return name;
}

static void add_string(char ***strings, size_t *num_strings, const char *value,
		       size_t len)
{
	char **tmp;
	char *copy;
	size_t i;

	for (i = 0; i < *num_strings; i++) {
		if (strlen((*strings)[i]) == len &&
		    memcmp((*strings)[i], value, len) == 0) {
			return;
		}
	}

	copy = cil_malloc(len + 1);
	memcpy(copy, value, len);
	copy[len] = '\0';

	tmp = cil_reallocarray(*strings, *num_strings + 1, sizeof(**strings));
	tmp[*num_strings] = copy;
	*strings = tmp;
	(*num_strings)++;
}

static int is_token_boundary(char c)
{
	return c == '\0' || c == '(' || c == ')' || c == ';' || c == '"' ||
	       c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int token_equals(const char *token, size_t len, const char *value)
{
	size_t value_len = strlen(value);

	return len == value_len && memcmp(token, value, len) == 0;
}

static void add_reference(struct module_info *module, const char *token,
			  size_t len)
{
	size_t start = 0;
	size_t end;

	while (start < len && token[start] == '.') {
		start++;
	}
	if (start == len) {
		return;
	}

	end = start;
	while (end < len && token[end] != '.') {
		end++;
	}
	if (end == start) {
		return;
	}

	add_string(&module->refs, &module->num_refs, token + start, end - start);
}

static int scan_module_data(struct module_info *module, const char *data,
			    size_t size)
{
	size_t i = 0;
	int depth = 0;
	int expect_block = 0;
	int expect_ref = 0;

	while (i < size) {
		char c = data[i];
		size_t start;
		size_t len;

		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
			i++;
			continue;
		}
		if (c == ';') {
			while (i < size && data[i] != '\n') {
				i++;
			}
			continue;
		}
		if (c == '"') {
			i++;
			while (i < size) {
				if (data[i] == '\\' && i + 1 < size) {
					i += 2;
					continue;
				}
				if (data[i] == '"') {
					i++;
					break;
				}
				i++;
			}
			continue;
		}
		if (c == '(') {
			depth++;
			i++;
			continue;
		}
		if (c == ')') {
			if (depth > 0) {
				depth--;
			}
			i++;
			continue;
		}

		start = i;
		while (i < size && !is_token_boundary(data[i])) {
			i++;
		}
		len = i - start;
		if (len == 0) {
			i++;
			continue;
		}

		if (expect_block) {
			add_string(&module->blocks, &module->num_blocks,
				   data + start, len);
			expect_block = 0;
			continue;
		}
		if (expect_ref) {
			add_reference(module, data + start, len);
			expect_ref = 0;
			continue;
		}
		if (depth == 1 && token_equals(data + start, len, "block")) {
			expect_block = 1;
			continue;
		}
		if (token_equals(data + start, len, "in") ||
		    token_equals(data + start, len, "blockinherit") ||
		    token_equals(data + start, len, "call")) {
			expect_ref = 1;
			continue;
		}
		if (memchr(data + start, '.', len) != NULL) {
			add_reference(module, data + start, len);
		}
	}

	return SEPOL_OK;
}

static int same_component(const char *value, const char *component)
{
	size_t len = strlen(value);

	return strncmp(value, component, len) == 0 && component[len] == '\0';
}

static int find_module_for_ref(const struct module_info *modules,
			       size_t num_modules, const char *ref)
{
	size_t i, j;

	/* Top-level block names are the canonical module interface names. */
	for (i = 0; i < num_modules; i++) {
		for (j = 0; j < modules[i].num_blocks; j++) {
			if (same_component(ref, modules[i].blocks[j])) {
				return (int)i;
			}
		}
	}

	/* Also accept a module file name when a module defines no block. */
	for (i = 0; i < num_modules; i++) {
		if (same_component(ref, modules[i].name)) {
			return (int)i;
		}
	}

	return -1;
}

static void add_dependency(struct module_info *modules, size_t from, size_t to)
{
	if (from == to || modules[from].deps[to]) {
		return;
	}

	modules[from].deps[to] = 1;
	modules[from].num_deps++;
}

static int build_dependencies(struct module_info *modules, size_t num_modules)
{
	size_t i, j;

	for (i = 0; i < num_modules; i++) {
		modules[i].deps = cil_calloc(num_modules, sizeof(unsigned char));
	}

	for (i = 0; i < num_modules; i++) {
		for (j = 0; j < modules[i].num_refs; j++) {
			int target = find_module_for_ref(modules, num_modules,
							 modules[i].refs[j]);
			if (target >= 0) {
				add_dependency(modules, i,
					       (size_t)target);
			}
		}
	}

	return SEPOL_OK;
}

static int find_cycle(size_t node, const struct module_info *modules,
		      size_t num_modules, unsigned char *color, size_t *stack,
		      size_t *stack_len, size_t *cycle_start, size_t *cycle_len,
		      size_t *positions)
{
	size_t i;

	color[node] = 1;
	positions[node] = *stack_len;
	stack[(*stack_len)++] = node;

	for (i = 0; i < num_modules; i++) {
		if (!modules[node].deps[i]) {
			continue;
		}
		if (color[i] == 0) {
			if (find_cycle(i, modules, num_modules, color, stack,
				       stack_len, cycle_start, cycle_len,
				       positions)) {
				return 1;
			}
		} else if (color[i] == 1) {
			*cycle_start = positions[i];
			*cycle_len = *stack_len - positions[i];
			return 1;
		}
	}

	color[node] = 2;
	(*stack_len)--;
	return 0;
}

static void report_cycle(const struct module_info *modules, size_t cycle_start,
			 size_t cycle_len, size_t *stack)
{
	char *path = NULL;
	char *files = NULL;
	size_t i;

	for (i = 0; i < cycle_len; i++) {
		size_t idx = stack[cycle_start + i];
		char *next_path;
		char *next_files;
		const char *separator = i == 0 ? "" : " -> ";

		cil_asprintf(&next_path, "%s%s%s", path ? path : "", separator,
			     modules[idx].name);
		cil_asprintf(&next_files, "%s%s%s", files ? files : "", separator,
			     modules[idx].path);
		free(path);
		free(files);
		path = next_path;
		files = next_files;
	}
	{
		size_t idx = stack[cycle_start];
		char *next_path;
		char *next_files;

		cil_asprintf(&next_path, "%s -> %s", path, modules[idx].name);
		cil_asprintf(&next_files, "%s -> %s", files, modules[idx].path);
		free(path);
		free(files);
		path = next_path;
		files = next_files;
	}

	cil_log(CIL_ERR,
		"Circular module dependency detected (cycle): %s (module files: %s)\n",
		path, files);
	free(path);
	free(files);
}

static void destroy_module(struct module_info *module)
{
	size_t i;

	for (i = 0; i < module->num_blocks; i++) {
		free(module->blocks[i]);
	}
	free(module->blocks);
	for (i = 0; i < module->num_refs; i++) {
		free(module->refs[i]);
	}
	free(module->refs);
	free(module->deps);
	free(module->name);
}

int cil_module_sort(const struct cil_module_input *modules, size_t num_modules,
		    size_t **order)
{
	struct module_info *infos = NULL;
	unsigned char *done = NULL;
	size_t *in_degree = NULL;
	size_t *sorted = NULL;
	size_t i, j;
	int rc = SEPOL_ERR;

	if (order == NULL) {
		return SEPOL_ERR;
	}
	*order = NULL;
	if (num_modules == 0) {
		return SEPOL_OK;
	}
	if (modules == NULL) {
		return SEPOL_ERR;
	}

	infos = cil_calloc(num_modules, sizeof(*infos));
	for (i = 0; i < num_modules; i++) {
		infos[i].path = modules[i].name ? modules[i].name : "module";
		infos[i].name = module_basename(modules[i].name);
		if (scan_module_data(&infos[i], modules[i].data,
				     modules[i].size) != SEPOL_OK) {
			goto cleanup;
		}
	}

	build_dependencies(infos, num_modules);

	done = cil_calloc(num_modules, sizeof(*done));
	in_degree = cil_calloc(num_modules, sizeof(*in_degree));
	sorted = cil_calloc(num_modules, sizeof(*sorted));

	for (i = 0; i < num_modules; i++) {
		in_degree[i] = infos[i].num_deps;
	}

	for (i = 0; i < num_modules; i++) {
		size_t pick = num_modules;

		for (j = 0; j < num_modules; j++) {
			if (!done[j] && in_degree[j] == 0) {
				pick = j;
				break;
			}
		}

		if (pick == num_modules) {
			unsigned char *color =
				cil_calloc(num_modules, sizeof(*color));
			size_t *positions =
				cil_calloc(num_modules, sizeof(*positions));
			size_t *stack = cil_calloc(num_modules, sizeof(*stack));
			size_t stack_len = 0;
			size_t cycle_start = 0;
			size_t cycle_len = 0;

			for (j = 0; j < num_modules; j++) {
				if (!done[j] && color[j] == 0 &&
				    find_cycle(j, infos, num_modules, color,
					       stack, &stack_len, &cycle_start,
					       &cycle_len, positions)) {
					report_cycle(infos, cycle_start,
						     cycle_len, stack);
					break;
				}
			}

			free(color);
			free(positions);
			free(stack);
			goto cleanup;
		}

		sorted[i] = pick;
		done[pick] = 1;
		for (j = 0; j < num_modules; j++) {
			if (!done[j] && infos[j].deps[pick]) {
				in_degree[j]--;
			}
		}
	}

	*order = sorted;
	sorted = NULL;
	rc = SEPOL_OK;

cleanup:
	free(done);
	free(in_degree);
	free(sorted);
	for (i = 0; i < num_modules; i++) {
		destroy_module(&infos[i]);
	}
	free(infos);
	return rc;
}
