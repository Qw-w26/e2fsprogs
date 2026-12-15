#include "config.h"

#include <stdio.h>

#include "api.h"

int main(int argc, char **argv)
{
	if (argc != 5) {
		fprintf(stderr, "Usage: %s CONFIG PROMPT MOUNTPOINT INTENT\n", argv[0]);
		return 2;
	}
	if (e2_user_agent(argv[1], argv[2], argv[3], argv[4])) {
		fprintf(stderr, "File operation failed.\n");
		return 1;
	}
	return 0;
}
