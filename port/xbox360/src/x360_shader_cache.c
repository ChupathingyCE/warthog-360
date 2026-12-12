/*
X360_SHADER_CACHE.C

The GL layer's compiled shaders (x360_gl.c shader_compile), so that
D3DXCompileShader, about 230 ms a shader on the console, runs for none of
the shaders the build ships with.

The shaders that ship with the build are one file, the shader pack
(game:\shader_pack.bin, x360_shader_pack.h), read whole once as the
renderer starts (x360_shader_cache_open). The game's shader_cache.bin
lists the shaders it has drawn with and makes them all at start-up
(xgpu_shader_cache_warm), before the first frame; with the pack each is
a lookup in memory, not a file to open. The pack is made from the
compiled shaders tools/xbox360_shader_cache.sh keeps (port/xbox360/shaders)
by tools/xbox360_shader_pack.py.

The pack's GLSL index names each shader by the GLSL the game hands over
(x360_shader_cache_load_glsl), so a shader in it is found without
translating its GLSL to HLSL first, which was most of the start-up's
shader time. The index holds for one translator (x360_glsl.c) and one
cache version (x360_shader_key.h); a pack made for others is used by the
HLSL keys alone, as before, and port.txt says so.

A shader the pack does not have is compiled on the console, logged, and
kept in game:\shaders (one file each), so the next start reads it from
there; the generator collects those files for the next pack. A file is
named by the shader's key (a hash of the HLSL text and the profile it was
compiled for, x360_shader_key.h) and holds the compiled shader as
D3DXCompileShader gave it (its microcode with the constant table in it).
A file that does not read back whole, or whose bytes do not match its
check, is ignored and compiled again. Deleting the folder starts that part
again. The Wii U keeps CafeGLSL's shaders on its SD card the same way
(warthog-wiiu port/wiiu/src/wiiu_shader_cache.c).
*/

#include <xtl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "x360_port.h"
#include "x360_shader_key.h"
#include "x360_shader_pack.h"

#define PACK_FILE "game:\\shader_pack.bin"
#define CACHE_FOLDER "game:\\shaders"
#define CACHE_MAGIC 0x58534331UL /* 'XSC1' */
/* (a compiled shader is a few KB; anything far larger is not one) */
#define CACHE_MAXIMUM_BYTES (1024UL * 1024)
/* (the pack is about a megabyte; anything far larger is not one) */
#define PACK_MAXIMUM_BYTES (32UL * 1024 * 1024)

struct cache_header
{
	unsigned long magic;
	unsigned long size;
	unsigned long check;
};

/* the pack, kept whole (NULL with no pack) */
static struct
{
	BOOL opened;
	unsigned char *bytes;
	unsigned long size;
	long count;
	/* the GLSL index, when it was made for this build (else 0) */
	const unsigned char *glsl_entries;
	long glsl_count;
} pack;

static unsigned long bytes_check(const unsigned char *bytes, unsigned long size)
{
	unsigned long hash = 2166136261UL, index;

	for (index = 0; index < size; index++)
		hash = (hash ^ bytes[index]) * 16777619UL;
	return hash;
}

static void cache_path(char *path, size_t size, unsigned long long key, int vertex)
{
	_snprintf(path, size - 1, CACHE_FOLDER "\\%08lx%08lx.%s", (unsigned long)(key >> 32), (unsigned long)key,
		vertex ? "vsh" : "psh");
	path[size - 1] = '\0';
}

