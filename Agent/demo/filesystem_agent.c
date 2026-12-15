#include "config.h"

#include <stdio.h>

#include "../api.h"

int main(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "Usage: %s CONFIG PROMPT MOUNTPOINT\n", argv[0]);
		return 2;
	}

	return e2_user_agent(argv[1], argv[2], argv[3],
			     "Create /hello.txt with the exact content hello.") != 0;
}
