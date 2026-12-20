#include "config.h"

#ifdef HAVE_INTTYPES_H
#include <inttypes.h>
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FACTORS 5
#define MAX_SAMPLES 4096

static const char *const columns[] = {
	"file.size", "num.files", "layoutnumber", "chunk.order", "num.chunks"
};

static void print_row(int row, const double *values)
{
	int i;

	printf("%d", row);
	for (i = 0; i < FACTORS; i++)
		printf(",%.17g", values[i]);
	putchar('\n');
}

static uint32_t random32(uint32_t *state)
{
	*state = *state * UINT32_C(1664525) + UINT32_C(1013904223);
	return *state;
}

static void lhs(int count, uint32_t seed)
{
	double design[MAX_SAMPLES][FACTORS];
	int i, j, k;
	double value;

	for (j = 0; j < FACTORS; j++) {
		for (i = 0; i < count; i++)
			design[i][j] = (i + 0.5) / count;
		for (i = count - 1; i > 0; i--) {
			k = random32(&seed) >> 8;
			k %= i + 1;
			value = design[k][j];
			design[k][j] = design[i][j];
			design[i][j] = value;
		}
	}
	for (i = 0; i < count; i++)
		print_row(i, design[i]);
}

static int import_design(const char *path)
{
	FILE *file = fopen(path, "r");
	char *line = NULL, *field, *next, *end;
	size_t capacity = 0;
	int positions[FACTORS], width = 0, row = 0, status = 1;
	int i, j;
	double values[FACTORS], value;

	if (!file) {
		perror(path);
		return 1;
	}
	for (i = 0; i < FACTORS; i++)
		positions[i] = -1;
	if (getline(&line, &capacity, file) < 0)
		goto out;
	for (field = strtok_r(line, " \t\r\n", &next); field;
	     field = strtok_r(NULL, " \t\r\n", &next), width++) {
		for (j = 0; j < FACTORS; j++) {
			if (strcmp(field, columns[j]) == 0)
				positions[j] = width;
		}
	}
	for (j = 0; j < FACTORS; j++)
		if (positions[j] < 0)
			goto out;
	while (getline(&line, &capacity, file) >= 0) {
		i = 0;
		for (field = strtok_r(line, " \t\r\n", &next); field;
		     field = strtok_r(NULL, " \t\r\n", &next), i++) {
			value = strtod(field, &end);
			if (end == field || *end || !isfinite(value) ||
			    value < 0 || value > 1)
				goto out;
			for (j = 0; j < FACTORS; j++)
				if (positions[j] == i)
					values[j] = value;
		}
		if (!i)
			continue;
		if (i != width)
			goto out;
		print_row(row++, values);
	}
	status = ferror(file) || !row;
out:
	if (status)
		fprintf(stderr, "%s: invalid Chopper design near row %d\n",
			path, row + 1);
	free(line);
	fclose(file);
	return status;
}

int main(int argc, char **argv)
{
	char *end;
	long count;
	uintmax_t seed;

	puts("case,file_size,file_count,free_layout,write_order,growth");
	if (argc == 3 && strcmp(argv[1], "import") == 0)
		return import_design(argv[2]);
	if (argc == 4 && strcmp(argv[1], "lhs") == 0) {
		count = strtol(argv[2], &end, 10);
		if (!*end && count >= 1 && count <= MAX_SAMPLES) {
			seed = strtoumax(argv[3], &end, 10);
			if (*argv[3] && !*end && seed <= UINT32_MAX) {
				lhs(count, seed);
				return ferror(stdout) != 0;
			}
		}
	}
	fprintf(stderr, "Usage: %s lhs COUNT SEED | import DESIGN\n", argv[0]);
	return 1;
}
