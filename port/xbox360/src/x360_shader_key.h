/*
X360_SHADER_KEY.H

A compiled shader's name in the cache (x360_shader_cache.c): a hash of the
cache's version, the profile and the HLSL text. Here alone, so that the host
check (tests/shader_cache_test.c) names a shader as the console does.

A shader is also named by its GLSL text (x360_shader_glsl_key), for the
shader pack's GLSL index: the pack says which compiled shader each GLSL
text the game draws with translates to, so that the console finds the
shaders it starts with without translating them (x360_glsl.c, most of the
start-up's shader time). That holds only for the translator the index was
made with, so the index carries the translator it was made by, and the
console uses it only when that is its own (X360_SHADER_GLSL_IDENTITY).
*/

#ifndef __X360_SHADER_KEY_H
#define __X360_SHADER_KEY_H

/* The cache's version, in every key: the profiles the shaders are
compiled for, the compiler's options (x360_gl.c shader_compile), the
file's layout, and the XDK the build links (_XDK_VER, xdk.h: its D3DX
compiler: another XDK's may write other microcode for the same
text). The HLSL text keys the generator (x360_glsl.c) by itself: a change
in what it writes is a new text, so a new key. A file made for another
version is never looked up, and is compiled over. The cache that ships
with the build (port/xbox360/shaders, made by tools/xbox360_shader_cache.sh)
is only as good as this version and the game's shaders: whatever is
missing or stale is compiled on the console as before. Change this when
the profiles, the options or the layout do. */
#define X360_SHADER_STRING(x) #x
#define X360_SHADER_XDK(x) X360_SHADER_STRING(x)
#define X360_SHADER_CACHE_VERSION "gl vs_3_0 ps_3_0 flags=0 XSC1 xdk " X360_SHADER_XDK(_XDK_VER)

/* The translator (x360_glsl.c): FNV-1a, 64 bits, of its text (without
carriage returns), as `tools/xbox360_shader_pack.py stamp` gives it. Every
change to x360_glsl.c changes it, comments too, and the host check
(tests/run.sh) fails until it is set to the file's again and the GLSL index
is made again (port/xbox360/shaders/glsl_index.txt), so a shader pack made
with another translator is never taken at its word: the console translates
each shader to find it, as before. */
#define X360_GLSL_TRANSLATOR "0519e3d7a2291efa"

/* what the shader pack's GLSL index must have been made for: this cache
version (the XDK in it) and this translator */
#define X360_SHADER_GLSL_IDENTITY X360_SHADER_CACHE_VERSION " glsl " X360_GLSL_TRANSLATOR

/* FNV-1a, 64 bits: the version, then the profile (vs_3_0 or ps_3_0), then
the text */
static __inline unsigned long long x360_shader_key(const char *text, int vertex)
{
	unsigned long long hash = 14695981039346656037ULL;
	const unsigned char *at = (const unsigned char *)X360_SHADER_CACHE_VERSION;

	for (; *at; at++)
		hash = (hash ^ *at) * 1099511628211ULL;
	hash = (hash ^ (unsigned char)(vertex ? 'v' : 'p')) * 1099511628211ULL;
	for (at = (const unsigned char *)text; at && *at; at++)
		hash = (hash ^ *at) * 1099511628211ULL;
	return hash;
}

/* FNV-1a, 64 bits: the GLSL identity, then the profile, then the GLSL text */
static __inline unsigned long long x360_shader_glsl_key(const char *text, int vertex)
{
	unsigned long long hash = 14695981039346656037ULL;
	const unsigned char *at = (const unsigned char *)X360_SHADER_GLSL_IDENTITY;

	for (; *at; at++)
		hash = (hash ^ *at) * 1099511628211ULL;
	hash = (hash ^ (unsigned char)(vertex ? 'v' : 'p')) * 1099511628211ULL;
	for (at = (const unsigned char *)text; at && *at; at++)
		hash = (hash ^ *at) * 1099511628211ULL;
	return hash;
}

#endif
