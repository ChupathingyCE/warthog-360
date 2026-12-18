/*
X360_MAP_SWAP_CACHE.C

The kept copies of a map's swapped parts (the game's
port/console/include/map_swap_cache.h, HALO_CONSOLE_MAP_SWAP_CACHE), not
kept yet: the cache is never on, so every load reads the map and swaps it,
as before the game asked. The real keeper replaces this file.
*/

/* (only pointers to a part cross, so its layout isn't needed here) */
struct map_swap_cache_part;

int map_swap_cache_enabled(void)
{
	return 0;
}

int map_swap_cache_read(const struct map_swap_cache_part *part, void *destination, void (*idle)(void))
{
	(void)part;
	(void)destination;
	(void)idle;
	return 0;
}

void map_swap_cache_write(const struct map_swap_cache_part *part, const void *data,
	unsigned long load_milliseconds)
{
	(void)part;
	(void)data;
	(void)load_milliseconds;
}
