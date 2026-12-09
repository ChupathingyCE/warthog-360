/*
SHADER_CACHE_TEST.C

The shader cache that ships with the build (port/xbox360/shaders,
tools/xbox360_shader_cache.sh) against this build's translator: every
shader in its list (shader_cache.bin, the GLSL the game drew with) is
translated as the console translates it (x360_glsl.c), named as the
console names it (x360_shader_key.h), and its compiled file must be in the
folder. A change to the translator that leaves the shipped files behind
fails here instead of on the console, where each missing shader is a
compile in the middle of a draw (about 230 ms). Make the cache again then.

	shader_cache_test FOLDER
	shader_cache_test --names FOLDER

--names prints the file names the list's shaders have instead, one a line,
for tools/xbox360_shader_cache.sh to leave out the files no shader in the
list has (a run's leftovers).

The list is the console's, big-endian: a header, then records, a text
('S': its GL type, hash and length, the text) or a pair ('P': two hashes).
_XDK_VER is the XDK the cache was made with (run.sh).
*/

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "x360_glsl.h"
#include "x360_shader_key.h"

#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31

void x360_log(const char *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	vfprintf(stderr, format, arguments);
	va_end(arguments);
	fputc('\n', stderr);
}

static unsigned long long big_endian(const unsigned char *bytes, int size)
{
	unsigned long long value = 0;
	int index;

	for (index = 0; index < size; index++)
		value = (value << 8) | bytes[index];
	return value;
}

static unsigned char *file_read(const char *path, long *size)
{
	FILE *file = fopen(path, "rb");
	unsigned char *bytes;

	if (!file)
		return NULL;
	fseek(file, 0, SEEK_END);
	*size = ftell(file);
	fseek(file, 0, SEEK_SET);
	bytes = malloc((size_t)*size + 1);
	if (!bytes || fread(bytes, 1, (size_t)*size, file) != (size_t)*size)
	{
		free(bytes);
		bytes = NULL;
	}
	fclose(file);
	return bytes;
}

int main(int argc, char **argv)
{
	char path[1024];
	unsigned char *list;
	long size, at = 8;
	unsigned long texts = 0, found = 0, missing = 0;
	int names = argc == 3 && !strcmp(argv[1], "--names");
	const char *folder = argv[argc - 1];

	if (argc != 2 && !names)
	{
		fprintf(stderr, "usage: %s [--names] FOLDER\n", argv[0]);
		return 2;
	}
	snprintf(path, sizeof(path), "%s/shader_cache.bin", folder);
	list = file_read(path, &size);
	if (!list)
	{
		printf("%s: no shader cache in %s\n", argv[0], folder);
		return 0;
	}
	if (size < 8 || memcmp(list, "HXSC0001", 8))
	{
		fprintf(stderr, "%s: %s is not the game's shader list\n", argv[0], path);
		return 1;
	}
	while (at < size)
	{
		if (list[at] == 'S' && at + 17 <= size)
		{
			unsigned long type = (unsigned long)big_endian(list + at + 1, 4);
			unsigned long length = (unsigned long)big_endian(list + at + 13, 4);
			char *text, *hlsl;
			unsigned long long key;
			FILE *file;

			if (at + 17 + (long)length > size)
				break;
			text = malloc(length + 1);
			memcpy(text, list + at + 17, length);
			text[length] = '\0';
			at += 17 + (long)length;
			texts++;
			hlsl = x360_glsl_to_hlsl(text, type == GL_VERTEX_SHADER);
			free(text);
			if (!hlsl)
				continue;
			key = x360_shader_key(hlsl, type == GL_VERTEX_SHADER);
			free(hlsl);
			snprintf(path, sizeof(path), "%s/%08lx%08lx.%s", folder, (unsigned long)(key >> 32),
				(unsigned long)(key & 0xFFFFFFFFUL), type == GL_VERTEX_SHADER ? "vsh" : "psh");
			if (names)
			{
				printf("%s\n", path + strlen(folder) + 1);
				continue;
			}
			file = fopen(path, "rb");
			if (file)
			{
				found++;
				fclose(file);
			}
			else
			{
				if (missing < 10)
					fprintf(stderr, "%s: no %s for a %s shader in the list\n", argv[0], path,
						type == GL_VERTEX_SHADER ? "vertex" : "fragment");
				missing++;
			}
		}
		else if (list[at] == 'P' && at + 17 <= size)
			at += 17;
		else
			break;
	}
	free(list);
	if (names)
		return 0;
	printf("%s: %lu of the list's %lu shaders have their compiled file\n", argv[0], found, texts);
	if (missing)
	{
		fprintf(stderr, "%s: %lu shaders would be compiled on the console: make the cache again "
			"(tools/xbox360_shader_cache.sh) after a change to x360_glsl.c or the XDK\n", argv[0], missing);
		return 1;
	}
	return 0;
}
