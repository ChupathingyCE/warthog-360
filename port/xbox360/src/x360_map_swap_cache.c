/*
X360_MAP_SWAP_CACHE.C

The console's copies of a map's tags and structure BSPs as the game swapped
them to the console's byte order (the game's port/console/include/
map_swap_cache.h, console.map_swap_cache): written the first time a map
loads, read in place of the map's on later loads, which then swap nothing.
The map's own files are only read, never written.

A map's copies are in a folder of its own, game:\cache\maps\<map>\, one
file a part: tags.<key>.be for the tag data, bsp<offset>.<key>.be for each
structure BSP, where <key> is a hash of what the game says the copy is of
(the map's header, its file's size and time, and the swap code's version).
Writing one removes the map's files of any other key: copies of another
version of the map, or from a build that swaps otherwise. A file starts with
a header that repeats all of it, and a hash of the bytes after it. A file is
used only when every field matches and the bytes read back to that hash;
anything else (another map, another build, a short or damaged file) is
logged, and the game reads and swaps the map as without the cache.

A copy is written only when the drive keeps RESERVE_BYTES free after it.
It is written to a .tmp file first and then renamed, so a file under its
own name is always whole.
*/

#ifdef X360_MAP_SWAP_CACHE_HOST
/* (the host test: tests/map_swap_cache_test.c) */
#include "map_swap_cache_host.h"
#else
#include <xtl.h>
#endif
#include <stdio.h>
#include <string.h>

#include "map_swap_cache.h"
#ifndef X360_MAP_SWAP_CACHE_HOST
#include "x360_port.h"
#endif

#ifndef CACHE_ROOT
#define DRIVE_ROOT "game:\\"
#define CACHE_ROOT "game:\\cache"
#define SEPARATOR "\\"
#endif
#define MAPS_FOLDER CACHE_ROOT SEPARATOR "maps"

#define FILE_MAGIC 0x58424D31UL /* 'XBM1' */
#define FILE_FORMAT 1UL
/* what is left free on the drive after a copy: saves, logs, the game's
own cache files */
#ifndef RESERVE_BYTES
#define RESERVE_BYTES (32ULL * 1024 * 1024)
#endif
/* reads and the hash in pieces (the idle call between them) */
#define CHUNK_BYTES (1024UL * 1024)
/* (no part of a map is larger: a map is at most 0x11600000 bytes) */
#define MAXIMUM_PART_BYTES 0x11600000UL

int config_boolean(const char *name);

/* a copy's header: what it is of, as map_swap_cache_part has it, and its
bytes' hash */
struct file_header
{
	unsigned int magic;
	unsigned int format;
	unsigned int map_hash;
	unsigned int map_size;
	unsigned int swap_version;
	unsigned int kind;
	unsigned int file_offset;
	unsigned int size;
	unsigned int address;
	unsigned int data_hash[2];
	/* what the first load's read and swap took, for the line that says
	what a later load saved */
	unsigned int load_milliseconds;
	char map_name[32];
};

int map_swap_cache_enabled(void)
{
	return config_boolean("console.map_swap_cache") != 0;
}

/* ---------- names */

static unsigned int part_key(const struct map_swap_cache_part *part)
{
	unsigned int key = (unsigned int)part->map_hash ^ ((unsigned int)part->swap_version * 0x9E3779B1U);

	return key ^ (key >> 16) * 0x85EBCA6BU;
}

/* whether name is one the folder may hold, and no path */
static int name_is_plain(const char *name)
{
	const char *at;

	if (!name[0] || !strcmp(name, ".") || !strcmp(name, ".."))
		return 0;
	for (at = name; *at; at++)
	{
		if (*at == '\\' || *at == '/' || *at == ':')
			return 0;
	}
	return 1;
}

static void map_folder(const struct map_swap_cache_part *part, char *path, size_t size)
{
	_snprintf(path, size - 1, MAPS_FOLDER SEPARATOR "%s", part->map_name);
	path[size - 1] = '\0';
}

/* the part's file name within its map's folder */
static void part_name(const struct map_swap_cache_part *part, char *name, size_t size)
{
	if (part->kind == MAP_SWAP_CACHE_TAGS)
		_snprintf(name, size - 1, "tags.%08x.be", part_key(part));
	else
		_snprintf(name, size - 1, "bsp%08x.%08x.be", (unsigned int)part->file_offset, part_key(part));
	name[size - 1] = '\0';
}

