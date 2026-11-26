// SPDX-License-Identifier: GPL-2.0
/* Read or replace /chosen/bootargs in a staged Cadenza DTB. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libfdt.h>
#include "util.h"

static char *read_dtb(const char *path)
{
	FILE *file = fopen(path, "rb");
	char *data = NULL;
	long size;

	if (!file)
		return NULL;
	if (fseek(file, 0, SEEK_END))
		goto out;
	size = ftell(file);
	if (size < (long)sizeof(struct fdt_header) || size > INT_MAX)
		goto out;
	rewind(file);
	data = xmalloc(size);
	if (fread(data, 1, size, file) != (size_t)size ||
	    fdt_check_header(data) || fdt_totalsize(data) != size) {
		free(data);
		data = NULL;
	}
out:
	fclose(file);
	return data;
}

static int replace_bootargs(const void *input, const char *output, const char *args)
{
	size_t size = fdt_totalsize(input) + strlen(args) + 1;
	void *blob;
	int node, ret;

	if (size > INT_MAX)
		return -FDT_ERR_NOSPACE;
	blob = xmalloc(size);
	ret = fdt_open_into(input, blob, size);
	if (ret)
		goto out;
	node = fdt_path_offset(blob, "/chosen");
	ret = node < 0 ? node : fdt_setprop_string(blob, node, "bootargs", args);
	if (!ret)
		ret = fdt_pack(blob);
	if (!ret && utilfdt_write(output, blob))
		ret = -FDT_ERR_BADSTATE;
out:
	free(blob);
	return ret;
}

int main(int argc, char **argv)
{
	char *input;
	const char *args;
	int node, len, ret;

	if (argc != 2 && argc != 4) {
		fprintf(stderr, "Usage: %s input.dtb [output.dtb bootargs]\n", argv[0]);
		return EXIT_FAILURE;
	}

	input = read_dtb(argv[1]);
	if (!input) {
		fprintf(stderr, "Cadenza DTB bootargs: invalid input %s\n", argv[1]);
		return EXIT_FAILURE;
	}
	if (argc == 4) {
		ret = replace_bootargs(input, argv[2], argv[3]);
		goto out;
	}

	node = fdt_path_offset(input, "/chosen");
	ret = node;
	if (node < 0)
		goto out;
	args = fdt_getprop(input, node, "bootargs", &len);
	ret = -FDT_ERR_BADVALUE;
	if (!args || len < 1 || memchr(args, '\0', len) != args + len - 1)
		goto out;
	ret = puts(args) == EOF ? -FDT_ERR_BADSTATE : 0;
out:
	if (ret)
		fprintf(stderr, "Cadenza DTB bootargs: %s\n", fdt_strerror(ret));
	free(input);
	return ret ? EXIT_FAILURE : EXIT_SUCCESS;
}
