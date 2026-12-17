#include "config.h"

#include <stdio.h>

int main(void)
{
	unsigned int round, survivor = 0, replacement, temporary, size;

	puts("c 0\nw 0 0 2");
	for (round = 0; round < 4; round++) {
		replacement = 1 + 2 * round;
		temporary = replacement + 1;
		size = 3 + round % 2;
		printf("p %u\nc %u\nw %u 0 1\nc %u\nw %u 0 %u\n",
		       round, temporary, temporary, replacement, replacement,
		       size - 1);
		printf("w %u 0 1\nw %u %u 1\ns %u\n", survivor,
		       replacement, size - 1, replacement);
		printf("r %u 0 %u\nmap %u\nmap %u\nmap %u\n",
		       replacement, size, survivor, temporary, replacement);
		printf("d %u\nd %u\n", survivor, temporary);
		survivor = replacement;
	}
	return ferror(stdout);
}
