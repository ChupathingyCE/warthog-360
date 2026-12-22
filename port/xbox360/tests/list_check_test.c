/*
The game list's fetch, after HTTPS did not give the list: a server whose key
or name was refused ends the fetch with its own error, and the plain list is
asked only for a server that was not reached (game_list_parse.c's
game_list_after_https, which x360_online.c asks).
*/

#include <stdio.h>
#include <string.h>

#include "x360_game_list.h"

int main(void)
{
	int failures = 0;

	failures += game_list_after_https(1) != GAME_LIST_ERROR_UNCHECKED;
	failures += game_list_after_https(0) != GAME_LIST_OK;
	failures += strstr(game_list_error_string(GAME_LIST_ERROR_UNCHECKED), "HTTPS check") == NULL;
	failures += strcmp(game_list_error_string(NUMBER_OF_GAME_LIST_ERRORS), "unknown error") != 0;
	if (failures)
	{
		fprintf(stderr, "list_check_test: %d failed\n", failures);
		return 1;
	}
	printf("list_check_test: ok\n");
	return 0;
}
