#include "config.h"

#include <stdio.h>

int main(void)
{
	unsigned int round, short_file;

	puts("p 0\nc 0\nc 1\nc 2\nw 2 0 1\nw 0 0 3\nw 1 0 2"
	     "\nw 0 3 1\nw 1 2 2\ns 0\nmap 0\nmap 1\nmap 2\nd 2");
	for (round = 1; round <= 4; round++) {
		short_file = 2 * round + 1;
		printf("p %u\nc %u\nc %u\nw %u 0 1\nw %u 0 2\n",
		       round, short_file, short_file + 1, short_file,
		       short_file + 1);
		printf("w 0 %u 1\nw 1 %u 1\ns 1\nr 0 0 4\nr 1 0 4\n",
		       round % 4, (round + 1) % 4);
		printf("r %u 0 2\nmap 0\nmap 1\nmap %u\nmap %u\nd %u\nd %u\n",
		       short_file + 1, short_file, short_file + 1,
		       short_file, short_file + 1);
	}
	return ferror(stdout);
}
