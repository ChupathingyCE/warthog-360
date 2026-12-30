/*
MAP_SWAP_CACHE_TEST.C

The console's copies of a map's swapped tags (src/x360_map_swap_cache.c),
on the host, in a folder of the test's own:

- a part with no copy is not read; once written, its copy reads back the
  same bytes;
- a copy is not used for another swap version, another version of the map
  (its hash or size), another part, or another place it is read to;
- a copy whose bytes changed, or that is short or long, is not used;
- writing a map's part removes its copies of another key, and keeps the
  map's other parts;
- nothing is written when the drive would have less than the reserve left,
  or with the setting off; a map name with a path in it is refused.
*/

#include "map_swap_cache_host.h"
#include "map_swap_cache.h"

#include <stdarg.h>
#include <unistd.h>

static int failures;

#define CHECK(condition) \
	do \
	{ \
		if (!(condition)) \
		{ \
			fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
			failures++; \
		} \
	} while (0)

/* ---------- the console's calls */

unsigned long long host_free_bytes = 1ULL << 40;
static int setting = 1;
static char last_line[512];

int config_boolean(const char *name)
{
	return !strcmp(name, "console.map_swap_cache") ? setting : 0;
}

DWORD GetTickCount(void)
{
	return 0;
}

BOOL CreateDirectoryA(const char *path, void *attributes)
{
	(void)attributes;
	return mkdir(path, 0755) == 0;
}

BOOL DeleteFileA(const char *path)
{
	return remove(path) == 0;
}

BOOL MoveFileExA(const char *from, const char *to, DWORD flags)
{
	(void)flags;
	return rename(from, to) == 0;
}

BOOL GetDiskFreeSpaceExA(const char *path, ULARGE_INTEGER *available, ULARGE_INTEGER *total, ULARGE_INTEGER *free)
{
	(void)path;
	available->QuadPart = host_free_bytes;
	total->QuadPart = host_free_bytes;
	free->QuadPart = host_free_bytes;
	return 1;
}

struct find
{
	DIR *directory;
	char folder[256];
};

static BOOL find_next(struct find *find, WIN32_FIND_DATAA *data)
{
	struct dirent *entry;
	char path[600];
	struct stat information;

	while ((entry = readdir(find->directory)) != NULL)
	{
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		snprintf(data->cFileName, sizeof(data->cFileName), "%s", entry->d_name);
		snprintf(path, sizeof(path), "%s/%s", find->folder, entry->d_name);
		data->dwFileAttributes = stat(path, &information) == 0 && S_ISDIR(information.st_mode) ?
			FILE_ATTRIBUTE_DIRECTORY : 0;
		return 1;
	}
	return 0;
}

HANDLE FindFirstFileA(const char *search, WIN32_FIND_DATAA *data)
{
	struct find *find = calloc(1, sizeof(*find));
	size_t length = strlen(search);

	if (!find || length < 2 || length - 2 >= sizeof(find->folder))
	{
		free(find);
		return INVALID_HANDLE_VALUE;
	}
	memcpy(find->folder, search, length - 2);
	find->directory = opendir(find->folder);
	if (!find->directory || !find_next(find, data))
	{
		if (find->directory)
			closedir(find->directory);
		free(find);
		return INVALID_HANDLE_VALUE;
	}
	return find;
}

BOOL FindNextFileA(HANDLE handle, WIN32_FIND_DATAA *data)
{
	return find_next(handle, data);
}

BOOL FindClose(HANDLE handle)
{
	struct find *find = handle;

	closedir(find->directory);
	free(find);
	return 1;
}

void x360_log(const char *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(last_line, sizeof(last_line), format, arguments);
	va_end(arguments);
	printf("  %s\n", last_line);
}

/* ---------- helpers */

#define PART_BYTES (64 * 1024)

static unsigned char data[PART_BYTES], buffer[PART_BYTES];

static struct map_swap_cache_part tags_part(void)
{
	struct map_swap_cache_part part;

	memset(&part, 0, sizeof(part));
	strcpy(part.map_name, "bloodgulch");
	part.map_hash = 0x12345678UL;
	part.map_size = 0x01000000UL;
	part.swap_version = 0xABCDEF01UL;
	part.kind = MAP_SWAP_CACHE_TAGS;
	part.file_offset = 0x800;
	part.size = PART_BYTES;
	part.address = 0x80061000UL;
	return part;
}

static int reads(const struct map_swap_cache_part *part)
{
	memset(buffer, 0, sizeof(buffer));
	return map_swap_cache_read(part, buffer, NULL) && !memcmp(buffer, data, sizeof(data));
}

static long file_count(const char *folder)
{
	DIR *directory = opendir(folder);
	struct dirent *entry;
	long count = 0;

	if (!directory)
		return 0;
	while ((entry = readdir(directory)) != NULL)
	{
		if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
			count++;
	}
	closedir(directory);
	return count;
}

