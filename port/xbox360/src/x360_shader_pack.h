/*
X360_SHADER_PACK.H

The shader pack: every compiled shader that ships with the build in one
file (game:\shader_pack.bin), which the GL layer reads whole once as the
renderer starts (x360_shader_cache.c), so that no shader is a file of its
own to open in play. tools/xbox360_shader_pack.py writes it from the
compiled shaders the generator keeps (port/xbox360/shaders, made by
tools/xbox360_shader_cache.sh); the host check (tests/shader_cache_test.c)
reads it with these same functions.

The layout, big-endian (the console's order):

	header   'XSP1', the entry count, the file's size, the GLSL index's
	         offset in the file (0: none)
	entries  the count of them, sorted by key, then by kind:
	         the key (8 bytes, x360_shader_key.h), the kind (1 vertex,
	         0 pixel), the shader's offset in the file and its size, and
	         its check (FNV-1a, 32 bits, of its bytes)
	shaders  each one's bytes as D3DXCompileShader gave them (its
	         microcode with the constant table in it), each on 16 bytes
	GLSL     the index's identity (its length, then its text, on 4
	index    bytes: X360_SHADER_GLSL_IDENTITY of the build it was made
	         for), its entry count, then the entries, sorted by GLSL
	         key, then by kind: the GLSL key (8 bytes,
	         x360_shader_glsl_key), the kind, and the key of the compiled
	         shader that GLSL translates to (8 bytes)

A shader is found by its key and kind (the same key names a vertex and a
pixel shader apart). A pack that is cut short, or whose entries point
outside it, is not used; a shader whose bytes do not match its check is
not used either (and is compiled on the console, as one not in the pack).
The GLSL index names a shader by the GLSL the game hands over, so that
the console finds it without translating it first; it is used only when
its identity is the build's own (the same translator, x360_glsl.c, and
the same cache version), and a pack without one, or with another's, is
used by the HLSL keys alone, as before. A build from before the index
reads the same pack and passes over it.
*/

#ifndef __X360_SHADER_PACK_H
#define __X360_SHADER_PACK_H

#define X360_SHADER_PACK_MAGIC 0x58535031UL /* 'XSP1' */
#define X360_SHADER_PACK_HEADER_BYTES 16UL
#define X360_SHADER_PACK_ENTRY_BYTES 24UL
#define X360_SHADER_PACK_GLSL_ENTRY_BYTES 20UL
/* (the identity is a line of text; anything far longer is not one) */
#define X360_SHADER_PACK_GLSL_IDENTITY_MAXIMUM_BYTES 256UL
/* (a compiled shader is a few KB; anything far larger is not one) */
#define X360_SHADER_PACK_SHADER_MAXIMUM_BYTES (1024UL * 1024)

static __inline unsigned long x360_shader_pack_word(const unsigned char *at)
{
	return ((unsigned long)at[0] << 24) | ((unsigned long)at[1] << 16) | ((unsigned long)at[2] << 8) |
		(unsigned long)at[3];
}

static __inline unsigned long x360_shader_pack_check(const unsigned char *bytes, unsigned long size)
{
	unsigned long hash = 2166136261UL, index;

	for (index = 0; index < size; index++)
		hash = ((hash ^ bytes[index]) * 16777619UL) & 0xFFFFFFFFUL;
	return hash;
}

/* the pack's entry count, or -1 when it is no pack, or not whole */
static __inline long x360_shader_pack_entries(const unsigned char *pack, unsigned long size)
{
	unsigned long count, index;

	if (!pack || size < X360_SHADER_PACK_HEADER_BYTES || x360_shader_pack_word(pack) != X360_SHADER_PACK_MAGIC ||
		x360_shader_pack_word(pack + 8) != size)
	{
		return -1;
	}
	count = x360_shader_pack_word(pack + 4);
	if (count > (size - X360_SHADER_PACK_HEADER_BYTES) / X360_SHADER_PACK_ENTRY_BYTES)
		return -1;
	for (index = 0; index < count; index++)
	{
		const unsigned char *entry = pack + X360_SHADER_PACK_HEADER_BYTES + index * X360_SHADER_PACK_ENTRY_BYTES;
		unsigned long offset = x360_shader_pack_word(entry + 12), length = x360_shader_pack_word(entry + 16);

		if (!length || length > X360_SHADER_PACK_SHADER_MAXIMUM_BYTES || offset > size || length > size - offset)
			return -1;
	}
	return (long)count;
}

