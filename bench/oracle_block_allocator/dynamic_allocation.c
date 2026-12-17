#include "config.h"

#include <stdio.h>

int main(void)
{
	puts("p 0\nc 0\nw 0 0 1\nc 1\nw 1 0 1\ns 1\nr 0 0 1"
	     "\nmap 0\nmap 1\nd 0\nd 1");
	puts("p 1\nc 2\nc 3\nb 2\nw 2 0 4\nw 3 0 3\ns 2"
	     "\nr 2 0 4\nr 3 0 3\nmap 2\nmap 3\nd 2\nd 3");
	puts("p 2\nc 4\nc 5\nc 6\nb 3\nw 4 2 2\nw 5 2 2\nw 6 2 2"
	     "\nb 3\nw 4 0 2\nw 5 0 2\nw 6 0 2\ns 4\ns 5\ns 6"
	     "\nr 4 0 4\nr 5 0 4\nr 6 0 4\nmap 4\nmap 5\nmap 6"
	     "\nd 4\nd 5\nd 6");
	puts("p 3\nc 7\nw 7 0 3\nc 8\nw 8 0 1\nw 7 3 1\ns 7"
	     "\nr 7 0 4\nmap 7\nmap 8");
	return ferror(stdout);
}