static void part_path(const struct map_swap_cache_part *part, char *path, size_t size)
{
	char folder[128], name[48];

	map_folder(part, folder, sizeof(folder));
	part_name(part, name, sizeof(name));
	_snprintf(path, size - 1, "%s" SEPARATOR "%s", folder, name);
	path[size - 1] = '\0';
}

static const char *part_label(const struct map_swap_cache_part *part, char *label, size_t size)
{
	if (part->kind == MAP_SWAP_CACHE_TAGS)
		_snprintf(label, size - 1, "%s tags", part->map_name);
	else
		_snprintf(label, size - 1, "%s bsp at 0x%x", part->map_name, (unsigned int)part->file_offset);
	label[size - 1] = '\0';
	return label;
}

/* ---------- the hash of a copy's bytes: two 32-bit lanes over its words
(a part's size is whole sectors, so whole words) */

static void data_hash_begin(unsigned int hash[2])
{
	hash[0] = 2166136261U;
	hash[1] = 0x9E3779B9U;
}

static void data_hash_add(unsigned int hash[2], const unsigned char *bytes, unsigned long size)
{
	unsigned int a = hash[0], b = hash[1], word;
	unsigned long index;

	for (index = 0; index + 4 <= size; index += 4)
	{
		memcpy(&word, bytes + index, 4);
		a = (a ^ word) * 16777619U;
		b = ((b << 5) | (b >> 27)) ^ (word * 0x85EBCA6BU);
		b = b * 5U + 0xE6546B64U;
	}
	for (; index < size; index++)
		a = (a ^ bytes[index]) * 16777619U;
	hash[0] = a;
	hash[1] = b;
}

/* ---------- reading */

/* why the header is not the part's, or NULL when it is */
static const char *header_mismatch(const struct file_header *header, const struct map_swap_cache_part *part)
{
	if (header->magic != FILE_MAGIC || header->format != FILE_FORMAT)
		return "not a copy this build reads";
	if (header->swap_version != (unsigned int)part->swap_version)
		return "made by a build that swaps otherwise";
	if (header->map_hash != (unsigned int)part->map_hash || header->map_size != (unsigned int)part->map_size ||
		strncmp(header->map_name, part->map_name, sizeof(header->map_name)))
	{
		return "made from another version of the map";
	}
	if (header->kind != (unsigned int)part->kind || header->file_offset != (unsigned int)part->file_offset ||
		header->size != (unsigned int)part->size || header->address != (unsigned int)part->address)
	{
		return "of another part of the map";
	}
	return NULL;
}

int map_swap_cache_read(const struct map_swap_cache_part *part, void *destination, void (*idle)(void))
{
	char path[192], label[96];
	struct file_header header;
	unsigned int hash[2];
	unsigned char *bytes = destination;
	unsigned long done = 0;
	const char *problem = NULL;
	DWORD started = GetTickCount();
	FILE *file;

	if (!part || !destination || !name_is_plain(part->map_name) || !part->size || part->size > MAXIMUM_PART_BYTES)
		return 0;
	part_label(part, label, sizeof(label));
	part_path(part, path, sizeof(path));
	file = fopen(path, "rb");
	if (!file)
	{
		x360_log("map swap cache: %s: no copy yet: read from the map and swapped", label);
		return 0;
	}
	if (fread(&header, sizeof(header), 1, file) != 1)
		problem = "its header is short";
	else
		problem = header_mismatch(&header, part);
	data_hash_begin(hash);
	while (!problem && done < part->size)
	{
		unsigned long piece = part->size - done < CHUNK_BYTES ? part->size - done : CHUNK_BYTES;

		if (fread(bytes + done, 1, piece, file) != piece)
		{
			problem = "it is short";
			break;
		}
		data_hash_add(hash, bytes + done, piece);
		done += piece;
		if (idle)
			idle();
	}
	if (!problem && fgetc(file) != EOF)
		problem = "it is longer than its part";
	fclose(file);
	if (!problem && (hash[0] != header.data_hash[0] || hash[1] != header.data_hash[1]))
		problem = "its bytes do not match their hash";
	if (problem)
	{
		x360_log("map swap cache: %s: the copy is not used (%s): read from the map and swapped", label, problem);
		return 0;
	}
	{
		unsigned long took = (unsigned long)(GetTickCount() - started);
		unsigned long first = header.load_milliseconds;

		x360_log("map swap cache: %s: read the swapped copy (%lu KB) in %lu ms; the first load read and "
			"swapped it in %lu ms: %ld ms saved",
			label, part->size / 1024, took, first, (long)first - (long)took);
	}
	return 1;
}

/* ---------- writing */