/* a shader's bytes in the pack by its key and kind (count from
x360_shader_pack_entries), NULL when it has none or its check fails */
static __inline const unsigned char *x360_shader_pack_find(const unsigned char *pack, long count,
	unsigned long long key, int vertex, unsigned long *size)
{
	unsigned long key_high = (unsigned long)(key >> 32) & 0xFFFFFFFFUL, key_low = (unsigned long)key & 0xFFFFFFFFUL;
	unsigned long kind = vertex ? 1UL : 0UL;
	long low = 0, high = count - 1;

	*size = 0;
	while (low <= high)
	{
		long middle = low + (high - low) / 2;
		const unsigned char *entry = pack + X360_SHADER_PACK_HEADER_BYTES +
			(unsigned long)middle * X360_SHADER_PACK_ENTRY_BYTES;
		unsigned long entry_high = x360_shader_pack_word(entry), entry_low = x360_shader_pack_word(entry + 4);
		unsigned long entry_kind = x360_shader_pack_word(entry + 8);
		int order = entry_high != key_high ? (entry_high < key_high ? -1 : 1) :
			entry_low != key_low ? (entry_low < key_low ? -1 : 1) :
			entry_kind != kind ? (entry_kind < kind ? -1 : 1) : 0;

		if (order < 0)
			low = middle + 1;
		else if (order > 0)
			high = middle - 1;
		else
		{
			const unsigned char *bytes = pack + x360_shader_pack_word(entry + 12);
			unsigned long length = x360_shader_pack_word(entry + 16);

			if (x360_shader_pack_check(bytes, length) != x360_shader_pack_word(entry + 20))
				return NULL;
			*size = length;
			return bytes;
		}
	}
	return NULL;
}

/* the pack's GLSL index: its entry count, its identity (not NUL-ended,
*identity_length bytes) and its entries, or -1 when the pack has none or
it is not whole (the pack's size from x360_shader_pack_entries) */
static __inline long x360_shader_pack_glsl(const unsigned char *pack, unsigned long size, const char **identity,
	unsigned long *identity_length, const unsigned char **entries)
{
	unsigned long at, length, count;

	*identity = NULL;
	*identity_length = 0;
	*entries = NULL;
	if (!pack || size < X360_SHADER_PACK_HEADER_BYTES)
		return -1;
	at = x360_shader_pack_word(pack + 12);
	if (!at || at % 4 || at < X360_SHADER_PACK_HEADER_BYTES || at > size || size - at < 4)
		return -1;
	length = x360_shader_pack_word(pack + at);
	if (length > X360_SHADER_PACK_GLSL_IDENTITY_MAXIMUM_BYTES || size - at - 4 < ((length + 3) & ~3UL) + 4)
		return -1;
	*identity = (const char *)(pack + at + 4);
	*identity_length = length;
	at += 4 + ((length + 3) & ~3UL);
	count = x360_shader_pack_word(pack + at);
	at += 4;
	if (count > (size - at) / X360_SHADER_PACK_GLSL_ENTRY_BYTES)
		return -1;
	*entries = pack + at;
	return (long)count;
}

/* the key of the compiled shader a GLSL text translates to, by the text's
GLSL key and kind (count and entries from x360_shader_pack_glsl); 0 when
the index has none */
static __inline int x360_shader_pack_glsl_find(const unsigned char *entries, long count,
	unsigned long long glsl_key, int vertex, unsigned long long *key)
{
	unsigned long key_high = (unsigned long)(glsl_key >> 32) & 0xFFFFFFFFUL;
	unsigned long key_low = (unsigned long)glsl_key & 0xFFFFFFFFUL;
	unsigned long kind = vertex ? 1UL : 0UL;
	long low = 0, high = count - 1;

	*key = 0;
	while (low <= high)
	{
		long middle = low + (high - low) / 2;
		const unsigned char *entry = entries + (unsigned long)middle * X360_SHADER_PACK_GLSL_ENTRY_BYTES;
		unsigned long entry_high = x360_shader_pack_word(entry), entry_low = x360_shader_pack_word(entry + 4);
		unsigned long entry_kind = x360_shader_pack_word(entry + 8);
		int order = entry_high != key_high ? (entry_high < key_high ? -1 : 1) :
			entry_low != key_low ? (entry_low < key_low ? -1 : 1) :
			entry_kind != kind ? (entry_kind < kind ? -1 : 1) : 0;

		if (order < 0)
			low = middle + 1;
		else if (order > 0)
			high = middle - 1;
		else
		{
			*key = ((unsigned long long)x360_shader_pack_word(entry + 12) << 32) |
				(unsigned long long)x360_shader_pack_word(entry + 16);
			return 1;
		}
	}
	return 0;
}

#endif
