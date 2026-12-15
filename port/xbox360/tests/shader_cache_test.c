/*
SHADER_CACHE_TEST.C

The shader cache that ships with the build (port/xbox360/shaders,
tools/xbox360_shader_cache.sh) against this build's translator: every
shader in its list (shader_cache.bin, the GLSL the game drew with) is
translated as the console translates it (x360_glsl.c), named as the
console names it (x360_shader_key.h), and its compiled shader must be in
the shader pack the build ships (tools/xbox360_shader_pack.py), found as
the console finds it (x360_shader_pack.h), or without a pack, its
compiled file in the folder. A change to the translator that leaves the
shipped shaders behind fails here instead of on the console, where each
missing shader is a compile in the middle of a draw (about 230 ms). Make
the cache again then.

Each translated shader must also be free of the integer operations the
console's compiler has no instructions for (integer_construct): one left
in fails to compile there (error X3618, "integer expression does not
evaluate to a constant") unless the compiler could fold it away, so it
fails here whether or not that shader happened to compile.

	shader_cache_test FOLDER [PACK]
	shader_cache_test --names FOLDER
	shader_cache_test --index FOLDER

--names prints the file names the list's shaders have instead, one a line,
for tools/xbox360_shader_cache.sh to leave out the files no shader in the
list has (a run's leftovers).

--index prints the shader pack's GLSL index for this translator instead
(FOLDER/glsl_index.txt, which tools/xbox360_shader_pack.py puts in the
pack): its identity (X360_SHADER_GLSL_IDENTITY), then for each of the
list's shaders, by GLSL key, its GLSL key, its kind and the key of the
compiled shader its GLSL translates to. With a PACK, its GLSL index must
be this build's and name each of the list's shaders as the translator
does, or the console would translate each shader to find it at start-up
(most of the start-up's shader time), or worse, take another's.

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
#include "x360_shader_pack.h"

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

struct glsl_entry
{
	unsigned long long glsl_key, key;
	int vertex;
};

/* the first integer operation shader model 3 has no instructions for
in a translated shader (x360_glsl.c rewrites the game's), or NULL */
static const char *integer_construct(const char *hlsl)
{
	static const char *const constructs[] =
	{
		" & ", " | ", " ^ ", "<<", ">>", "floatBitsTo", "uintBitsTo", "intBitsTo", "textureSize", "texelFetch",
	};
	size_t index;

	for (index = 0; index < sizeof(constructs) / sizeof(constructs[0]); index++)
	{
		if (strstr(hlsl, constructs[index]))
			return constructs[index];
	}
	return NULL;
}

static int glsl_entry_order(const void *a, const void *b)
{
	const struct glsl_entry *left = a, *right = b;

	if (left->glsl_key != right->glsl_key)
		return left->glsl_key < right->glsl_key ? -1 : 1;
	return left->vertex - right->vertex;
}