void x360_shader_cache_open(void)
{
	DWORD started = GetTickCount();
	FILE *file;
	long size;

	if (pack.opened)
		return;
	pack.opened = TRUE;
	file = fopen(PACK_FILE, "rb");
	if (!file)
	{
		x360_log("shaders: no shader pack (%s): every shader is compiled on the console", PACK_FILE);
		return;
	}
	if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) <= 0 || (unsigned long)size > PACK_MAXIMUM_BYTES ||
		fseek(file, 0, SEEK_SET) != 0)
	{
		fclose(file);
		x360_log("shaders: %s is not a shader pack: not used", PACK_FILE);
		return;
	}
	pack.bytes = malloc((size_t)size);
	if (!pack.bytes || fread(pack.bytes, 1, (size_t)size, file) != (size_t)size)
	{
		free(pack.bytes);
		pack.bytes = NULL;
		fclose(file);
		x360_log("shaders: %s did not read whole: not used", PACK_FILE);
		return;
	}
	fclose(file);
	pack.size = (unsigned long)size;
	pack.count = x360_shader_pack_entries(pack.bytes, pack.size);
	if (pack.count < 0)
	{
		free(pack.bytes);
		pack.bytes = NULL;
		pack.size = 0;
		x360_log("shaders: %s is cut short or not a shader pack: not used", PACK_FILE);
		return;
	}
	x360_log("shaders: the shader pack has %ld shaders (%lu KB), read in %lu ms", pack.count, pack.size / 1024,
		(unsigned long)(GetTickCount() - started));
	{
		const char *identity;
		unsigned long length;
		const unsigned char *entries;
		long count = x360_shader_pack_glsl(pack.bytes, pack.size, &identity, &length, &entries);

		if (count < 0)
			x360_log("shaders: the shader pack has no GLSL index: each shader is translated to find it");
		else if (length != sizeof(X360_SHADER_GLSL_IDENTITY) - 1 ||
			memcmp(identity, X360_SHADER_GLSL_IDENTITY, length))
		{
			x360_log("shaders: the shader pack's GLSL index was made for \"%.*s\", not this build's \"%s\": each "
				"shader is translated to find it", (int)length, identity, X360_SHADER_GLSL_IDENTITY);
		}
		else
		{
			pack.glsl_entries = entries;
			pack.glsl_count = count;
			x360_log("shaders: the shader pack's GLSL index has %ld shaders (translator %s)", count,
				X360_GLSL_TRANSLATOR);
		}
	}
}

unsigned long long x360_shader_cache_key(const char *text, int vertex)
{
	return x360_shader_key(text, vertex);
}

void *x360_shader_cache_load_glsl(const char *glsl, int vertex, unsigned long *size, unsigned long long *key)
{
	unsigned long length = 0;
	const unsigned char *found;
	unsigned char *bytes;

	*size = 0;
	*key = 0;
	x360_shader_cache_open();
	if (!pack.glsl_entries || !glsl || !x360_shader_pack_glsl_find(pack.glsl_entries, pack.glsl_count,
		x360_shader_glsl_key(glsl, vertex), vertex, key))
	{
		return NULL;
	}
	found = x360_shader_pack_find(pack.bytes, pack.count, *key, vertex, &length);
	if (!found || (bytes = malloc(length)) == NULL)
		return NULL;
	memcpy(bytes, found, length);
	*size = length;
	return bytes;
}

void *x360_shader_cache_load(unsigned long long key, int vertex, unsigned long *size, int *from_pack)
{
	char path[64];
	struct cache_header header;
	unsigned char *bytes;
	FILE *file;

	*size = 0;
	if (from_pack)
		*from_pack = 0;
	x360_shader_cache_open();
	if (pack.bytes)
	{
		unsigned long length = 0;
		const unsigned char *found = x360_shader_pack_find(pack.bytes, pack.count, key, vertex, &length);

		if (found && (bytes = malloc(length)) != NULL)
		{
			memcpy(bytes, found, length);
			*size = length;
			if (from_pack)
				*from_pack = 1;
			return bytes;
		}
	}
	cache_path(path, sizeof(path), key, vertex);
	file = fopen(path, "rb");
	if (!file)
		return NULL;
	if (fread(&header, sizeof(header), 1, file) != 1 || header.magic != CACHE_MAGIC || !header.size ||
		header.size > CACHE_MAXIMUM_BYTES)
	{
		fclose(file);
		return NULL;
	}
	bytes = malloc(header.size);
	if (!bytes || fread(bytes, 1, header.size, file) != header.size || bytes_check(bytes, header.size) != header.check)
	{
		free(bytes);
		fclose(file);
		return NULL;
	}
	fclose(file);
	*size = header.size;
	return bytes;
}

int x360_shader_cache_store(unsigned long long key, int vertex, const void *code, unsigned long size)
{
	static int folder_made;
	struct cache_header header;
	char path[64];
	FILE *file;
	int ok;

	if (!code || !size || size > CACHE_MAXIMUM_BYTES)
		return 0;
	if (!folder_made)
	{
		CreateDirectoryA(CACHE_FOLDER, NULL);
		folder_made = 1;
	}
	cache_path(path, sizeof(path), key, vertex);
	file = fopen(path, "wb");
	if (!file)
		return 0;
	header.magic = CACHE_MAGIC;
	header.size = size;
	header.check = bytes_check(code, size);
	ok = fwrite(&header, sizeof(header), 1, file) == 1 && fwrite(code, 1, size, file) == size;
	if (fclose(file) != 0)
		ok = 0;
	if (!ok)
		remove(path);
	return ok;
}
