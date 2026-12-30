/*
X360_FORGE_LEFT_OUT.C

Forge's calls into the parts the consoles leave out (HALO_CONSOLE_NO_FORGE:
the game's port/common/modes/forge/game/forge_ai_tags.c, and game_engine.c's vehicle
homes): forge.c is built here, and the 360's link keeps every call it
makes, so they answer as a game with no AI packs and no layout would.
Nothing here runs while Forge is off.
*/

#include <stdio.h>

#include "cseries.h"
#include "halo_port_features.h"
#include "forge_ai_tags.h"

#ifdef HALO_CONSOLE_NO_FORGE

boolean forge_ai_tags_update(void)
{
	return FALSE;
}

boolean forge_ai_tags_pending(void)
{
	return FALSE;
}

char const *forge_ai_tags_source_map(long tag_index)
{
	(void)tag_index;
	return NULL;
}

short forge_ai_tags_faction_count(void)
{
	return 0;
}

boolean forge_ai_tags_faction(short faction, char const **name, char const **map)
{
	(void)faction;
	if (name)
		*name = NULL;
	if (map)
		*map = NULL;
	return FALSE;
}

short forge_ai_tags_faction_category(short faction)
{
	(void)faction;
	return 0;
}

/* (every tag the map's own: Forge offers what it always did) */
boolean forge_ai_tags_offered(long tag_index)
{
	(void)tag_index;
	return TRUE;
}

short forge_ai_tags_faction_of(long tag_index)
{
	(void)tag_index;
	return NONE;
}

/* (OTHER MAPS: no map's objects to bring in) */
long forge_ai_tags_catalog(char const *map, struct forge_ai_catalog_entry const **entries)
{
	(void)map;
	if (entries)
		*entries = NULL;
	return 0;
}

boolean forge_ai_tags_map_readable(char const *map)
{
	(void)map;
	return FALSE;
}

long forge_ai_tags_import(char const *map, unsigned long group_tag, char const *path, char *why, int why_size)
{
	(void)map;
	(void)group_tag;
	(void)path;
	if (why && why_size > 0)
		snprintf(why, (size_t)why_size, "%s", "not on this console");
	return NONE;
}

boolean forge_ai_tags_imported(long tag_index)
{
	(void)tag_index;
	return FALSE;
}

void game_engine_vehicle_home_forget(long object_index)
{
	(void)object_index;
}

#endif