/* the map's files of another key removed (another version of the map, or
another build's), and the .tmp of a write that never finished */
static void remove_others(const struct map_swap_cache_part *part)
{
	char folder[128], search[160], path[192];
	char key[16];
	WIN32_FIND_DATAA data;
	HANDLE find;

	map_folder(part, folder, sizeof(folder));
	_snprintf(key, sizeof(key) - 1, ".%08x.be", part_key(part));
	key[sizeof(key) - 1] = '\0';
	_snprintf(search, sizeof(search) - 1, "%s" SEPARATOR "*", folder);
	search[sizeof(search) - 1] = '\0';
	find = FindFirstFileA(search, &data);
	if (find == INVALID_HANDLE_VALUE)
		return;
	do
	{
		size_t length = strlen(data.cFileName), key_length = strlen(key);

		if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		if (length > key_length && !strcmp(data.cFileName + length - key_length, key))
			continue;
		_snprintf(path, sizeof(path) - 1, "%s" SEPARATOR "%s", folder, data.cFileName);
		path[sizeof(path) - 1] = '\0';
		if (DeleteFileA(path))
			x360_log("map swap cache: removed %s" SEPARATOR "%s (another version)", part->map_name, data.cFileName);
	} while (FindNextFileA(find, &data));
	FindClose(find);
}

/* the drive's free bytes, 0 when it cannot say */
static unsigned long long free_bytes(void)
{
	ULARGE_INTEGER available, total, free_total;

	if (!GetDiskFreeSpaceExA(DRIVE_ROOT, &available, &total, &free_total))
		return 0;
	return available.QuadPart;
}

void map_swap_cache_write(const struct map_swap_cache_part *part, const void *data, unsigned long load_milliseconds)
{
	char folder[128], path[192], temporary[200], label[96];
	struct file_header header;
	unsigned long long available, needed;
	DWORD started = GetTickCount();
	FILE *file;
	int written;

	if (!part || !data || !name_is_plain(part->map_name) || !part->size || part->size > MAXIMUM_PART_BYTES ||
		!map_swap_cache_enabled())
	{
		return;
	}
	part_label(part, label, sizeof(label));
	/* (the map's older copies go first: their room counts) */
	map_folder(part, folder, sizeof(folder));
	remove_others(part);
	available = free_bytes();
	needed = (unsigned long long)part->size + sizeof(header) + RESERVE_BYTES;
	if (available < needed)
	{
		x360_log("map swap cache: %s (swapped in %lu ms): not kept: %lu MB free on the drive, %lu MB needed "
			"(%lu MB kept free)",
			label, load_milliseconds, (unsigned long)(available >> 20), (unsigned long)(needed >> 20),
			(unsigned long)(RESERVE_BYTES >> 20));
		return;
	}
	CreateDirectoryA(CACHE_ROOT, NULL);
	CreateDirectoryA(MAPS_FOLDER, NULL);
	CreateDirectoryA(folder, NULL);

	memset(&header, 0, sizeof(header));
	header.magic = FILE_MAGIC;
	header.format = FILE_FORMAT;
	header.map_hash = (unsigned int)part->map_hash;
	header.map_size = (unsigned int)part->map_size;
	header.swap_version = (unsigned int)part->swap_version;
	header.kind = (unsigned int)part->kind;
	header.file_offset = (unsigned int)part->file_offset;
	header.size = (unsigned int)part->size;
	header.address = (unsigned int)part->address;
	header.load_milliseconds = (unsigned int)load_milliseconds;
	strncpy(header.map_name, part->map_name, sizeof(header.map_name) - 1);
	data_hash_begin(header.data_hash);
	data_hash_add(header.data_hash, data, part->size);

	part_path(part, path, sizeof(path));
	_snprintf(temporary, sizeof(temporary) - 1, "%s.tmp", path);
	temporary[sizeof(temporary) - 1] = '\0';
	file = fopen(temporary, "wb");
	if (!file)
	{
		x360_log("map swap cache: %s (swapped in %lu ms): not kept: the copy could not be made", label,
			load_milliseconds);
		return;
	}
	written = fwrite(&header, sizeof(header), 1, file) == 1 && fwrite(data, 1, part->size, file) == part->size;
	if (fclose(file) != 0)
		written = 0;
	if (!written || !MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileA(temporary);
		x360_log("map swap cache: %s (swapped in %lu ms): not kept: the copy could not be written", label,
			load_milliseconds);
		return;
	}
	x360_log("map swap cache: %s: read and swapped in %lu ms; copy kept (%lu KB, written in %lu ms)", label,
		load_milliseconds, part->size / 1024, (unsigned long)(GetTickCount() - started));
}