int main(int argc, char **argv)
{
	char path[1024];
	unsigned char *list, *pack = NULL;
	long size, at = 8, pack_size = 0, pack_count = 0;
	unsigned long texts = 0, found = 0, missing = 0, glsl_found = 0, glsl_missing = 0, integer = 0;
	int names = argc == 3 && !strcmp(argv[1], "--names");
	int index = argc == 3 && !strcmp(argv[1], "--index");
	const char *folder = names || index ? argv[2] : argv[1];
	const unsigned char *glsl_entries = NULL;
	long glsl_count = -1;
	struct glsl_entry *glsl = NULL;
	size_t glsl_used = 0;

	if (argc != 2 && argc != 3)
	{
		fprintf(stderr, "usage: %s [--names | --index] FOLDER | FOLDER PACK\n", argv[0]);
		return 2;
	}
	if (argc == 3 && !names && !index)
	{
		const char *identity;
		unsigned long identity_length;

		pack = file_read(argv[2], &pack_size);
		pack_count = x360_shader_pack_entries(pack, (unsigned long)pack_size);
		if (pack_count < 0)
		{
			fprintf(stderr, "%s: %s is not a whole shader pack\n", argv[0], argv[2]);
			return 1;
		}
		glsl_count = x360_shader_pack_glsl(pack, (unsigned long)pack_size, &identity, &identity_length,
			&glsl_entries);
		if (glsl_count < 0)
		{
			fprintf(stderr, "%s: %s has no GLSL index (%s/glsl_index.txt)\n", argv[0], argv[2], folder);
			return 1;
		}
		if (identity_length != strlen(X360_SHADER_GLSL_IDENTITY) ||
			memcmp(identity, X360_SHADER_GLSL_IDENTITY, identity_length))
		{
			fprintf(stderr, "%s: %s's GLSL index was made for \"%.*s\", not this build's \"%s\": make it "
				"again (%s --index %s > %s/glsl_index.txt)\n", argv[0], argv[2], (int)identity_length, identity,
				X360_SHADER_GLSL_IDENTITY, argv[0], folder, folder);
			return 1;
		}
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
			unsigned long long key, glsl_key;
			FILE *file;

			if (at + 17 + (long)length > size)
				break;
			text = malloc(length + 1);
			memcpy(text, list + at + 17, length);
			text[length] = '\0';
			at += 17 + (long)length;
			texts++;
			hlsl = x360_glsl_to_hlsl(text, type == GL_VERTEX_SHADER);
			glsl_key = x360_shader_glsl_key(text, type == GL_VERTEX_SHADER);
			free(text);
			if (!hlsl)
				continue;
			key = x360_shader_key(hlsl, type == GL_VERTEX_SHADER);
			if (!names && !index && integer_construct(hlsl))
			{
				if (integer < 10)
					fprintf(stderr, "%s: %s shader %08lx%08lx has \"%s\", which the console's compiler "
						"cannot compile: x360_glsl.c must rewrite it\n", argv[0],
						type == GL_VERTEX_SHADER ? "vertex" : "fragment", (unsigned long)(key >> 32),
						(unsigned long)(key & 0xFFFFFFFFUL), integer_construct(hlsl));
				integer++;
			}
			free(hlsl);
			if (index)
			{
				struct glsl_entry *grown = realloc(glsl, (glsl_used + 1) * sizeof(*glsl));

				if (!grown)
				{
					fprintf(stderr, "%s: out of memory\n", argv[0]);
					return 1;
				}
				glsl = grown;
				glsl[glsl_used].glsl_key = glsl_key;
				glsl[glsl_used].vertex = type == GL_VERTEX_SHADER;
				glsl[glsl_used].key = key;
				glsl_used++;
				continue;
			}
			snprintf(path, sizeof(path), "%s/%08lx%08lx.%s", folder, (unsigned long)(key >> 32),
				(unsigned long)(key & 0xFFFFFFFFUL), type == GL_VERTEX_SHADER ? "vsh" : "psh");
			if (names)
			{
				printf("%s\n", path + strlen(folder) + 1);
				continue;
			}
			if (pack)
			{
				unsigned long length;
				unsigned long long indexed;

				if (x360_shader_pack_find(pack, pack_count, key, type == GL_VERTEX_SHADER, &length))
					found++;
				else
				{
					if (missing < 10)
						fprintf(stderr, "%s: the pack has no %s shader %08lx%08lx of the list\n", argv[0],
							type == GL_VERTEX_SHADER ? "vertex" : "fragment", (unsigned long)(key >> 32),
							(unsigned long)(key & 0xFFFFFFFFUL));
					missing++;
				}
				/* (the GLSL index names the compiled shader the text
				translates to, as the console finds it) */
				if (x360_shader_pack_glsl_find(glsl_entries, glsl_count, glsl_key, type == GL_VERTEX_SHADER,
					&indexed) && indexed == key)
				{
					glsl_found++;
				}
				else
				{
					if (glsl_missing < 10)
						fprintf(stderr, "%s: the pack's GLSL index does not name %s shader %08lx%08lx of the "
							"list\n", argv[0], type == GL_VERTEX_SHADER ? "vertex" : "fragment",
							(unsigned long)(key >> 32), (unsigned long)(key & 0xFFFFFFFFUL));
					glsl_missing++;
				}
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
	if (index)
	{
		size_t entry;

		qsort(glsl, glsl_used, sizeof(*glsl), glsl_entry_order);
		printf("# The shader pack's GLSL index (port/xbox360/src/x360_shader_pack.h): the compiled\n"
			"# shader each GLSL text in shader_cache.bin translates to, by its GLSL key, for the\n"
			"# translator and cache version on the identity line. Made by\n"
			"# port/xbox360/tests/shader_cache_test --index; port/xbox360/tests/run.sh checks it.\n"
			"identity %s\n", X360_SHADER_GLSL_IDENTITY);
		for (entry = 0; entry < glsl_used; entry++)
		{
			if (entry && !glsl_entry_order(&glsl[entry - 1], &glsl[entry]))
				continue;
			printf("%08lx%08lx %s %08lx%08lx\n", (unsigned long)(glsl[entry].glsl_key >> 32),
				(unsigned long)(glsl[entry].glsl_key & 0xFFFFFFFFUL), glsl[entry].vertex ? "vsh" : "psh",
				(unsigned long)(glsl[entry].key >> 32), (unsigned long)(glsl[entry].key & 0xFFFFFFFFUL));
		}
		free(glsl);
		return 0;
	}
	free(pack);
	if (pack_size)
	{
		printf("%s: %lu of the list's %lu shaders are in the pack (%ld shaders), %lu of them in its GLSL index "
			"(%ld shaders, %s)\n", argv[0], found, texts, pack_count, glsl_found, glsl_count,
			X360_SHADER_GLSL_IDENTITY);
		if (glsl_missing)
		{
			fprintf(stderr, "%s: the GLSL index does not name %lu of the list's shaders: the console would "
				"translate each to find it; make the index again (%s --index %s > %s/glsl_index.txt)\n",
				argv[0], glsl_missing, argv[0], folder, folder);
			return 1;
		}
	}
	else
		printf("%s: %lu of the list's %lu shaders have their compiled file\n", argv[0], found, texts);
	if (integer)
	{
		fprintf(stderr, "%s: %lu of the list's shaders keep integer operations\n", argv[0], integer);
		return 1;
	}
	if (missing)
	{
		fprintf(stderr, "%s: %lu shaders would be compiled on the console: make the cache again "
			"(tools/xbox360_shader_cache.sh) after a change to x360_glsl.c or the XDK\n", argv[0], missing);
		return 1;
	}
	return 0;
}
