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

	header   'XSP1', the entry count, the file's size, 0
	entries  the count of them, sorted by key, then by kind:
	         the key (8 bytes, x360_shader_key.h), the kind (1 vertex,
	         0 pixel), the shader's offset in the file and its size, and
	         its check (FNV-1a, 32 bits, of its bytes)
	shaders  each one's bytes as D3DXCompileShader gave them (its
	         microcode with the constant table in it), each on 16 bytes

A shader is found by its key and kind (the same key names a vertex and a
pixel shader apart). A pack that is cut short, or whose entries point
outside it, is not used; a shader whose bytes do not match its check is
not used either (and is compiled on the console, as one not in the pack).
*/

#ifndef __X360_SHADER_PACK_H
#define __X360_SHADER_PACK_H

#define X360_SHADER_PACK_MAGIC 0x58535031UL /* 'XSP1' */
#define X360_SHADER_PACK_HEADER_BYTES 16UL
#define X360_SHADER_PACK_ENTRY_BYTES 24UL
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

#endif
