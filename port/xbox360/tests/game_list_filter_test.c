/*
GAME_LIST_FILTER_TEST.C

ONLINE GAMES' list on the host: a list as the site sends it, parsed
(src/game_list_parse.c) and put in the screen's order (src/game_list_text.c)
with the screen's join rule (the game's port/linux/src/game_list_rules.h).
Only the games this build can join are listed: a Delta host's whatever
number it announces, another host's by its network version; never a closed
one, and never a full co-op game.

SPDX-FileCopyrightText: 2026 The Chupathingy contributors
SPDX-FileCopyrightText: 2026 Milenko x Horrible Dev
SPDX-License-Identifier: GPL-3.0-or-later
*/

#include <stdio.h>
#include <string.h>

#include "x360_game_list.h"
#include "port/linux/src/game_list_rules.h"

/* the versions the test's build joins, and whether it speaks Delta */
static int minimum = 40, maximum = 44, speaks_delta = 1;

static int joinable(const struct game_list_game *game)
{
	return game_list_joinable(game->version, game->delta && speaks_delta, minimum, maximum);
}

/* invite name map engine gametype players maximum version region state
platform hosting protocol */
static const char list_text[] =
	"warthog-list 1 8\n"
	"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tIn range\tbloodgulch\t1\tSlayer\t3\t16\t44\tus\topen\n"
	"BAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tToo new\tbloodgulch\t1\tSlayer\t9\t16\t45\tus\topen\n"
	"CAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tToo old\tbloodgulch\t1\tSlayer\t8\t16\t29\tus\topen\n"
	"DAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tDelta host\tbloodgulch\t1\tSlayer\t7\t16\t46\tus\topen\tpc\tserver\tdelta\n"
	"EAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tClosed\tbloodgulch\t1\tSlayer\t6\t16\t32812\tus\topen\tpc\tserver\tdelta\n"
	"FAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tNo number\tbloodgulch\t1\tSlayer\t5\t16\t0\tus\topen\n"
	"1AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tCo-op full\ta10\t0\tCo-op\t4\t4\t44\tus\topen\n"
	"2AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\tCo-op room\ta10\t0\tCo-op\t2\t4\t44\tus\topen\n"
	"end\n";

static int failures;

static void expect(const struct game_list *list, const char *what, int filter,
	int (*rule)(const struct game_list_game *game), const char *names)
{
	unsigned char order[GAME_LIST_MAXIMUM_GAMES];
	char got[512] = "";
	int count = game_list_order(list, order, filter, rule), index;

	for (index = 0; index < count; index++)
	{
		if (index)
			strcat(got, ", ");
		strcat(got, list->games[order[index]].name);
	}
	if (strcmp(got, names))
	{
		printf("game list filter: %s: listed \"%s\", expected \"%s\"\n", what, got, names);
		failures++;
	}
}

int main(void)
{
	static struct game_list list;
	int result = game_list_parse(list_text, sizeof(list_text) - 1, &list);

	if (result != GAME_LIST_OK || list.count != 8 || list.skipped)
	{
		printf("game list filter: the test's list did not parse (%s, %d games, %d skipped)\n",
			game_list_error_string(result), list.count, list.skipped);
		return 1;
	}
	/* (most players first; a full co-op game is never listed) */
	expect(&list, "every game (debug.show_all_games)", 0, NULL,
		"Too new, Too old, Delta host, Closed, No number, In range, Co-op room");
	expect(&list, "the games this build joins", 0, joinable, "Delta host, In range, Co-op room");
	expect(&list, "multiplayer", 1, joinable, "Delta host, In range");
	expect(&list, "co-op", 2, joinable, "Co-op room");
	/* (a build that plays as an OpenCE client only: a Delta host by its
	number, like any other) */
	speaks_delta = 0;
	expect(&list, "without Delta", 0, joinable, "In range, Co-op room");
	maximum = 46;
	expect(&list, "without Delta, a wider table", 0, joinable, "Too new, Delta host, In range, Co-op room");
	if (failures)
		return 1;
	printf("game list filter: only the games the build can join are listed (6 cases)\n");
	return 0;
}