/* the one file in the map's folder named like name's start */
static int file_path(const char *start, char *path, size_t size)
{
	DIR *directory = opendir("test-cache/maps/bloodgulch");
	struct dirent *entry;
	int found = 0;

	if (!directory)
		return 0;
	while ((entry = readdir(directory)) != NULL)
	{
		if (!strncmp(entry->d_name, start, strlen(start)))
		{
			snprintf(path, size, "test-cache/maps/bloodgulch/%s", entry->d_name);
			found = 1;
		}
	}
	closedir(directory);
	return found;
}

static int idle_calls;

static void idle(void)
{
	idle_calls++;
}

int main(void)
{
	const char *temporary = getenv("TMPDIR");
	char folder[400];
	struct map_swap_cache_part part = tags_part(), other;
	char path[512];
	unsigned long index;

	snprintf(folder, sizeof(folder), "%s/map_swap_cache_test.XXXXXX", temporary && *temporary ? temporary : "/tmp");
	if (!mkdtemp(folder) || chdir(folder) != 0)
	{
		fprintf(stderr, "map_swap_cache_test: no folder of its own\n");
		return 1;
	}
	for (index = 0; index < sizeof(data); index++)
		data[index] = (unsigned char)(index * 2654435761UL >> 13);

	/* no copy yet; then one, read back whole */
	CHECK(!reads(&part));
	map_swap_cache_write(&part, data, 900);
	CHECK(strstr(last_line, "copy kept") != NULL);
	CHECK(file_count("test-cache/maps/bloodgulch") == 1);
	CHECK(reads(&part));
	CHECK(strstr(last_line, "900 ms") != NULL);
	idle_calls = 0;
	CHECK(map_swap_cache_read(&part, buffer, idle) && idle_calls > 0);

	/* not for anything else */
	other = part;
	other.swap_version++;
	CHECK(!reads(&other));
	other = part;
	other.map_hash ^= 1;
	CHECK(!reads(&other));
	other = part;
	other.map_size++;
	CHECK(!reads(&other));
	CHECK(strstr(last_line, "another version of the map") != NULL);
	other = part;
	other.address += 0x1000;
	CHECK(!reads(&other));
	other = part;
	other.size -= 512;
	CHECK(!reads(&other));
	other = part;
	other.file_offset += 512;
	CHECK(!reads(&other));

	/* a changed byte, a short file, a long one */
	CHECK(file_path("tags.", path, sizeof(path)));
	{
		FILE *file = fopen(path, "r+b");
		int byte;

		CHECK(file != NULL);
		fseek(file, 100 + PART_BYTES / 2, SEEK_SET);
		byte = fgetc(file);
		fseek(file, 100 + PART_BYTES / 2, SEEK_SET);
		fputc(byte ^ 0x40, file);
		fclose(file);
		CHECK(!reads(&part));
		CHECK(strstr(last_line, "hash") != NULL);
	}
	map_swap_cache_write(&part, data, 900);
	CHECK(reads(&part));
	{
		struct stat information;

		CHECK(stat(path, &information) == 0 && truncate(path, information.st_size - 4) == 0);
	}
	CHECK(!reads(&part));
	map_swap_cache_write(&part, data, 900);
	{
		FILE *file = fopen(path, "ab");

		CHECK(file != NULL);
		fputc(0, file);
		fclose(file);
	}
	CHECK(!reads(&part));
	map_swap_cache_write(&part, data, 900);
	CHECK(reads(&part));

	/* a BSP beside the tags; a new map version replaces both */
	other = part;
	other.kind = MAP_SWAP_CACHE_STRUCTURE_BSP;
	other.file_offset = 0x00A00000UL;
	other.address = 0x81000000UL;
	map_swap_cache_write(&other, data, 300);
	CHECK(file_count("test-cache/maps/bloodgulch") == 2);
	CHECK(reads(&other));
	CHECK(reads(&part));
	other = part;
	other.map_hash ^= 0x100;
	map_swap_cache_write(&other, data, 900);
	CHECK(file_count("test-cache/maps/bloodgulch") == 1);
	CHECK(reads(&other));
	CHECK(!reads(&part));

	/* no room, the setting off, a name with a path */
	CHECK(system("rm -rf test-cache") == 0);
	host_free_bytes = 32ULL * 1024 * 1024 + PART_BYTES;
	map_swap_cache_write(&part, data, 900);
	CHECK(strstr(last_line, "not kept") != NULL);
	CHECK(!reads(&part));
	host_free_bytes = 1ULL << 40;
	setting = 0;
	CHECK(!map_swap_cache_enabled());
	map_swap_cache_write(&part, data, 900);
	setting = 1;
	CHECK(!reads(&part));
	other = part;
	strcpy(other.map_name, "..");
	map_swap_cache_write(&other, data, 900);
	strcpy(other.map_name, "a\\b");
	map_swap_cache_write(&other, data, 900);
	CHECK(file_count("test-cache/maps") == 0);
	CHECK(!map_swap_cache_read(&other, buffer, NULL));

	if (chdir("..") == 0)
	{
		snprintf(path, sizeof(path), "rm -rf %s", folder);
		CHECK(system(path) == 0);
	}
	if (failures)
	{
		fprintf(stderr, "map_swap_cache_test: %d failed\n", failures);
		return 1;
	}
	printf("map_swap_cache_test: ok\n");
	return 0;
}
