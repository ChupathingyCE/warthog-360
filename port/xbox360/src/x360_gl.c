/*
X360_GL.C

The OpenGL the desktop renderer is written against (port/linux/src/d3d8_gl.c,
the Xbox's Direct3D 8 over OpenGL 4.5, and its texture decoder), on the
console's Direct3D 9. The renderer stays the desktop builds' own; this file
gives it its GL entry points (SDL_GL_GetProcAddress, gl_functions.c), and
x360_glsl.c turns its GLSL into HLSL that the console compiles.

The parts, and how GL's model meets the console's:

- Data. The game's vertices, indices, textures' texels and DXT blocks are
  the Xbox's, little-endian; the console's GPU reads them as they are with
  formats whose endian swap is none (D3DFMT_LE_*, vertex formats with
  GPUENDIAN_NONE). Texels the renderer hands over as GL_BGRA bytes are
  exactly D3DFMT_LE_A8R8G8B8's.
- Buffers keep their bytes in memory of their own; a draw copies the ranges
  it reads into a ring the GPU reads from (write-combined, two frames' worth,
  fenced), and points a vertex or index buffer header at them.
- Render targets. The console draws into EDRAM and resolves into textures.
  Every texture used as a framebuffer attachment has EDRAM of its own
  (allocated once, so switching targets loses nothing), and its texels are
  resolved into it before anything samples it or blits from it.
- Clip space: the renderer asks for glClipControl(GL_UPPER_LEFT,
  GL_ZERO_TO_ONE), which is Direct3D's, so framebuffer coordinates are
  Direct3D's too (row 0 at the top), but for the default framebuffer, whose
  rows GL counts from the bottom (the present blit).
- Programs: a vertex and a fragment shader's HLSL compiled once each; a
  program's uniforms are found in their constant tables, and their values
  kept and set before each draw.

Entry points the renderer calls that are not implemented say so in the log
the first time.
*/

#include <xtl.h>
#include <xgraphics.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL_opengl.h>

#include "x360_port.h"
#include "x360_glsl.h"
#include "x360_shader_key.h"
#include "x360_frame_counters.h"
#include "x360_gpu_reads.h"

/* the device calls a frame makes, counted for the log every 10 seconds
(x360_frame_counters.h); the calls below are the SDK's inline functions */
#define IDirect3DDevice9_SetRenderState(d, s, v) shadow_render_state((d), (s), (v))
#define IDirect3DDevice9_SetSamplerState(d, n, s, v) shadow_sampler_state((d), (n), (s), (v))
#define IDirect3DDevice9_SetTexture(d, n, t) shadow_texture((d), (n), (t))
#define IDirect3DDevice9_SetVertexShaderConstantF(d, r, p, n) shadow_vertex_constants((d), (r), (p), (n))
#define IDirect3DDevice9_SetPixelShaderConstantF(d, r, p, n) shadow_pixel_constants((d), (r), (p), (n))
#define IDirect3DDevice9_SetVertexShader(d, v) shadow_vertex_shader((d), (v))
#define IDirect3DDevice9_SetPixelShader(d, p) shadow_pixel_shader((d), (p))
#define IDirect3DDevice9_SetVertexDeclaration(d, v) shadow_declaration((d), (v))

/* ---------- the device's state, shadowed

A draw sets every render state and sampler state it needs (apply_render_state,
apply_sampler), and nearly all of them are what the device has already, the
last draw's. The SDK's SetRenderState and SetSamplerState each go through a
call table, so a call that would change nothing is not made. The shadow is
forgotten at each present (shadow_forget): whatever the device changed on
its own during a frame is set again in the next one.

The shaders, the vertex declaration, the textures and the shader constants
are shadowed the same way. A draw used to set its vertex shader, its pixel
shader, its declaration and the vertex shader bound to that declaration
every time, and all of a program's constants whenever the program differed
from the last draw's (a register set to the value it already had included):
in a 4-player split screen game on Blood Gulch, 3 shader sets and 46
constant registers a draw. A texture freed and another made at the same
address would look the same, so a texture is forgotten as its Direct3D
texture is released (shadow_texture_forget). */
#define SHADOW_RENDER_STATES (D3DRS_MAX / 4 + 1)
#define SHADOW_SAMPLER_STATES (D3DSAMP_MAX / 4 + 1)
#define SHADOW_SAMPLERS 32

static struct
{
	DWORD render_state[SHADOW_RENDER_STATES];
	unsigned char render_state_known[SHADOW_RENDER_STATES];
	DWORD sampler_state[SHADOW_SAMPLERS][SHADOW_SAMPLER_STATES];
	unsigned char sampler_state_known[SHADOW_SAMPLERS][SHADOW_SAMPLER_STATES];
	D3DVIEWPORT9 viewport;
	BOOL viewport_known;
	D3DVertexShader *vertex_shader;
	D3DPixelShader *pixel_shader;
	D3DVertexDeclaration *declaration;
	BOOL vertex_shader_known, pixel_shader_known, declaration_known;
	D3DBaseTexture *texture[SHADOW_SAMPLERS];
	unsigned char texture_known[SHADOW_SAMPLERS];
	/* the constant registers' values the device has: those below the count
	are known */
	float vertex_constants[256][4];
	float pixel_constants[256][4];
	int vertex_constants_known, pixel_constants_known;
} shadow;

/* (the program whose constants the device holds: programs, below) */
static struct program *constants_program;

/* Everything known of the device forgotten: the shadow, and which
program's constants the device holds. Whatever changed the device's
constants without the shadow (a fill clear's color, the final pass)
cannot be taken for a program's by the next draw. */
static void shadow_forget(void)
{
	memset(&shadow, 0, sizeof(shadow));
	constants_program = NULL;
}

static void shadow_render_state(D3DDevice *device, D3DRENDERSTATETYPE state, DWORD value)
{
	unsigned long slot = (unsigned long)state / 4;

	if (slot < SHADOW_RENDER_STATES && (unsigned long)state % 4 == 0)
	{
		if (shadow.render_state_known[slot] && shadow.render_state[slot] == value)
			return;
		shadow.render_state_known[slot] = 1;
		shadow.render_state[slot] = value;
	}
	X360_COUNT(render_states, 1);
	D3DDevice_SetRenderState(device, state, value);
}

static void shadow_sampler_state(D3DDevice *device, DWORD sampler, D3DSAMPLERSTATETYPE state, DWORD value)
{
	unsigned long slot = (unsigned long)state / 4;

	if (sampler < SHADOW_SAMPLERS && slot < SHADOW_SAMPLER_STATES && (unsigned long)state % 4 == 0)
	{
		if (shadow.sampler_state_known[sampler][slot] && shadow.sampler_state[sampler][slot] == value)
			return;
		shadow.sampler_state_known[sampler][slot] = 1;
		shadow.sampler_state[sampler][slot] = value;
	}
	X360_COUNT(sampler_states, 1);
	D3DDevice_SetSamplerState(device, sampler, state, value);
}

static void shadow_vertex_shader(D3DDevice *device, D3DVertexShader *shader)
{
	if (shadow.vertex_shader_known && shadow.vertex_shader == shader)
		return;
	shadow.vertex_shader_known = TRUE;
	shadow.vertex_shader = shader;
	X360_COUNT(shaders, 1);
	D3DDevice_SetVertexShader(device, shader);
}

static void shadow_pixel_shader(D3DDevice *device, D3DPixelShader *shader)
{
	if (shadow.pixel_shader_known && shadow.pixel_shader == shader)
		return;
	shadow.pixel_shader_known = TRUE;
	shadow.pixel_shader = shader;
	X360_COUNT(shaders, 1);
	D3DDevice_SetPixelShader(device, shader);
}

static void shadow_declaration(D3DDevice *device, D3DVertexDeclaration *declaration)
{
	if (shadow.declaration_known && shadow.declaration == declaration)
		return;
	shadow.declaration_known = TRUE;
	shadow.declaration = declaration;
	X360_COUNT(declarations, 1);
	D3DDevice_SetVertexDeclaration(device, declaration);
}

static void shadow_texture(D3DDevice *device, DWORD sampler, D3DBaseTexture *texture)
{
	if (sampler < SHADOW_SAMPLERS)
	{
		if (shadow.texture_known[sampler] && shadow.texture[sampler] == texture)
			return;
		shadow.texture_known[sampler] = 1;
		shadow.texture[sampler] = texture;
	}
	X360_COUNT(textures, 1);
	D3DDevice_SetTexture_Inline(device, sampler, texture);
}

/* a Direct3D texture about to be released: no sampler is known to have it
(another may be made at its address) */
static void shadow_texture_forget(const void *texture)
{
	int sampler;

	if (!texture)
		return;
	for (sampler = 0; sampler < SHADOW_SAMPLERS; sampler++)
	{
		if (shadow.texture[sampler] == texture)
			shadow.texture_known[sampler] = 0;
	}
}

/* Constant registers [first, first + count): set on the device where their
values differ from the ones it has, in runs. A register past the known ones
is always set, and the known ones grow only from a run that starts within
them, so they stay one range from 0. */
/* (a register's 4 words the same, bit for bit: memcmp's answer without its call) */
static __inline__ BOOL constant_same(const float *a, const float *b)
{
	const unsigned long *x = (const unsigned long *)a, *y = (const unsigned long *)b;

	return x[0] == y[0] && x[1] == y[1] && x[2] == y[2] && x[3] == y[3];
}

static void shadow_constants(D3DDevice *device, BOOL pixel, UINT first, const float *values, UINT count)
{
	float (*known)[4] = pixel ? shadow.pixel_constants : shadow.vertex_constants;
	int *known_count = pixel ? &shadow.pixel_constants_known : &shadow.vertex_constants_known;
	UINT index = 0;

	if (first + count > 256)
	{
		/* (not the layer's: set as asked, and nothing kept) */
		if (pixel)
		{
			X360_COUNT(pixel_constants, count);
			D3DDevice_SetPixelShaderConstantF(device, first, values, count);
		}
		else
		{
			X360_COUNT(vertex_constants, count);
			D3DDevice_SetVertexShaderConstantF(device, first, values, count);
		}
		*known_count = 0;
		return;
	}
	while (index < count)
	{
		UINT start, end;

		/* (a run of registers the device already has) */
		while (index < count && (int)(first + index) < *known_count &&
			constant_same(known[first + index], values + index * 4))
		{
			index++;
		}
		if (index == count)
			break;
		start = index;
		/* (then a run that differs, or is not known) */
		end = start + 1;
		while (end < count && ((int)(first + end) >= *known_count ||
			!constant_same(known[first + end], values + end * 4)))
		{
			end++;
		}
		if (pixel)
		{
			X360_COUNT(pixel_constants, end - start);
			D3DDevice_SetPixelShaderConstantF(device, first + start, values + start * 4, end - start);
		}
		else
		{
			X360_COUNT(vertex_constants, end - start);
			D3DDevice_SetVertexShaderConstantF(device, first + start, values + start * 4, end - start);
		}
		memcpy(known[first + start], values + start * 4, sizeof(float) * 4 * (end - start));
		if ((int)(first + start) <= *known_count && (int)(first + end) > *known_count)
			*known_count = (int)(first + end);
		index = end;
	}
}

static void shadow_vertex_constants(D3DDevice *device, UINT first, const float *values, UINT count)
{
	shadow_constants(device, FALSE, first, values, count);
}

static void shadow_pixel_constants(D3DDevice *device, UINT first, const float *values, UINT count)
{
	shadow_constants(device, TRUE, first, values, count);
}

static void shadow_viewport(D3DDevice *device, const D3DVIEWPORT9 *viewport)
{
	if (shadow.viewport_known && !memcmp(&shadow.viewport, viewport, sizeof(*viewport)))
		return;
	shadow.viewport_known = TRUE;
	shadow.viewport = *viewport;
	IDirect3DDevice9_SetViewport(device, viewport);
}

/* A render target set: the device gives itself the target's whole size as
its viewport and scissor rectangle, so the viewport the shadow has is no
longer the device's (the scissor rectangle is set at every draw). Every
SetRenderTarget and SetDepthStencilSurface below goes through these. */
static void shadow_render_target(D3DDevice *device, DWORD index, D3DSurface *surface)
{
	shadow.viewport_known = FALSE;
	D3DDevice_SetRenderTarget(device, index, surface);
}

static void shadow_depth_stencil(D3DDevice *device, D3DSurface *surface)
{
	shadow.viewport_known = FALSE;
	D3DDevice_SetDepthStencilSurface(device, surface);
}
#define IDirect3DDevice9_SetRenderTarget(d, i, s) shadow_render_target((d), (i), (s))
#define IDirect3DDevice9_SetDepthStencilSurface(d, s) shadow_depth_stencil((d), (s))
#define IDirect3DDevice9_SetStreamSource(d, n, b, o, s) (X360_COUNT(streams, 1), \
	D3DDevice_SetStreamSource_Inline((d), (n), (b), (o), (s)))
#define IDirect3DDevice9_SetIndices(d, i) (X360_COUNT(index_buffers, 1), D3DDevice_SetIndices((d), (i)))
#define IDirect3DDevice9_DrawVertices(d, t, s, n) (x360_count_draw(), D3DDevice_DrawVertices((d), (t), (s), (n)))
#define IDirect3DDevice9_DrawIndexedVertices(d, t, b, s, n) (x360_count_draw(), \
	D3DDevice_DrawIndexedVertices((d), (t), (b), (s), (n)))
#define IDirect3DDevice9_ClearF(d, f, r, c, z, s) (X360_COUNT(clears, 1), D3DDevice_ClearF((d), (f), (r), (c), (z), (s)))
#define IDirect3DDevice9_Resolve(d, f, r, t, p, l, s, c, z, st, pa) (X360_COUNT(resolves, 1), \
	D3DDevice_Resolve((d), (f), (r), (t), (p), (l), (s), (c), (z), (st), (pa)))

/* (d3dx9mesh.h's, which OXDK360's C stand-in for d3dx9.h leaves out with the
mesh functions: the drive's shader cache hands its bytes over in one) */
HRESULT WINAPI D3DXCreateBuffer(DWORD NumBytes, LPD3DXBUFFER *ppBuffer);

#define FIRST_USE() first_use(__func__)

/* ---------- the log */

static void first_use(const char *name)
{
	static const char *seen[160];
	static int seen_count;
	int index;

	for (index = 0; index < seen_count; index++)
	{
		if (seen[index] == name)
			return;
	}
	if (seen_count < (int)(sizeof(seen) / sizeof(seen[0])))
		seen[seen_count++] = name;
	x360_log("gl: %s (not implemented)", name);
}

/* Developer-tool switches (game:\gl.txt: one word each). A normal build never
reads the file, so every switch stays off. */
static struct
{
	BOOL loaded;
	unsigned long white_units, zclear_draw, flush_window_every, epilogue, first_indices;
	BOOL deindex_swap, topdown, deindex, index_le, vertex_swap, packed_float, rebind, simple_world, copy_vertices, skip_based, skip_unbased, depth_always, no_mips, equal_as_lequal, no_draws, constant_stream, no_resolves, log_draws, clear_red, green, no_cull, no_depth, no_blend, probe, dump;
	/* log_frame=N: every draw and clear of frame N; dump_at=N: the picture
	of frame N too; skip_program=N: that program's draws left out */
	unsigned long log_frame, dump_at;
	GLuint skip_programs[16];
	/* dump_draw=K (with dump_at=N): the draw target's picture after draw K
	of frame N, to game:\\draw<K>.raw */
	unsigned long dump_draws[16];
	int dump_draw_count;
	int skip_program_count;
} debug;

static void debug_load(void)
{
#ifdef HALO_CONSOLE_DEBUG_TOOLS
	FILE *file;
	char word[64];

	if (debug.loaded)
		return;
	debug.loaded = TRUE;
	file = fopen("game:\\gl.txt", "rb");
	if (!file)
		return;
	while (fscanf(file, "%63s", word) == 1)
	{
		if (!strcmp(word, "no_draws")) debug.no_draws = TRUE;
		if (!strcmp(word, "constant_stream")) debug.constant_stream = TRUE;
		if (!strcmp(word, "no_resolves")) debug.no_resolves = TRUE;
		if (!strcmp(word, "log_draws")) debug.log_draws = TRUE;
		if (!strcmp(word, "clear_red")) debug.clear_red = TRUE;
		if (!strcmp(word, "green")) debug.green = TRUE;
		if (!strcmp(word, "no_cull")) debug.no_cull = TRUE;
		if (!strcmp(word, "no_depth")) debug.no_depth = TRUE;
		if (!strcmp(word, "no_blend")) debug.no_blend = TRUE;
		if (!strcmp(word, "probe")) debug.probe = TRUE;
		if (!strcmp(word, "dump")) debug.dump = TRUE;
		if (!strcmp(word, "lequal")) debug.equal_as_lequal = TRUE;
		if (!strcmp(word, "no_mips")) debug.no_mips = TRUE;
		if (!strcmp(word, "depth_always")) debug.depth_always = TRUE;
		if (!strcmp(word, "skip_based")) debug.skip_based = TRUE;
		if (!strcmp(word, "copy_vertices")) debug.copy_vertices = TRUE;
		if (!strcmp(word, "simple_world")) debug.simple_world = TRUE;
		if (!strcmp(word, "rebind")) debug.rebind = TRUE;
		if (!strcmp(word, "packed_float")) debug.packed_float = TRUE;
		if (!strcmp(word, "index_le")) debug.index_le = TRUE;
		if (!strcmp(word, "deindex")) debug.deindex = TRUE;
		if (!strcmp(word, "topdown")) debug.topdown = TRUE;
		if (!strcmp(word, "deindex_swap")) debug.deindex_swap = TRUE;
		if (!strcmp(word, "vertex_swap")) debug.vertex_swap = TRUE;
		if (!strcmp(word, "skip_unbased")) debug.skip_unbased = TRUE;
		sscanf(word, "zclear_draw=%lu", &debug.zclear_draw);
		sscanf(word, "flush_window_every=%lu", &debug.flush_window_every);
		sscanf(word, "epilogue=%lu", &debug.epilogue);
		sscanf(word, "first_indices=%lu", &debug.first_indices);
		{
			unsigned long unit;

			if (sscanf(word, "white_unit=%lu", &unit) == 1 && unit < 32)
				debug.white_units |= 1UL << unit;
		}
		sscanf(word, "log_frame=%lu", &debug.log_frame);
		if (debug.dump_draw_count < 16 && sscanf(word, "dump_draw=%lu", &debug.dump_draws[debug.dump_draw_count]) == 1)
			debug.dump_draw_count++;
		if (sscanf(word, "dump_at=%lu", &debug.dump_at) == 1)
			debug.dump = TRUE;
		if (debug.skip_program_count < 16 &&
			sscanf(word, "skip_program=%u", &debug.skip_programs[debug.skip_program_count]) == 1)
		{
			debug.skip_program_count++;
		}
	}
	fclose(file);
	x360_log("gl: debug switches: draws %s, constant stream %s, resolves %s",
		debug.no_draws ? "off" : "on", debug.constant_stream ? "on" : "off", debug.no_resolves ? "off" : "on");
#else
	debug.loaded = TRUE;
#endif
}

/* ---------- limits */

#define MAXIMUM_OBJECTS 8192
#define TEXTURE_UNITS 16
#define ATTRIBUTES 16
/* (the lists the vertex declarations and bound shaders are kept in) */
#define CACHE_BUCKETS 256
#define BINDINGS 16
#define MAXIMUM_LEVELS 14
#define RING_VERTEX_SIZE (24 * 1024 * 1024)
#define RING_INDEX_SIZE (4 * 1024 * 1024)
/* EDRAM: 10 MB in tiles of 5,120 bytes; the screen's back buffer is in the
first (x360_video.c's 1280x720, without depth) */
#define EDRAM_TILES 2048

/* ---------- objects */

enum
{
	_object_none,
	_object_texture,
	_object_buffer,
	_object_framebuffer,
	_object_renderbuffer,
	_object_sampler,
	_object_shader,
	_object_program,
	_object_query,
	_object_vertex_array,
};

struct texture
{
	GLenum target;
	GLenum internal_format;
	unsigned long width, height, depth;
	int levels;              /* the console texture's */
	int defined_levels;      /* levels given texels (highest + 1) */
	D3DBaseTexture *d3d;
	D3DFORMAT format;
	BOOL compressed;
	/* sampler state (GL texture parameters) */
	GLint min_filter, mag_filter, wrap_s, wrap_t, wrap_r, base_level, max_level;
	GLfloat border[4], lod_bias, anisotropy;
	/* a framebuffer attachment: its EDRAM, and whether it holds pixels the
	texture does not yet */
	D3DSurface *surface;
	BOOL depth_format;
	BOOL unresolved;
	/* a target's EDRAM tiles, and whether they are its own (handed back
	when it goes: edram_release) rather than another's it shares; whether
	another target drew there since (edram_claim), whether its texture holds
	pixels a resolve gave it, and whether "no EDRAM" was logged for it */
	DWORD edram_base, edram_tiles;
	BOOL edram_own, edram_lost, resolved_once, edram_refused;
	/* physical bytes Direct3D took for d3d (counted by x360_phys_account) */
	unsigned long phys;
	int phys_kind;
	/* its console texture's bytes, about (texture_memory) */
	unsigned long bytes;
};

/* a buffer's bytes are where the GPU reads them: physical memory of its own
(XPhysicalAlloc), or memory it is an alias of (console_gl_buffer_alias: the
Xbox window, whose vertices the GPU reads in place) */
struct buffer
{
	unsigned char *data;
	unsigned long size;
	BOOL alias;
	/* counts the changes to its bytes (glBufferData, glBufferSubData, a
	map, an alias): indices copied once a frame are reused while it holds */
	unsigned long generation;
};

struct framebuffer
{
	GLuint color;
	GLuint depth;
	GLint color_level;
};

struct renderbuffer
{
	GLenum format;
	unsigned long width, height;
};

struct sampler
{
	GLint min_filter, mag_filter, wrap_s, wrap_t, wrap_r;
	GLfloat border[4], lod_bias, anisotropy;
};

struct shader
{
	GLenum type;
	char *source;
	char *hlsl;
	void *code;              /* ID3DXBuffer */
	LPD3DXCONSTANTTABLE constants;
	D3DVertexShader *vertex;
	D3DPixelShader *pixel;
	BOOL compiled;
	/* the vertex shader's inputs: bit n, location n */
	unsigned long inputs, packed_inputs;
	/* the programs it is attached to; deleted (glDeleteShader) it goes
	when it is in none */
	int attachments;
	BOOL deleted;
};

#define MAXIMUM_UNIFORMS 64

struct uniform
{
	char name[32];
	/* registers in each stage, or -1 */
	int vertex_register, pixel_register;
	int count;               /* registers (vectors) */
	BOOL sampler;
	int sampler_register;    /* the pixel shader's sampler */
	GLint unit;              /* a sampler's texture unit (glUniform1i) */
	int slot;                /* the unit's target it samples: 2D, 3D, cube */
};

struct program
{
	GLuint vertex, fragment;
	BOOL linked;
	struct uniform uniforms[MAXIMUM_UNIFORMS];
	int uniform_count;
	/* the constants' values, set before each draw */
	float vertex_constants[256][4];
	float pixel_constants[256][4];
	int vertex_constant_count, pixel_constant_count;
	/* the registers whose values changed since the device last had them
	(uniform_set; low past high for none): a draw sends those, or all of
	them when the device holds another program's (constants_program) */
	int vertex_dirty_low, vertex_dirty_high, pixel_dirty_low, pixel_dirty_high;
	char log[512];
	/* deleted while in use (glDeleteProgram): it goes when another is */
	BOOL deleted;
};

struct query
{
	D3DQuery *d3d;
	BOOL issued;
	DWORD result;
	BOOL available;
};

struct object
{
	int type;
	void *data;
};

static struct object objects[MAXIMUM_OBJECTS];
static GLuint next_name = 1;

static GLuint object_new(int type, void *data)
{
	GLuint name;

	for (name = next_name; name < MAXIMUM_OBJECTS; name++)
	{
		if (objects[name].type == _object_none)
			break;
	}
	if (name >= MAXIMUM_OBJECTS)
	{
		for (name = 1; name < MAXIMUM_OBJECTS && objects[name].type != _object_none; name++)
			;
		if (name >= MAXIMUM_OBJECTS)
		{
			x360_log("gl: out of object names");
			return 0;
		}
	}
	objects[name].type = type;
	objects[name].data = data;
	next_name = name + 1;
	return name;
}

static void *object_get(GLuint name, int type)
{
	if (!name || name >= MAXIMUM_OBJECTS || objects[name].type != type)
		return NULL;
	return objects[name].data;
}

static void generate(GLsizei count, GLuint *names, int type, size_t size)
{
	GLsizei index;

	for (index = 0; index < count; index++)
	{
		void *data = size ? calloc(1, size) : NULL;

		names[index] = object_new(type, data);
		/* (no name left: the object is not kept without one) */
		if (!names[index])
			free(data);
	}
}

/* ---------- state */

struct attribute
{
	BOOL enabled;
	GLint size;
	GLenum type;
	BOOL normalized, integer;
	GLuint relative_offset;
	GLuint binding;
	float value[4];
};

struct binding
{
	GLuint buffer;
	GLintptr offset;
	GLsizei stride;
};

static struct
{
	D3DDevice *device;
	BOOL ready;
	/* bindings */
	GLuint array_buffer, element_buffer, copy_write_buffer;
	GLenum active_unit;
	GLuint textures[TEXTURE_UNITS][3];   /* 2D, 3D, cube */
	GLuint samplers[TEXTURE_UNITS];
	GLuint draw_framebuffer, read_framebuffer;
	GLuint renderbuffer;
	GLuint program;
	struct attribute attributes[ATTRIBUTES];
	struct binding bindings[BINDINGS];
	/* fixed-function state */
	BOOL blend, depth_test, stencil_test, cull_face, scissor_test, polygon_offset_fill;
	GLenum blend_source, blend_destination, blend_source_alpha, blend_destination_alpha;
	GLenum blend_equation;
	float blend_color[4];
	GLenum depth_func;
	BOOL depth_mask;
	GLenum stencil_func, stencil_fail, stencil_zfail, stencil_zpass;
	GLint stencil_reference;
	GLuint stencil_mask, stencil_write_mask;
	GLenum cull_mode, front_face;
	BOOL color_mask[4];
	GLint viewport[4], scissor[4];
	double depth_near, depth_far;
	float polygon_offset_factor, polygon_offset_units;
	GLenum polygon_mode;
	float clear_color[4];
	double clear_depth;
	GLint clear_stencil;
	/* the bound console targets (what is in EDRAM's render state) */
	D3DSurface *bound_color, *bound_depth;
	BOOL bound_screen;
	/* EDRAM handed out: tiles from here up */
	DWORD edram_next;
	/* the GPU rings */
	unsigned char *vertex_ring, *index_ring;
	unsigned long vertex_ring_offset, index_ring_offset;
	DWORD frame_fences[2];
	int frame_half;
	/* the frame being built, from 1 (never 0 in its low 16 bits: x360_gpu_reads.h) */
	unsigned long frame_number;
	/* vertex declarations made, by their elements' hash
	(declaration_get) */
	struct declaration_cache *declarations[CACHE_BUCKETS];
	/* the present blit's shaders */
	D3DVertexShader *blit_vertex;
	D3DPixelShader *blit_pixel;
	D3DPixelShader *fill_pixel;
	D3DPixelShader *green_pixel;
	D3DVertexShader *simple_vertex, *topdown_vertex;
	struct texture *presented;
	D3DVertexDeclaration *blit_declaration;
	unsigned long frame;
	unsigned long draws;
} gl;

static void state_defaults(void)
{
	int index;

	gl.blend_source = GL_ONE;
	gl.blend_destination = GL_ZERO;
	gl.blend_source_alpha = GL_ONE;
	gl.blend_destination_alpha = GL_ZERO;
	gl.blend_equation = GL_FUNC_ADD;
	gl.depth_func = GL_LESS;
	gl.depth_mask = TRUE;
	gl.stencil_func = GL_ALWAYS;
	gl.stencil_fail = gl.stencil_zfail = gl.stencil_zpass = GL_KEEP;
	gl.stencil_mask = gl.stencil_write_mask = 0xffffffff;
	gl.cull_mode = GL_BACK;
	gl.front_face = GL_CCW;
	gl.color_mask[0] = gl.color_mask[1] = gl.color_mask[2] = gl.color_mask[3] = TRUE;
	gl.depth_near = 0.0;
	gl.depth_far = 1.0;
	gl.polygon_mode = GL_FILL;
	gl.clear_depth = 1.0;
	for (index = 0; index < ATTRIBUTES; index++)
	{
		gl.attributes[index].value[3] = 1.0f;
		gl.attributes[index].binding = (GLuint)index;
		gl.attributes[index].size = 4;
		gl.attributes[index].type = GL_FLOAT;
	}
}

/* ---------- the device */

static const char blit_vertex_source[] =
	"struct output { float4 position : POSITION; float2 uv : TEXCOORD0; };\n"
	"output main(float4 position : POSITION, float2 uv : TEXCOORD0)\n"
	"{ output result; result.position = position; result.uv = uv; return result; }\n";
/* a clear of some color channels (the fog screen's of alpha alone): a quad
of the clear color (c0) drawn under the color write mask, since the
console's clear has no mask */
static const char fill_pixel_source[] =
	"float4 color : register(c0);\n"
	"float4 main(float2 uv : TEXCOORD0) : COLOR { return color; }\n";
static const char blit_pixel_source[] =
	"sampler2D source : register(s0);\n"
	"float4 main(float2 uv : TEXCOORD0) : COLOR { return tex2D(source, uv); }\n";

static BOOL gl_ready(void)
{
	void *code;

	if (gl.ready)
		return TRUE;
	gl.device = x360_video_device();
	if (!gl.device)
		return FALSE;
	state_defaults();
	gl.frame_number = 1;
	gl.vertex_ring = x360_phys_alloc(X360_PHYS_OTHER, RING_VERTEX_SIZE, PAGE_READWRITE | PAGE_WRITECOMBINE);
	gl.index_ring = x360_phys_alloc(X360_PHYS_OTHER, RING_INDEX_SIZE, PAGE_READWRITE | PAGE_WRITECOMBINE);
	if (!gl.vertex_ring || !gl.index_ring)
	{
		x360_log("gl: cannot allocate the vertex and index rings");
		return FALSE;
	}
	/* (after the screen's back buffer: 1280x720, 32 bits, no depth) */
	gl.edram_next = XGSurfaceSize(1280, 720, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE);
	code = x360_video_compile(blit_vertex_source, "vs_3_0", NULL);
	if (code)
	{
		gl.blit_vertex = D3DDevice_CreateVertexShader(x360_video_shader_code(code));
		x360_video_shader_free(code);
	}
	code = x360_video_compile("float4 main() : COLOR { return float4(0.0, 1.0, 0.0, 1.0); }\n", "ps_3_0", NULL);
	if (code)
	{
		gl.green_pixel = D3DDevice_CreatePixelShader(x360_video_shader_code(code));
		x360_video_shader_free(code);
	}
	code = x360_video_compile("float4 c[4] : register(c0);\n"
		"float4 main(float4 p : TEXCOORD0) : POSITION\n"
		"{ return float4(dot(p.xyz, c[0].xyz) + c[0].w, dot(p.xyz, c[1].xyz) + c[1].w,\n"
		"dot(p.xyz, c[2].xyz) + c[2].w, dot(p.xyz, c[3].xyz) + c[3].w); }\n", "vs_3_0", NULL);
	if (code)
	{
		gl.simple_vertex = D3DDevice_CreateVertexShader(x360_video_shader_code(code));
		x360_video_shader_free(code);
	}
	code = x360_video_compile("float4 main(float4 p : TEXCOORD0) : POSITION\n"
		"{ return float4((p.x - 60.0) / 80.0, (p.y + 100.0) / 80.0, 0.5, 1.0); }\n", "vs_3_0", NULL);
	if (code)
	{
		gl.topdown_vertex = D3DDevice_CreateVertexShader(x360_video_shader_code(code));
		x360_video_shader_free(code);
	}
	code = x360_video_compile(blit_pixel_source, "ps_3_0", NULL);
	if (code)
	{
		gl.blit_pixel = D3DDevice_CreatePixelShader(x360_video_shader_code(code));
		x360_video_shader_free(code);
	}
	code = x360_video_compile(fill_pixel_source, "ps_3_0", NULL);
	if (code)
	{
		gl.fill_pixel = D3DDevice_CreatePixelShader(x360_video_shader_code(code));
		x360_video_shader_free(code);
	}
	{
		static const D3DVERTEXELEMENT9 elements[] =
		{
			{ 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
			{ 0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
			D3DDECL_END()
		};

		gl.blit_declaration = D3DDevice_CreateVertexDeclaration(elements);
	}
	/* the shaders that ship with the build, read in one go before the game
	makes them all (its start-up warming, xgpu_shader_cache_warm) */
	x360_shader_cache_open();
	gl.ready = TRUE;
	x360_log("gl: ready (EDRAM from tile %lu, rings %u MB and %u MB)", (unsigned long)gl.edram_next,
		RING_VERTEX_SIZE >> 20, RING_INDEX_SIZE >> 20);
	/* (the shader cache's version: tools/xbox360_shader_cache.sh reads the
	XDK from it, for the host's check of the cache) */
	x360_log("gl: shader cache version: %s", X360_SHADER_CACHE_VERSION);
	return TRUE;
}

/* ---------- the frame's costs, for the log every few seconds */

static struct
{
	LARGE_INTEGER frequency;
	DWORD last_report;
	unsigned long frames, draws, idle_waits, fence_waits, ring_bytes, textures_deleted;
	/* (textures dropped for memory, and ones made again after they could not be) */
	unsigned long textures_dropped, textures_reloaded;
	double idle_wait_ms, fence_wait_ms, frame_ms;
	/* (time inside the GL layer: draws, texture and buffer uploads, the
	present's resolve and blit) */
	double draw_ms, texture_ms, buffer_ms, present_ms;
	/* (a draw's parts: its program, samplers and state; its indices read
	and copied; its vertex streams; the device's draw call) */
	double prepare_ms, index_ms, vertices_ms, issue_ms;
	/* (occlusion queries: begun, ended, read) */
	double query_ms;
	unsigned long queries, query_spins;
	LARGE_INTEGER frame_start;
} stats;

/* The timers are the console developer tools' (HALO_CONSOLE_DEBUG_TOOLS):
without them no draw, query or upload reads the clock, and the log every few
seconds is not written. */
#ifdef HALO_CONSOLE_DEBUG_TOOLS
#define STATS_NOW(start) QueryPerformanceCounter(&(start))
#define STATS_COUNT(counter) ((counter)++)
#else
#define STATS_NOW(start) ((start).QuadPart = 0)
#define STATS_COUNT(counter) ((void)0)
#endif

static double stats_ms_since(LARGE_INTEGER start)
{
#ifndef HALO_CONSOLE_DEBUG_TOOLS
	(void)start;
	return 0.0;
#else
	LARGE_INTEGER now;

	if (!stats.frequency.QuadPart)
		QueryPerformanceFrequency(&stats.frequency);
	QueryPerformanceCounter(&now);
	return (double)(now.QuadPart - start.QuadPart) * 1000.0 / (double)stats.frequency.QuadPart;
#endif
}

static void gpu_idle_wait(void)
{
	LARGE_INTEGER start;

	STATS_NOW(start);
	IDirect3DDevice9_BlockUntilIdle(gl.device);
	stats.idle_waits++;
	stats.idle_wait_ms += stats_ms_since(start);
}

/* ---------- rings: draw data the GPU reads, two frames' worth */

/* (the frame's copies of indices that may be reused, by number: a new one
at each present and whenever a ring wraps, which forgets them all) */
static unsigned long index_reuse_epoch = 1;

static void *ring_reserve(unsigned char *ring, unsigned long ring_size, unsigned long *offset, unsigned long size)
{
	unsigned long half = ring_size / 2;
	unsigned long start = gl.frame_half * half;
	unsigned long aligned = (*offset + 31) & ~31UL;

	if (aligned < start)
		aligned = start;
	if (aligned + size > start + half)
	{
		/* (this frame's half is full: the oldest data in it is the frame
		before last's, which its fence has seen through) */
		static BOOL warned;

		if (!warned)
		{
			warned = TRUE;
			x360_log("gl: a frame's draw data passed %lu MB; the ring wraps", half >> 20);
		}
		gpu_idle_wait();
		aligned = start;
		/* (what this frame copied before is written over now) */
		index_reuse_epoch++;
		if (size > half)
			return NULL;
	}
	*offset = aligned + size;
	stats.ring_bytes += size;
	if (ring == gl.index_ring)
		X360_COUNT(index_bytes, size);
	else
		X360_COUNT(ring_bytes, size);
	return ring + aligned;
}

/* bytes copied into a ring with aligned 32-bit stores: the rings are
write-combined memory, which the C library's copy fills many times more
slowly (and where a misaligned wide store faults); destination is a
reservation's (32-byte aligned) */
static void ring_copy(void *destination, const void *source, unsigned long size)
{
	unsigned long *to = destination;
	unsigned long words = size / 4, index;
	const unsigned char *tail;

	if (!((UINT_PTR)source & 3))
	{
		const unsigned long *from = source;

		for (index = 0; index + 4 <= words; index += 4)
		{
			unsigned long a = from[index], b = from[index + 1], c = from[index + 2], d = from[index + 3];

			to[index] = a;
			to[index + 1] = b;
			to[index + 2] = c;
			to[index + 3] = d;
		}
		for (; index < words; index++)
			to[index] = from[index];
	}
	else
	{
		const unsigned char *from = source;

		for (index = 0; index < words; index++, from += 4)
			to[index] = ((unsigned long)from[0] << 24) | ((unsigned long)from[1] << 16) |
				((unsigned long)from[2] << 8) | from[3];
	}
	/* (the last bytes of a size not a multiple of 4, one at a time) */
	tail = (const unsigned char *)source + words * 4;
	for (index = words * 4; index < size; index++)
		((unsigned char *)destination)[index] = *tail++;
}

/* ---------- buffer storage */

/* storage the GPU may still read: freed once the frame that last used it
is done (rings_next_frame) */
#define RETIRED_MAXIMUM 256

static struct
{
	void *storage[2][RETIRED_MAXIMUM];
	unsigned long size[2][RETIRED_MAXIMUM];
	int count[2];
} retired;

/* Large storage the GPU is done with, kept for the next buffer of the same
size. The game's renderer (d3d8_gl.c) orphans its 8 MB stream buffer and
2 MB index buffer every frame, which was 10 MB of XPhysicalAlloc and
XPhysicalFree a frame; each one now takes the storage the same buffer gave
back two frames before, so nothing more is held than before. At most
SPARE_MAXIMUM are kept (two frames of orphaning); low memory
(texture_memory_check) gives them back, and so does a refused allocation
before it asks again. */
#define SPARE_SMALLEST (1024 * 1024)
#define SPARE_MAXIMUM 4

static struct
{
	void *storage[SPARE_MAXIMUM];
	unsigned long size[SPARE_MAXIMUM];
	int count;
} spares;

static void storage_free_now(void *storage)
{
	if (storage)
		x360_phys_free(storage);
}

/* storage the GPU is done with: a spare, or freed */
static void storage_release(void *storage, unsigned long size)
{
	if (!storage)
		return;
	if (size >= SPARE_SMALLEST && spares.count < SPARE_MAXIMUM)
	{
		spares.storage[spares.count] = storage;
		spares.size[spares.count] = size;
		spares.count++;
		return;
	}
	storage_free_now(storage);
}

static void spares_free(void)
{
	while (spares.count)
	{
		spares.count--;
		storage_free_now(spares.storage[spares.count]);
	}
}

static void storage_retire(void *storage, unsigned long size)
{
	int half = gl.frame_half;

	if (!storage)
		return;
	if (retired.count[half] == RETIRED_MAXIMUM)
	{
		/* (more than a frame can hold: wait for the GPU, then free them) */
		int index;

		gpu_idle_wait();
		for (index = 0; index < retired.count[half]; index++)
			storage_release(retired.storage[half][index], retired.size[half][index]);
		retired.count[half] = 0;
	}
	retired.storage[half][retired.count[half]] = storage;
	retired.size[half][retired.count[half]] = size;
	retired.count[half]++;
}

static void *storage_allocate(unsigned long size)
{
	void *storage;
	int index;

	if (!size)
		size = 1;
	for (index = 0; size >= SPARE_SMALLEST && index < spares.count; index++)
	{
		if (spares.size[index] == size)
		{
			storage = spares.storage[index];
			spares.count--;
			spares.storage[index] = spares.storage[spares.count];
			spares.size[index] = spares.size[spares.count];
			X360_COUNT(buffer_storage_reuses, 1);
			return storage;
		}
	}
	X360_COUNT(buffer_storage_made, 1);
	storage = x360_phys_alloc(X360_PHYS_BUFFER, size, PAGE_READWRITE | (size >= 1024 * 1024 ? MEM_LARGE_PAGES : 0));
	if (!storage && spares.count)
	{
		spares_free();
		storage = x360_phys_alloc(X360_PHYS_BUFFER, size, PAGE_READWRITE | (size >= 1024 * 1024 ? MEM_LARGE_PAGES : 0));
	}
	return storage;
}

/* the CPU's writes to [data, data + size) out of its cache, for the GPU */
static void storage_flush(const void *data, unsigned long size)
{
	unsigned long line = (unsigned long)(UINT_PTR)data & ~127UL;
	unsigned long end = (unsigned long)(UINT_PTR)data + size;

	for (; line < end; line += 128)
		__asm__ volatile ("dcbst 0, %0" : : "r"(line) : "memory");
	__asm__ volatile ("sync" : : : "memory");
}

static void texture_release(struct texture *texture);

/* The textures' memory. The game's textures are copied into console
textures of their own (unlike the native renderer's, which draw from the
game's memory in place), and the shared texture cache keeps one until it
hasn't been drawn for half a minute (port/linux/src/xbox_textures.c). A map
that streams many textures through the game's texture cache (The Silent
Cartographer) made new ones faster than that gave them back, until
textures could not be made (drawn flat) and then nothing could. Between
frames, while the textures are over their budget or memory runs low, the
ones not drawn lately are dropped (sooner each time it doesn't help), and a
texture that could not be made has everything idle dropped and is made again
the next time it is drawn. While textures keep failing, that is done at
most every few frames, and its log lines at most every ten seconds. */
#define TEXTURE_MEMORY_BUDGET_MB 192
#define TEXTURE_MEMORY_LOW_FREE_MB 24
#define TEXTURE_MEMORY_CHECK_FRAMES 30
#define TEXTURE_MEMORY_FAILED_MAXIMUM 64
#define TEXTURE_MEMORY_FAILED_INTERVAL_FRAMES 10
#define TEXTURE_MEMORY_LOG_MS 10000

/* port/linux/src/xgpu.h's: the shared texture cache's */
unsigned long xgpu_texture_cache_drop_idle(unsigned long frames);
void xgpu_texture_cache_reload(GLuint texture);
unsigned long xgpu_texture_cache_reload_missing(int (*missing)(GLuint texture));

/* a log line at most every ten seconds; the next one says how many were held back */
struct log_limit
{
	DWORD last;
	unsigned long held;
};

static BOOL log_limit_due(struct log_limit *limit)
{
	DWORD now = GetTickCount();

	if (limit->last && now - limit->last < TEXTURE_MEMORY_LOG_MS)
	{
		limit->held++;
		return FALSE;
	}
	limit->last = now ? now : 1;
	return TRUE;
}

static struct
{
	/* every console texture's bytes (Direct3D's measure or the estimate,
	whichever is more), but the render targets': the texture cache can't
	drop those */
	unsigned long bytes;
	/* how many checks in a row have found the textures over (0 to 2) */
	int pressure;
	struct log_limit dropped_log, failed_log, cannot_make_log;
	/* the frame the last textures that could not be made were handled */
	unsigned long failed_frame;
	/* the textures that could not be made since the last check */
	GLuint failed[TEXTURE_MEMORY_FAILED_MAXIMUM];
	int failed_count;
	BOOL failed_overflow;
} texture_memory;

/* (how long a texture must not have been drawn to be dropped: about ten
seconds, then two while it keeps being over; after a texture could not be
made, any not drawn this frame or the last) */
#define TEXTURE_MEMORY_IDLE_FRAMES_FIRST 600
#define TEXTURE_MEMORY_IDLE_FRAMES_AGAIN 120
#define TEXTURE_MEMORY_IDLE_FRAMES_FAILED 1

/* about what a console texture takes: its levels' texels, a page at least */
static unsigned long texture_bytes_estimate(unsigned long width, unsigned long height, unsigned long depth,
	int levels, int faces, BOOL compressed, BOOL dxt1)
{
	unsigned long bytes = 0;
	int level;

	for (level = 0; level < levels; level++)
	{
		unsigned long w = width >> level ? width >> level : 1;
		unsigned long h = height >> level ? height >> level : 1;
		unsigned long d = depth >> level ? depth >> level : 1;

		if (compressed)
			bytes += (w + 3) / 4 * ((h + 3) / 4) * (dxt1 ? 8 : 16) * d;
		else
			bytes += w * h * 4 * d;
	}
	bytes *= (unsigned long)faces;
	return (bytes + 4095) & ~4095UL;
}

static void texture_memory_failed(GLuint name, unsigned long width, unsigned long height)
{
	int index;

	for (index = 0; index < texture_memory.failed_count; index++)
	{
		if (texture_memory.failed[index] == name)
			return;
	}
	if (texture_memory.failed_count == TEXTURE_MEMORY_FAILED_MAXIMUM)
	{
		texture_memory.failed_overflow = TRUE;
		return;
	}
	if (!texture_memory.failed_count && log_limit_due(&texture_memory.failed_log))
	{
		x360_log("gl: out of memory for textures: a %lux%lu one could not be made (%lu MB of textures, "
			"%lu more times since the last line); dropping the ones not drawn lately, it is made again soon",
			width, height, texture_memory.bytes >> 20, texture_memory.failed_log.held);
		texture_memory.failed_log.held = 0;
	}
	texture_memory.failed[texture_memory.failed_count++] = name;
}

static void retired_textures_free(int half);

/* a texture the cache holds that has no console texture (it could not be made) */
static int texture_missing(GLuint name)
{
	struct texture *texture = object_get(name, _object_texture);

	return texture && !texture->d3d && !texture->depth_format && !texture->surface;
}

/* the texture's bytes taken off the textures' count */
static void texture_memory_uncount(struct texture *texture)
{
	texture_memory.bytes -= texture->bytes < texture_memory.bytes ? texture->bytes : texture_memory.bytes;
	texture->bytes = 0;
}

/* between frames: the textures back under their budget, and the ones that
could not be made made again */
static void texture_memory_check(void)
{
	unsigned long bytes_before = texture_memory.bytes;
	unsigned long free_mb, frames, dropped;
	BOOL failed = texture_memory.failed_count > 0 || texture_memory.failed_overflow;
	int index;

	if (!failed && gl.frame % TEXTURE_MEMORY_CHECK_FRAMES)
		return;
	/* (while textures keep failing, the wait for the GPU below only every
	few frames) */
	if (failed && texture_memory.failed_frame &&
		gl.frame - texture_memory.failed_frame < TEXTURE_MEMORY_FAILED_INTERVAL_FRAMES)
	{
		return;
	}
	{
		MEMORYSTATUS status;

		GlobalMemoryStatus(&status);
		free_mb = (unsigned long)(status.dwAvailPhys >> 20);
	}
	if (!failed && texture_memory.bytes <= (unsigned long)TEXTURE_MEMORY_BUDGET_MB << 20 &&
		free_mb >= TEXTURE_MEMORY_LOW_FREE_MB)
	{
		texture_memory.pressure = 0;
		return;
	}
	if (texture_memory.pressure < 2)
		texture_memory.pressure++;
	/* (the spare buffer storage first: it is given back for nothing) */
	spares_free();
	frames = failed ? TEXTURE_MEMORY_IDLE_FRAMES_FAILED : texture_memory.pressure == 1 ?
		TEXTURE_MEMORY_IDLE_FRAMES_FIRST : TEXTURE_MEMORY_IDLE_FRAMES_AGAIN;
	dropped = xgpu_texture_cache_drop_idle(frames);
	stats.textures_dropped += dropped;
	if (failed)
	{
		/* (what was dropped freed now, not two frames on: the GPU is done
		with every frame's textures, and no sampler is left on one) */
		gpu_idle_wait();
		for (index = 0; index < TEXTURE_UNITS; index++)
			IDirect3DDevice9_SetTexture(gl.device, (DWORD)index, NULL);
		retired_textures_free(0);
		retired_textures_free(1);
		/* (more failed than were listed: every texture without its console
		texture is made again) */
		if (texture_memory.failed_overflow)
		{
			stats.textures_reloaded += xgpu_texture_cache_reload_missing(texture_missing);
		}
		else
		{
			for (index = 0; index < texture_memory.failed_count; index++)
				xgpu_texture_cache_reload(texture_memory.failed[index]);
			stats.textures_reloaded += (unsigned long)texture_memory.failed_count;
		}
		texture_memory.failed_count = 0;
		texture_memory.failed_overflow = FALSE;
		texture_memory.failed_frame = gl.frame ? gl.frame : 1;
	}
	if (dropped && log_limit_due(&texture_memory.dropped_log))
	{
		x360_log("gl: dropped %lu textures not drawn in %lu frames (%lu MB of textures, budget %lu MB; %lu MB free; "
			"%lu more drops since the last line)", dropped, frames, bytes_before >> 20,
			(unsigned long)TEXTURE_MEMORY_BUDGET_MB, free_mb, texture_memory.dropped_log.held);
		texture_memory.dropped_log.held = 0;
	}
}

#define RETIRED_TEXTURES_MAXIMUM 256

static struct
{
	struct texture *textures[2][RETIRED_TEXTURES_MAXIMUM];
	int count[2];
} retired_textures;

static void retired_textures_free(int half)
{
	int index;

	for (index = 0; index < retired_textures.count[half]; index++)
	{
		texture_release(retired_textures.textures[half][index]);
		free(retired_textures.textures[half][index]);
	}
	retired_textures.count[half] = 0;
}

static void texture_retire(struct texture *texture)
{
	int half = gl.frame_half;

	if (!gl.ready)
	{
		texture_release(texture);
		free(texture);
		return;
	}
	if (retired_textures.count[half] == RETIRED_TEXTURES_MAXIMUM)
	{
		gpu_idle_wait();
		retired_textures_free(half);
	}
	retired_textures.textures[half][retired_textures.count[half]++] = texture;
}

static void shader_release(struct shader *shader)
{
	if (shader->vertex)
		D3DVertexShader_Release(shader->vertex);
	if (shader->pixel)
		D3DPixelShader_Release(shader->pixel);
	if (shader->constants)
		shader->constants->lpVtbl->Release(shader->constants);
	if (shader->code)
		((LPD3DXBUFFER)shader->code)->lpVtbl->Release((LPD3DXBUFFER)shader->code);
	free(shader->source);
	free(shader->hlsl);
	free(shader);
}

#define RETIRED_SHADERS_MAXIMUM 256

static struct
{
	struct shader *shaders[2][RETIRED_SHADERS_MAXIMUM];
	int count[2];
} retired_shaders;

static void retired_shaders_free(int half)
{
	int index;

	for (index = 0; index < retired_shaders.count[half]; index++)
		shader_release(retired_shaders.shaders[half][index]);
	retired_shaders.count[half] = 0;
}

/* (a shader a draw may have set: released once the GPU is done with it) */
static void shader_retire(struct shader *shader)
{
	int half = gl.frame_half;

	if (!gl.ready)
	{
		shader_release(shader);
		return;
	}
	if (retired_shaders.count[half] == RETIRED_SHADERS_MAXIMUM)
	{
		gpu_idle_wait();
		retired_shaders_free(half);
	}
	retired_shaders.shaders[half][retired_shaders.count[half]++] = shader;
}

static void rings_next_frame(void)
{
	gl.frame_fences[gl.frame_half] = IDirect3DDevice9_InsertFence(gl.device);
	gl.frame_half ^= 1;
	if (gl.frame_fences[gl.frame_half])
	{
		LARGE_INTEGER start;

		STATS_NOW(start);
		D3DDevice_BlockOnFence(gl.frame_fences[gl.frame_half]);
		stats.fence_waits++;
		stats.fence_wait_ms += stats_ms_since(start);
	}
	/* (storage retired two frames ago: the GPU is done with it) */
	retired_textures_free(gl.frame_half);
	retired_shaders_free(gl.frame_half);
	{
		int index;

		for (index = 0; index < retired.count[gl.frame_half]; index++)
			storage_release(retired.storage[gl.frame_half][index], retired.size[gl.frame_half][index]);
		retired.count[gl.frame_half] = 0;
	}
	gl.vertex_ring_offset = gl.frame_half * (RING_VERTEX_SIZE / 2);
	gl.index_ring_offset = gl.frame_half * (RING_INDEX_SIZE / 2);
	gl.frame_number++;
	if (!(unsigned short)gl.frame_number)
		gl.frame_number++;
}

/* ---------- the window's memory read in place (x360_gpu_reads.h)

The game's D3D8 layer asks about a resource before a lock writes it
(halo_resource_busy and halo_resource_wait, xbox360_gpu_hooks.c): busy
while a frame whose draws read it in place is not through on the GPU. The
frame being built always is; the last frame is until its fence has passed;
older frames were waited for when their ring half was taken again
(rings_next_frame). */

extern unsigned int xbox_address_space_base;

static unsigned long window_offset(const void *data)
{
	return (unsigned long)((unsigned int)(UINT_PTR)data - xbox_address_space_base) - 0x80000000UL;
}

static void reads_mark(const void *data, unsigned long size)
{
	x360_gpu_reads_mark(window_offset(data), size, (unsigned short)gl.frame_number);
}

BOOL x360_gl_active(void)
{
	return gl.device != NULL;
}

unsigned long x360_gl_memory_read_frame(const void *data, unsigned long size)
{
	return x360_gpu_reads_newest(window_offset(data), size, (unsigned short)gl.frame_number);
}

BOOL x360_gl_frame_done(unsigned long frame)
{
	unsigned short current = (unsigned short)gl.frame_number;

	if (!frame || !gl.device)
		return TRUE;
	if ((unsigned short)frame == current)
		return FALSE;
	if ((unsigned short)frame == (unsigned short)(current - 1))
	{
		DWORD fence = gl.frame_fences[gl.frame_half ^ 1];

		return !fence || !D3DDevice_IsFencePending(fence);
	}
	return TRUE;
}

void x360_gl_frame_wait(unsigned long frame)
{
	LARGE_INTEGER start;

	if (x360_gl_frame_done(frame))
		return;
	STATS_NOW(start);
	if ((unsigned short)frame == (unsigned short)gl.frame_number)
	{
		/* (this frame's draws so far) */
		DWORD fence = IDirect3DDevice9_InsertFence(gl.device);

		if (fence)
			D3DDevice_BlockOnFence(fence);
	}
	else
		D3DDevice_BlockOnFence(gl.frame_fences[gl.frame_half ^ 1]);
	stats.fence_waits++;
	stats.fence_wait_ms += stats_ms_since(start);
	X360_COUNT(lock_waits, 1);
}

/* ---------- textures */

static GLuint *bound_texture_slot(GLenum target)
{
	int unit = (int)gl.active_unit;

	if (unit < 0 || unit >= TEXTURE_UNITS)
		unit = 0;
	switch (target)
	{
	case GL_TEXTURE_3D: return &gl.textures[unit][1];
	case GL_TEXTURE_CUBE_MAP:
	case GL_TEXTURE_CUBE_MAP_POSITIVE_X: case GL_TEXTURE_CUBE_MAP_NEGATIVE_X:
	case GL_TEXTURE_CUBE_MAP_POSITIVE_Y: case GL_TEXTURE_CUBE_MAP_NEGATIVE_Y:
	case GL_TEXTURE_CUBE_MAP_POSITIVE_Z: case GL_TEXTURE_CUBE_MAP_NEGATIVE_Z:
		return &gl.textures[unit][2];
	default: return &gl.textures[unit][0];
	}
}

static struct texture *bound_texture(GLenum target)
{
	return object_get(*bound_texture_slot(target), _object_texture);
}

static void texture_defaults(struct texture *texture)
{
	texture->min_filter = GL_NEAREST_MIPMAP_LINEAR;
	texture->mag_filter = GL_LINEAR;
	texture->wrap_s = texture->wrap_t = texture->wrap_r = GL_REPEAT;
	texture->max_level = 1000;
	texture->anisotropy = 1.0f;
}

static void edram_release(struct texture *texture);

static void texture_release(struct texture *texture)
{
	texture_memory_uncount(texture);
	edram_release(texture);
	if (texture->phys)
		x360_phys_account(texture->phys_kind, -(long)texture->phys);
	texture->phys = 0;
	texture->phys_kind = X360_PHYS_TEXTURE;
	shadow_texture_forget(texture->d3d);
	if (texture->d3d)
		IDirect3DResource9_Release((D3DResource *)texture->d3d);
	if (texture->surface)
		IDirect3DResource9_Release((D3DResource *)texture->surface);
	texture->d3d = NULL;
	texture->surface = NULL;
	texture->defined_levels = 0;
}

static int full_levels(unsigned long width, unsigned long height, unsigned long depth)
{
	int levels = 1;

	while ((width > 1 || height > 1 || depth > 1) && levels < MAXIMUM_LEVELS)
	{
		width = width > 1 ? width / 2 : 1;
		height = height > 1 ? height / 2 : 1;
		depth = depth > 1 ? depth / 2 : 1;
		levels++;
	}
	return levels;
}

/* the console format for a GL internal format and the data's format and
type; 0 if there is none */
static D3DFORMAT console_format(GLenum internal, GLenum format, GLenum type, BOOL *compressed)
{
	*compressed = FALSE;
	switch (internal)
	{
	case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
	case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
		*compressed = TRUE;
		return (D3DFORMAT)MAKELEFMT(D3DFMT_LIN_DXT1);
	case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
		*compressed = TRUE;
		return (D3DFORMAT)MAKELEFMT(D3DFMT_LIN_DXT2);
	case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
		*compressed = TRUE;
		return (D3DFORMAT)MAKELEFMT(D3DFMT_LIN_DXT4);
	default:
		break;
	}
	/* (the renderer's other textures are RGBA8, given as BGRA or RGBA
	bytes) */
	(void)type;
	if (format == GL_RGBA)
		return (D3DFORMAT)MAKELEFMT(D3DFMT_LIN_A8B8G8R8);
	return (D3DFORMAT)MAKELEFMT(D3DFMT_LIN_A8R8G8B8);
}

/* what Direct3D took for the texture just made: the drop in free memory */
static void texture_count_phys(struct texture *texture, unsigned long before)
{
	unsigned long after = x360_phys_avail();

	texture->phys = before > after ? before - after : 0;
	if (texture->phys)
		x360_phys_account(X360_PHYS_TEXTURE, (long)texture->phys);
}

/* (re)makes the console texture for this size and format */
static BOOL texture_allocate(struct texture *texture, GLenum target, GLenum internal, unsigned long width,
	unsigned long height, unsigned long depth, D3DFORMAT format, BOOL compressed)
{
	int levels = full_levels(width, height, target == GL_TEXTURE_3D ? depth : 1);
	HRESULT result;
	unsigned long phys_before;

	if (texture->d3d && texture->width == width && texture->height == height && texture->depth == depth &&
		texture->format == format && texture->target == target)
	{
		return TRUE;
	}
	texture_release(texture);
	texture->target = target;
	texture->internal_format = internal;
	texture->width = width;
	texture->height = height;
	texture->depth = depth;
	texture->format = format;
	texture->compressed = compressed;
	texture->levels = levels;
	texture->depth_format = internal == GL_DEPTH24_STENCIL8 || internal == GL_DEPTH_COMPONENT24 ||
		internal == GL_DEPTH_COMPONENT;
	if (texture->depth_format)
		return TRUE;
	phys_before = x360_phys_avail();
	if (target == GL_TEXTURE_3D)
		result = IDirect3DDevice9_CreateVolumeTexture(gl.device, width, height, depth, levels, 0, format, 0,
			(D3DVolumeTexture **)&texture->d3d, NULL);
	else if (target == GL_TEXTURE_CUBE_MAP)
		result = IDirect3DDevice9_CreateCubeTexture(gl.device, width, levels, 0, format, 0,
			(D3DCubeTexture **)&texture->d3d, NULL);
	else
		result = IDirect3DDevice9_CreateTexture(gl.device, width, height, levels, 0, format, 0,
			(D3DTexture **)&texture->d3d, NULL);
	if (FAILED(result) || !texture->d3d)
	{
		if (log_limit_due(&texture_memory.cannot_make_log))
		{
			x360_log("gl: cannot make a %lux%lux%lu texture (format 0x%08lx, 0x%08lx; %lu more since the last line)",
				width, height, depth, (unsigned long)format, (unsigned long)result,
				texture_memory.cannot_make_log.held);
			texture_memory.cannot_make_log.held = 0;
			x360_phys_failure("texture", width * height * (depth ? depth : 1));
		}
		texture->d3d = NULL;
		return FALSE;
	}
	texture_count_phys(texture, phys_before);
	texture->bytes = texture_bytes_estimate(width, height, target == GL_TEXTURE_3D ? depth : 1, levels,
		target == GL_TEXTURE_CUBE_MAP ? 6 : 1, compressed, format == (D3DFORMAT)MAKELEFMT(D3DFMT_LIN_DXT1));
	if (texture->bytes < texture->phys)
		texture->bytes = texture->phys;
	texture_memory.bytes += texture->bytes;
	return TRUE;
}

static unsigned long level_size(unsigned long size, int level)
{
	size >>= level;
	return size ? size : 1;
}

/* copies texels into a level: rows of row_bytes, rows of blocks for a
compressed format */
static void texture_upload_timed(struct texture *texture, GLenum target, int level, unsigned long x,
	unsigned long y, unsigned long width, unsigned long height, unsigned long depth, const void *data, GLenum format);

static void texture_upload(struct texture *texture, GLenum target, int level, unsigned long x, unsigned long y,
	unsigned long width, unsigned long height, unsigned long depth, const void *data, GLenum format)
{
	LARGE_INTEGER start;

	unsigned long long ticks = x360_ticks();

	STATS_NOW(start);
	texture_upload_timed(texture, target, level, x, y, width, height, depth, data, format);
	stats.texture_ms += stats_ms_since(start);
	X360_COUNT(texture_bytes, width * height * (depth ? depth : 1) * (texture->compressed ? 1 : 4));
	X360_COUNT(texture_uploads, 1);
	x360_frame_counters.device_ticks += x360_ticks() - ticks;
}

static void texture_upload_timed(struct texture *texture, GLenum target, int level, unsigned long x,
	unsigned long y, unsigned long width, unsigned long height, unsigned long depth, const void *data, GLenum format)
{
	unsigned long block = texture->compressed ? 4 : 1;
	unsigned long bytes_per_block = texture->compressed ? (texture->format == (D3DFORMAT)MAKELEFMT(D3DFMT_LIN_DXT1) ?
		8 : 16) : 4;
	unsigned long rows = (height + block - 1) / block;
	unsigned long row_bytes = (width + block - 1) / block * bytes_per_block;
	unsigned long slice, row;
	const unsigned char *source = data;
	unsigned long level_width, level_height, level_depth;

	if (!texture->d3d || !data || level < 0 || level >= texture->levels)
		return;
	(void)format;
	/* (texels outside the level are not the texture's to write: such an
	upload is left out whole, since its rows would not line up cut short) */
	level_width = level_size(texture->width, level);
	level_height = level_size(texture->height, level);
	level_depth = texture->target == GL_TEXTURE_3D ? level_size(texture->depth, level) : 1;
	if (texture->compressed)
	{
		level_width = (level_width + 3) & ~3UL;
		level_height = (level_height + 3) & ~3UL;
	}
	if (x > level_width || width > level_width - x || y > level_height || height > level_height - y ||
		(depth ? depth : 1) > level_depth)
	{
		static struct log_limit outside_log;

		if (log_limit_due(&outside_log))
		{
			x360_log("gl: an upload of %lux%lux%lu at %lu,%lu is outside level %d (%lux%lux%lu); left out "
				"(%lu more since the last line)", width, height, depth ? depth : 1, x, y, level, level_width,
				level_height, level_depth, outside_log.held);
			outside_log.held = 0;
		}
		return;
	}
	for (slice = 0; slice < (depth ? depth : 1); slice++)
	{
		D3DLOCKED_RECT locked;
		D3DLOCKED_BOX box;
		unsigned char *destination;
		unsigned long pitch;

		if (texture->target == GL_TEXTURE_3D)
		{
			if (slice == 0)
			{
				box.pBits = NULL;
				if (FAILED(IDirect3DVolumeTexture9_LockBox((D3DVolumeTexture *)texture->d3d, (UINT)level, &box, NULL,
					0)) || !box.pBits)
				{
					return;
				}
			}
			destination = (unsigned char *)box.pBits + slice * box.SlicePitch;
			pitch = box.RowPitch;
		}
		else if (texture->target == GL_TEXTURE_CUBE_MAP)
		{
			locked.pBits = NULL;
			if (FAILED(IDirect3DCubeTexture9_LockRect((D3DCubeTexture *)texture->d3d,
				(D3DCUBEMAP_FACES)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X), (UINT)level, &locked, NULL, 0)) ||
				!locked.pBits)
			{
				return;
			}
			destination = locked.pBits;
			pitch = locked.Pitch;
		}
		else
		{
			locked.pBits = NULL;
			if (FAILED(IDirect3DTexture9_LockRect((D3DTexture *)texture->d3d, (UINT)level, &locked, NULL, 0)) ||
				!locked.pBits)
			{
				return;
			}
			destination = locked.pBits;
			pitch = locked.Pitch;
		}
		destination += (y / block) * pitch + (x / block) * bytes_per_block;
		for (row = 0; row < rows; row++)
		{
			memcpy(destination + row * pitch, source, row_bytes);
			source += row_bytes;
		}
		if (texture->target == GL_TEXTURE_CUBE_MAP)
			IDirect3DCubeTexture9_UnlockRect((D3DCubeTexture *)texture->d3d,
				(D3DCUBEMAP_FACES)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X), (UINT)level);
		else if (texture->target != GL_TEXTURE_3D)
			IDirect3DTexture9_UnlockRect((D3DTexture *)texture->d3d, (UINT)level);
	}
	if (texture->target == GL_TEXTURE_3D)
		IDirect3DVolumeTexture9_UnlockBox((D3DVolumeTexture *)texture->d3d, (UINT)level);
	if (level + 1 > texture->defined_levels)
		texture->defined_levels = level + 1;
}

static GLenum texture_target_of(GLenum target)
{
	if (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z)
		return GL_TEXTURE_CUBE_MAP;
	return target;
}

static void image(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLsizei depth,
	GLenum format, GLenum type, const void *pixels, BOOL compressed_call)
{
	struct texture *texture = bound_texture(target);
	BOOL compressed;
	D3DFORMAT console;
	GLenum whole = texture_target_of(target);

	if (!texture || !gl_ready())
		return;
	console = compressed_call ? console_format((GLenum)internal, 0, 0, &compressed) :
		console_format((GLenum)internal, format, type, &compressed);
	if (level == 0)
	{
		/* (a render target's texture: its texels come from EDRAM) */
		if (!texture_allocate(texture, whole, (GLenum)internal, (unsigned long)width, (unsigned long)height,
			(unsigned long)(depth ? depth : 1), console, compressed))
		{
			texture_memory_failed(*bound_texture_slot(whole), (unsigned long)width, (unsigned long)height);
			return;
		}
	}
	if (pixels)
		texture_upload(texture, target, level, 0, 0, (unsigned long)width, (unsigned long)height,
			whole == GL_TEXTURE_3D ? (unsigned long)depth : 1, pixels, format);
	else if (level + 1 > texture->defined_levels)
		texture->defined_levels = level + 1;
}

/* averages a level into the next, for A8R8G8B8 textures (glGenerateMipmap) */
static void generate_mipmaps(struct texture *texture)
{
	int level;

	if (!texture->d3d || texture->compressed || texture->target != GL_TEXTURE_2D)
	{
		FIRST_USE();
		return;
	}
	for (level = 1; level < texture->levels; level++)
	{
		D3DLOCKED_RECT above, below;
		unsigned long width = level_size(texture->width, level), height = level_size(texture->height, level);
		unsigned long above_width = level_size(texture->width, level - 1);
		unsigned long above_height = level_size(texture->height, level - 1);
		unsigned long x, y;

		IDirect3DTexture9_LockRect((D3DTexture *)texture->d3d, (UINT)(level - 1), &above, NULL, D3DLOCK_READONLY);
		IDirect3DTexture9_LockRect((D3DTexture *)texture->d3d, (UINT)level, &below, NULL, 0);
		for (y = 0; y < height; y++)
		{
			for (x = 0; x < width; x++)
			{
				unsigned long sum[4] = { 0, 0, 0, 0 };
				int dx, dy, channel;
				unsigned char *out = (unsigned char *)below.pBits + y * below.Pitch + x * 4;

				for (dy = 0; dy < 2; dy++)
				for (dx = 0; dx < 2; dx++)
				{
					unsigned long sx = x * 2 + dx < above_width ? x * 2 + dx : above_width - 1;
					unsigned long sy = y * 2 + dy < above_height ? y * 2 + dy : above_height - 1;
					const unsigned char *in = (const unsigned char *)above.pBits + sy * above.Pitch + sx * 4;

					for (channel = 0; channel < 4; channel++)
						sum[channel] += in[channel];
				}
				for (channel = 0; channel < 4; channel++)
					out[channel] = (unsigned char)((sum[channel] + 2) / 4);
			}
		}
		IDirect3DTexture9_UnlockRect((D3DTexture *)texture->d3d, (UINT)(level - 1));
		IDirect3DTexture9_UnlockRect((D3DTexture *)texture->d3d, (UINT)level);
	}
	texture->defined_levels = texture->levels;
}

/* ---------- EDRAM: a framebuffer attachment's surface */

/* The color targets in EDRAM. The screen's back buffer, the 3D view's color
and its depth fill 2,160 of the 2,048 tiles at 1280x720 (the depth shares
the back buffer's, below), so a further screen-sized target (the scope's
zoom, the screen effects) has no room of its own. It shares a color
target's tiles instead: binding either one resolves the other's pixels into
its texture first, and puts its own back from its texture (edram_claim).
Before, it got no surface at all, and its draws went into whatever target
was bound last: the zoom's passes read and wrote the 3D view at once
(stripes), and the camouflage copy, which the game draws upside down,
landed in the 3D view. */
#define EDRAM_TARGETS 64
static struct texture *edram_targets[EDRAM_TARGETS];

static void blit_quad(struct texture *source, float u0, float v0, float u1, float v1, float x0, float y0, float x1,
	float y1, unsigned long width, unsigned long height, BOOL linear, BOOL to_screen);
static void texture_resolve(struct texture *texture);

static void edram_forget(struct texture *texture)
{
	int index;

	for (index = 0; index < EDRAM_TARGETS; index++)
	{
		if (edram_targets[index] == texture)
			edram_targets[index] = NULL;
	}
}

static void edram_remember(struct texture *texture)
{
	int index;

	for (index = 0; index < EDRAM_TARGETS; index++)
	{
		if (!edram_targets[index])
		{
			edram_targets[index] = texture;
			return;
		}
	}
	x360_log("gl: more than %d color targets in EDRAM: the last is not tracked", EDRAM_TARGETS);
}

/* the color target whose tiles a new one of these tiles shares, when EDRAM
is full: the smallest that holds it, of those with tiles of their own */
static struct texture *edram_share(DWORD tiles)
{
	struct texture *best = NULL;
	int index;

	for (index = 0; index < EDRAM_TARGETS; index++)
	{
		struct texture *other = edram_targets[index];

		if (other && other->edram_tiles >= tiles && other->edram_base != 0 &&
			(!best || other->edram_tiles < best->edram_tiles))
			best = other;
	}
	return best;
}

static BOOL edram_overlap(const struct texture *a, const struct texture *b)
{
	return a->edram_base < b->edram_base + b->edram_tiles && b->edram_base < a->edram_base + a->edram_tiles;
}

/* Tiles handed back. The game frees its targets and makes new ones when
display.shadow_resolution or the screen's scale changes (the menus' Video
Setup). Their tiles used to stay taken, so after a change or two the new
shadow maps had to share another target's tiles (each shadow then resolved
and put back the whole 3D view), and a target too large to share got none:
its draws went into the target bound last, over the 3D view's top left
corner (warthog-360#70). A released target's own tiles now go back here,
and a new target takes the smallest range that holds it before the tiles
past gl.edram_next. */
#define EDRAM_FREE_RANGES 32
static struct
{
	DWORD base, tiles;
} edram_free[EDRAM_FREE_RANGES];
static int edram_free_count;
/* the target that has the screen's back buffer's tiles (one may) */
static struct texture *edram_screen_holder;

static BOOL edram_take(DWORD tiles, DWORD *base)
{
	int index, best = -1;

	for (index = 0; index < edram_free_count; index++)
	{
		if (edram_free[index].tiles >= tiles && (best < 0 || edram_free[index].tiles < edram_free[best].tiles))
			best = index;
	}
	if (best >= 0)
	{
		*base = edram_free[best].base;
		edram_free[best].base += tiles;
		edram_free[best].tiles -= tiles;
		if (!edram_free[best].tiles)
			edram_free[best] = edram_free[--edram_free_count];
		return TRUE;
	}
	if (gl.edram_next + tiles > EDRAM_TILES)
		return FALSE;
	*base = gl.edram_next;
	gl.edram_next += tiles;
	return TRUE;
}

static void edram_give_back(DWORD base, DWORD tiles)
{
	int index;
	BOOL merged = TRUE;

	if (!tiles)
		return;
	/* (joined with the free ranges beside it) */
	while (merged)
	{
		merged = FALSE;
		for (index = 0; index < edram_free_count; index++)
		{
			if (edram_free[index].base + edram_free[index].tiles == base)
				base = edram_free[index].base;
			else if (base + tiles != edram_free[index].base)
				continue;
			tiles += edram_free[index].tiles;
			edram_free[index] = edram_free[--edram_free_count];
			merged = TRUE;
			break;
		}
	}
	if (base + tiles == gl.edram_next)
		gl.edram_next = base;
	else if (edram_free_count < EDRAM_FREE_RANGES)
	{
		edram_free[edram_free_count].base = base;
		edram_free[edram_free_count].tiles = tiles;
		edram_free_count++;
	}
	else
		x360_log("gl: more than %d free EDRAM ranges: %lu tiles from %lu are not reused", EDRAM_FREE_RANGES,
			(unsigned long)tiles, (unsigned long)base);
}

/* a target going (texture_release): its own tiles handed back. A target
that shares them (edram_share, the same first tile) keeps the largest
share's, which become its own. */
static void edram_release(struct texture *texture)
{
	edram_forget(texture);
	if (edram_screen_holder == texture)
		edram_screen_holder = NULL;
	if (texture->surface && texture->edram_own)
	{
		struct texture *heir = NULL;
		int index;

		for (index = 0; index < EDRAM_TARGETS; index++)
		{
			struct texture *other = edram_targets[index];

			if (other && !other->edram_own && edram_overlap(texture, other) &&
				(!heir || other->edram_tiles > heir->edram_tiles))
				heir = other;
		}
		if (heir)
		{
			heir->edram_own = TRUE;
			if (heir->edram_base + heir->edram_tiles < texture->edram_base + texture->edram_tiles)
				edram_give_back(heir->edram_base + heir->edram_tiles,
					texture->edram_base + texture->edram_tiles - (heir->edram_base + heir->edram_tiles));
		}
		else
			edram_give_back(texture->edram_base, texture->edram_tiles);
	}
	texture->edram_own = FALSE;
	texture->edram_base = texture->edram_tiles = 0;
}

/* a color target about to be drawn into: the targets sharing its tiles
resolved into their textures, and its own pixels put back in EDRAM from its
texture when another target drew there since. Leaves its surface bound, or
the binding as it was. */
static void edram_claim(struct texture *texture)
{
	int index;

	if (!texture->surface || texture->depth_format)
		return;
	for (index = 0; index < EDRAM_TARGETS; index++)
	{
		struct texture *other = edram_targets[index];

		if (!other || other == texture || other->edram_lost || !edram_overlap(texture, other))
			continue;
		texture_resolve(other);
		other->edram_lost = TRUE;
	}
	if (!texture->edram_lost)
		return;
	texture->edram_lost = FALSE;
	if (!texture->resolved_once || !texture->d3d)
		return;
	IDirect3DDevice9_SetRenderTarget(gl.device, 0, texture->surface);
	IDirect3DDevice9_SetDepthStencilSurface(gl.device, NULL);
	gl.bound_screen = FALSE;
	gl.bound_color = texture->surface;
	gl.bound_depth = NULL;
	blit_quad(texture, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, (float)texture->width, (float)texture->height,
		texture->width, texture->height, FALSE, FALSE);
}

static BOOL texture_surface(struct texture *texture)
{
	D3DSURFACE_PARAMETERS parameters;
	D3DFORMAT format;
	DWORD tiles;
	HRESULT result;

	if (texture->surface)
		return TRUE;
	format = texture->depth_format ? D3DFMT_D24S8 : D3DFMT_A8R8G8B8;
	tiles = XGSurfaceSize(texture->width, texture->height, format, D3DMULTISAMPLE_NONE);
	DWORD base = 0;
	DWORD screen_tiles = XGSurfaceSize(1280, 720, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE);
	struct texture *shared = NULL;
	BOOL own = edram_take(tiles, &base), screen = FALSE;

	if (!own && !texture->depth_format && (shared = edram_share(tiles)) != NULL)
	{
		x360_log("gl: EDRAM is full (%lux%lu wants %lu tiles from %lu): this target shares the %lux%lu target's",
			texture->width, texture->height, (unsigned long)tiles, (unsigned long)gl.edram_next, shared->width,
			shared->height);
		base = shared->edram_base;
	}
	else if (!own)
	{
		/* (the screen's back buffer is only drawn when a frame is presented,
		after the game's targets are resolved and the next frame clears
		them: a target past the end shares the back buffer's tiles, never
		another target's) */
		if (edram_screen_holder || tiles > screen_tiles)
		{
			/* (said once a target: it is asked again at each bind, and gets
			tiles when some are handed back) */
			if (!texture->edram_refused)
				x360_log("gl: EDRAM is full (%lux%lu wants %lu tiles from %lu): this target gets none, and its "
					"draws are left out", texture->width, texture->height, (unsigned long)tiles,
					(unsigned long)gl.edram_next);
			texture->edram_refused = TRUE;
			return FALSE;
		}
		x360_log("gl: EDRAM is full (%lux%lu wants %lu tiles from %lu): this target shares the screen's",
			texture->width, texture->height, (unsigned long)tiles, (unsigned long)gl.edram_next);
		screen = TRUE;
		base = 0;
	}
	memset(&parameters, 0, sizeof(parameters));
	parameters.Base = base;
	parameters.HierarchicalZBase = 0xFFFFFFFF;
	if (texture->depth_format)
		result = IDirect3DDevice9_CreateDepthStencilSurface(gl.device, texture->width, texture->height, format,
			D3DMULTISAMPLE_NONE, 0, FALSE, &texture->surface, &parameters);
	else
		result = IDirect3DDevice9_CreateRenderTarget(gl.device, texture->width, texture->height, format,
			D3DMULTISAMPLE_NONE, 0, FALSE, &texture->surface, &parameters);
	if (FAILED(result))
	{
		x360_log("gl: cannot make a %lux%lu target in EDRAM (0x%08lx)", texture->width, texture->height,
			(unsigned long)result);
		texture->surface = NULL;
		if (own)
			edram_give_back(base, tiles);
		return FALSE;
	}
	if (screen)
		edram_screen_holder = texture;
	texture->edram_base = base;
	texture->edram_tiles = tiles;
	texture->edram_own = own;
	texture->edram_refused = FALSE;
	if (!texture->depth_format)
	{
		/* (a shared target's tiles hold the other's pixels) */
		texture->edram_lost = shared != NULL;
		texture->resolved_once = FALSE;
		edram_remember(texture);
	}
	/* (its texels: a texture the resolve can write, tiled) */
	if (!texture->depth_format)
	{
		unsigned long phys_before;

		/* (a target isn't the texture cache's to drop: not in the textures' count) */
		texture_memory_uncount(texture);
		if (texture->phys)
			x360_phys_account(texture->phys_kind, -(long)texture->phys);
		texture->phys = 0;
		shadow_texture_forget(texture->d3d);
		if (texture->d3d)
			IDirect3DResource9_Release((D3DResource *)texture->d3d);
		texture->d3d = NULL;
		texture->format = D3DFMT_A8R8G8B8;
		texture->levels = 1;
		phys_before = x360_phys_avail();
		if (FAILED(IDirect3DDevice9_CreateTexture(gl.device, texture->width, texture->height, 1, 0, D3DFMT_A8R8G8B8, 0,
			(D3DTexture **)&texture->d3d, NULL)))
		{
			texture->d3d = NULL;
			x360_phys_failure("target texture", texture->width * texture->height * 4);
		}
		else
		{
			texture_count_phys(texture, phys_before);
			x360_phys_account(X360_PHYS_TEXTURE, -(long)texture->phys);
			x360_phys_account(X360_PHYS_TARGET, (long)texture->phys);
			texture->phys_kind = X360_PHYS_TARGET;
		}
		texture->defined_levels = 1;
	}
	x360_log("gl: target %lux%lu %s at EDRAM tile %lu", texture->width, texture->height,
		texture->depth_format ? "depth" : "color", (unsigned long)parameters.Base);
	return TRUE;
}

/* the console's bound surfaces, as GL's draw framebuffer has them */
/* The last draw, for console_gl_draw_again (the game's d3d8_gl.c draws
the lens flares' visibility tests after the first with the first one's
state): valid while the device has what that draw gave it, its program,
state, targets and vertex streams, and the streams read their buffers where
they are (no copy made for that draw's vertices alone). A target bound, a
resolve, a clear, a blit or the present ends it. */
static struct
{
	BOOL valid;
	struct program *program;
	/* setup_vertices: this draw's streams are the buffers themselves */
	BOOL in_place;
} again;

/* FALSE when the draw framebuffer's color target has no EDRAM (texture_surface
refused it): what is drawn or cleared there is left out, where it used to land
in the target bound last */
static BOOL bind_targets(void)
{
	struct framebuffer *framebuffer = object_get(gl.draw_framebuffer, _object_framebuffer);
	struct texture *color = framebuffer ? object_get(framebuffer->color, _object_texture) : NULL;
	struct texture *depth = framebuffer ? object_get(framebuffer->depth, _object_texture) : NULL;
	D3DSurface *color_surface = NULL, *depth_surface = NULL;

	if (!framebuffer)
	{
		/* the screen */
		if (!gl.bound_screen)
		{
			D3DSurface *back_buffer = NULL;

			again.valid = FALSE;
			IDirect3DDevice9_GetBackBuffer(gl.device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buffer);
			IDirect3DDevice9_SetRenderTarget(gl.device, 0, back_buffer);
			IDirect3DDevice9_SetDepthStencilSurface(gl.device, NULL);
			if (back_buffer)
				IDirect3DResource9_Release((D3DResource *)back_buffer);
			gl.bound_screen = TRUE;
			gl.bound_color = gl.bound_depth = NULL;
		}
		return TRUE;
	}
	if (color && texture_surface(color))
		color_surface = color->surface;
	else if (color)
		return FALSE;
	if (depth && texture_surface(depth))
		depth_surface = depth->surface;
	if (color_surface)
		edram_claim(color);
	if (gl.bound_screen || color_surface != gl.bound_color || depth_surface != gl.bound_depth)
	{
		/* (a target with no color keeps the last one bound: the console
		cannot take none) */
		again.valid = FALSE;
		if (color_surface)
			IDirect3DDevice9_SetRenderTarget(gl.device, 0, color_surface);
		IDirect3DDevice9_SetDepthStencilSurface(gl.device, depth_surface);
		gl.bound_color = color_surface;
		gl.bound_depth = depth_surface;
		gl.bound_screen = FALSE;
	}
	return TRUE;
}

/* EDRAM's pixels of a color target into its texture, when it has newer */
static void texture_resolve(struct texture *texture)
{
	D3DRECT rectangle;
	D3DPOINT point;

	if (!texture->unresolved || !texture->surface || !texture->d3d || texture->depth_format || debug.no_resolves)
		return;
	texture->unresolved = FALSE;
	again.valid = FALSE;
	if (gl.bound_screen || gl.bound_color != texture->surface)
	{
		IDirect3DDevice9_SetRenderTarget(gl.device, 0, texture->surface);
		IDirect3DDevice9_SetDepthStencilSurface(gl.device, NULL);
	}
	rectangle.x1 = 0;
	rectangle.y1 = 0;
	rectangle.x2 = (LONG)texture->width;
	rectangle.y2 = (LONG)texture->height;
	point.x = 0;
	point.y = 0;
	IDirect3DDevice9_Resolve(gl.device, D3DRESOLVE_RENDERTARGET0, &rectangle, texture->d3d, &point, 0, 0, NULL,
		1.0f, 0, NULL);
	texture->resolved_once = TRUE;
	/* the resolve's target stays bound: callers bind theirs again after
	(bound_color can hold a stand-in that is no surface, never to be bound) */
	gl.bound_screen = FALSE;
	gl.bound_color = texture->surface;
	gl.bound_depth = NULL;
}

/* the draw framebuffer's color texture, which a draw or clear makes newer
than its texels */
static void targets_written(void)
{
	struct framebuffer *framebuffer = object_get(gl.draw_framebuffer, _object_framebuffer);
	struct texture *color = framebuffer ? object_get(framebuffer->color, _object_texture) : NULL;

	if (color)
		color->unresolved = TRUE;
}

/* ---------- programs */

/* the shaders compiled and read from the drive's cache (x360_shader_cache.c),
for the log */
static struct
{
	unsigned long compiled, read, read_from_pack, read_by_glsl, written;
	unsigned long compile_ms, read_ms, translate_ms;
	unsigned long logged;
} shader_stats;

/* a compiled shader read from the cache (x360_shader_cache.c) as D3DX's
buffer, with its constant table in shader->constants; NULL if it is not
one (freed either way) */
static LPD3DXBUFFER shader_code_read(struct shader *shader, void *cached, unsigned long size)
{
	LPD3DXBUFFER code = NULL;

	if (cached && SUCCEEDED(D3DXCreateBuffer((DWORD)size, &code)) && code)
	{
		memcpy(code->lpVtbl->GetBufferPointer(code), cached, size);
		if (FAILED(D3DXGetShaderConstantTable((const DWORD *)code->lpVtbl->GetBufferPointer(code),
			&shader->constants)) || !shader->constants)
		{
			code->lpVtbl->Release(code);
			code = NULL;
			shader->constants = NULL;
		}
	}
	free(cached);
	return code;
}

static BOOL shader_compile(struct shader *shader)
{
	HRESULT result;
	LPD3DXBUFFER code = NULL, errors = NULL;
	int vertex = shader->type == GL_VERTEX_SHADER;
	const char *location;
	unsigned long long key = 0;

	if (shader->compiled)
		return shader->vertex || shader->pixel;
	shader->compiled = TRUE;
	if (!shader->source)
		return FALSE;
	debug_load();
	/* (in the shader pack's GLSL index: found by its GLSL, with no HLSL
	made for it; the bring-up's epilogue changes the HLSL, so with it set
	every shader is translated) */
	if (!debug.epilogue)
	{
		DWORD started = GetTickCount();
		unsigned long size = 0;

		code = shader_code_read(shader, x360_shader_cache_load_glsl(shader->source, vertex, &size, &key), size);
		if (code)
		{
			shader_stats.read++;
			shader_stats.read_from_pack++;
			shader_stats.read_by_glsl++;
			X360_COUNT(shaders_made, 1);
			shader_stats.read_ms += GetTickCount() - started;
		}
	}
	if (!code)
	{
		DWORD started = GetTickCount();

		shader->hlsl = x360_glsl_to_hlsl(shader->source, vertex);
		shader_stats.translate_ms += GetTickCount() - started;
		if (!shader->hlsl)
			return FALSE;
	}
	if (shader->hlsl && vertex && debug.epilogue)
	{
		/* bring-up: epilogue=1 takes the captured clip branch always,
		epilogue=2 outputs the captured clip position itself */
		const char *find = debug.epilogue == 1 ? "if (clip_captured)" : "glsl_position = position;";
		const char *replace = debug.epilogue == 1 ? "if (true)" : "glsl_position = clip_position;";
		char *at = strstr(shader->hlsl, find);

		if (at)
		{
			size_t before = (size_t)(at - shader->hlsl);
			char *changed = malloc(strlen(shader->hlsl) + strlen(replace) + 1);

			if (changed)
			{
				memcpy(changed, shader->hlsl, before);
				strcpy(changed + before, replace);
				strcat(changed, at + strlen(find));
				free(shader->hlsl);
				shader->hlsl = changed;
			}
		}
	}
	/* (which locations the vertex shader reads, and which are packed) */
	if (vertex)
	{
		for (location = strstr(shader->source, "layout(location = "); location;
			location = strstr(location + 1, "layout(location = "))
		{
			int index = atoi(location + 18);
			const char *after = strchr(location, ')');

			if (after && index >= 0 && index < ATTRIBUTES && !strncmp(after + 1, " in ", 4))
			{
				shader->inputs |= 1UL << index;
				if (!strncmp(after + 5, "uint ", 5))
					shader->packed_inputs |= 1UL << index;
			}
		}
	}
	/* (compiled on an earlier run: x360_shader_cache.c) */
	if (!code)
	{
		DWORD started = GetTickCount();
		unsigned long size = 0;
		int from_pack = 0;

		key = x360_shader_cache_key(shader->hlsl, vertex);
		code = shader_code_read(shader, x360_shader_cache_load(key, vertex, &size, &from_pack), size);
		if (code)
		{
			shader_stats.read++;
			shader_stats.read_from_pack += from_pack ? 1 : 0;
			X360_COUNT(shaders_made, 1);
			shader_stats.read_ms += GetTickCount() - started;
		}
	}
	if (code)
		result = S_OK;
	else
	{
		DWORD started = GetTickCount();

		result = D3DXCompileShader(shader->hlsl, (UINT)strlen(shader->hlsl), NULL, NULL, "main",
			vertex ? "vs_3_0" : "ps_3_0", 0, &code, &errors, &shader->constants);
		shader_stats.compiled++;
		X360_COUNT(shaders_made, 1);
		shader_stats.compile_ms += GetTickCount() - started;
		/* (one the shader pack did not have: its file name, for the next
		tools/xbox360_shader_cache.sh run, which collects game:\shaders) */
		x360_log("gl: compiled %08lx%08lx.%s in %lu ms (not in the shader pack)", (unsigned long)(key >> 32),
			(unsigned long)key, vertex ? "vsh" : "psh", (unsigned long)(GetTickCount() - started));
		if (SUCCEEDED(result) && code && x360_shader_cache_store(key, vertex, code->lpVtbl->GetBufferPointer(code),
			(unsigned long)code->lpVtbl->GetBufferSize(code)))
		{
			shader_stats.written++;
		}
	}
	if (FAILED(result) || !code)
	{
		static int failures;

		x360_log("gl: a %s shader did not compile: %s", vertex ? "vertex" : "fragment",
			errors ? (const char *)errors->lpVtbl->GetBufferPointer(errors) : "(no message)");
		if (failures++ < 8)
		{
			char path[64];
			FILE *file;

			CreateDirectoryA("game:\\glsl", NULL);
			_snprintf(path, sizeof(path) - 1, "game:\\glsl\\failed%02d.hlsl", failures);
			path[sizeof(path) - 1] = '\0';
			file = fopen(path, "wb");
			if (file)
			{
				fputs(shader->hlsl, file);
				fclose(file);
			}
		}
		if (errors)
			errors->lpVtbl->Release(errors);
		return FALSE;
	}
	if (errors)
		errors->lpVtbl->Release(errors);
	shader->code = code;
	if (vertex)
	{
		/* (only the inputs the compiled shader reads: the game's shaders
		declare all sixteen, and each one fed is a stream, or constants
		copied for every vertex) */
		D3DXSEMANTIC semantics[MAXD3DDECLLENGTH];
		UINT count = 0, index;
		unsigned long used = 0;

		if (SUCCEEDED(D3DXGetShaderInputSemantics((const DWORD *)code->lpVtbl->GetBufferPointer(code), semantics,
			&count)))
		{
			for (index = 0; index < count; index++)
			{
				if (semantics[index].Usage == D3DDECLUSAGE_TEXCOORD && semantics[index].UsageIndex < ATTRIBUTES)
					used |= 1UL << semantics[index].UsageIndex;
			}
			shader->inputs &= used;
			shader->packed_inputs &= used;
		}
		shader->vertex = D3DDevice_CreateVertexShader(code->lpVtbl->GetBufferPointer(code));
	}
	else
		shader->pixel = D3DDevice_CreatePixelShader(code->lpVtbl->GetBufferPointer(code));
	return shader->vertex || shader->pixel;
}

/* a uniform's registers in a stage's constant table, -1 if it has none */
static void constant_registers(LPD3DXCONSTANTTABLE table, const char *name, int *float_register, int *count,
	int *sampler_register)
{
	D3DXHANDLE handle;
	D3DXCONSTANT_DESC description;
	UINT descriptions = 1;

	*float_register = -1;
	*sampler_register = -1;
	if (!table)
		return;
	handle = table->lpVtbl->GetConstantByName(table, 0, name);
	if (!handle)
		return;
	if (FAILED(table->lpVtbl->GetConstantDesc(table, handle, &description, &descriptions)) || !descriptions)
		return;
	if (description.RegisterSet == D3DXRS_SAMPLER)
	{
		*sampler_register = (int)description.RegisterIndex;
	}
	else if (description.RegisterSet == D3DXRS_FLOAT4)
	{
		*float_register = (int)description.RegisterIndex;
		if ((int)description.RegisterCount > *count)
			*count = (int)description.RegisterCount;
	}
}

/* every uniform of a program's two constant tables */
static void program_uniforms(struct program *program, struct shader *vertex, struct shader *fragment)
{
	struct shader *stages[2];
	int stage;

	stages[0] = vertex;
	stages[1] = fragment;
	program->uniform_count = 0;
	for (stage = 0; stage < 2; stage++)
	{
		LPD3DXCONSTANTTABLE table = stages[stage] ? stages[stage]->constants : NULL;
		D3DXCONSTANTTABLE_DESC table_description;
		UINT index;

		if (!table || FAILED(table->lpVtbl->GetDesc(table, &table_description)))
			continue;
		for (index = 0; index < table_description.Constants; index++)
		{
			D3DXHANDLE handle = table->lpVtbl->GetConstant(table, 0, index);
			D3DXCONSTANT_DESC description;
			UINT descriptions = 1;
			struct uniform *uniform = NULL;
			int existing;

			if (!handle || FAILED(table->lpVtbl->GetConstantDesc(table, handle, &description, &descriptions)))
				continue;
			for (existing = 0; existing < program->uniform_count; existing++)
			{
				if (!strcmp(program->uniforms[existing].name, description.Name))
					uniform = &program->uniforms[existing];
			}
			if (!uniform)
			{
				if (program->uniform_count == MAXIMUM_UNIFORMS)
					continue;
				uniform = &program->uniforms[program->uniform_count++];
				memset(uniform, 0, sizeof(*uniform));
				strncpy(uniform->name, description.Name, sizeof(uniform->name) - 1);
				uniform->vertex_register = -1;
				uniform->pixel_register = -1;
				uniform->sampler_register = -1;
			}
			if (description.RegisterSet == D3DXRS_SAMPLER)
			{
				uniform->sampler = TRUE;
				uniform->sampler_register = (int)description.RegisterIndex;
				uniform->slot = description.Type == D3DXPT_SAMPLER3D ? 1 :
					description.Type == D3DXPT_SAMPLERCUBE ? 2 : 0;
			}
			else if (description.RegisterSet == D3DXRS_FLOAT4)
			{
				if (stage == 0)
					uniform->vertex_register = (int)description.RegisterIndex;
				else
					uniform->pixel_register = (int)description.RegisterIndex;
				if ((int)description.RegisterCount > uniform->count)
					uniform->count = (int)description.RegisterCount;
			}
		}
	}
	(void)constant_registers;
}

/* a location: the uniform's index and the array element */
#define LOCATION(uniform, element) ((GLint)(((uniform) + 1) << 10 | (element)))
#define LOCATION_UNIFORM(location) (((location) >> 10) - 1)
#define LOCATION_ELEMENT(location) ((location) & 1023)

/* (constants_program, the program whose constants the device holds
(prepare_draw), is NULL when it is none that is known: shadow_forget) */

/* A constant's value in the program's table, and the registers the device
has still to get. A register set for the first time lies at or past the
count, and the registers between the count and it have never been set:
they are zero, as a uniform never set is, and the device must get those
too (it holds whatever the last program left there), so the dirty range
runs from the old count. A register set before goes only when its value
changed. */
static void constant_set(float constants[256][4], int *count, int *dirty_low, int *dirty_high, int reg,
	const float vector[4])
{
	if (reg >= *count)
	{
		if (*count < *dirty_low)
			*dirty_low = *count;
		*count = reg + 1;
	}
	else if (!memcmp(constants[reg], vector, sizeof(float) * 4))
		return;
	else if (reg < *dirty_low)
		*dirty_low = reg;
	if (reg > *dirty_high)
		*dirty_high = reg;
	memcpy(constants[reg], vector, sizeof(float) * 4);
}

static void uniform_set(GLint location, const float *values, int vectors, int components)
{
	struct program *program = object_get(gl.program, _object_program);
	struct uniform *uniform;
	int index, element;

	/* (the device's constants are the last draw's no more) */
	again.valid = FALSE;
	if (!program || location < 0)
		return;
	index = LOCATION_UNIFORM(location);
	element = LOCATION_ELEMENT(location);
	if (index < 0 || index >= program->uniform_count)
		return;
	uniform = &program->uniforms[index];
	for (; vectors > 0 && element < uniform->count; vectors--, element++, values += components)
	{
		float vector[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

		memcpy(vector, values, sizeof(float) * (size_t)components);
		if (uniform->vertex_register >= 0 && uniform->vertex_register + element < 256)
		{
			constant_set(program->vertex_constants, &program->vertex_constant_count, &program->vertex_dirty_low,
				&program->vertex_dirty_high, uniform->vertex_register + element, vector);
		}
		if (uniform->pixel_register >= 0 && uniform->pixel_register + element < 256)
		{
			constant_set(program->pixel_constants, &program->pixel_constant_count, &program->pixel_dirty_low,
				&program->pixel_dirty_high, uniform->pixel_register + element, vector);
		}
	}
}

/* the constants a draw needs on the device: all of the program's when the
device holds another's, else the ones set since the last draw */
static void constants_apply(struct program *program)
{
	if (program != constants_program)
	{
		if (program->vertex_constant_count)
			IDirect3DDevice9_SetVertexShaderConstantF(gl.device, 0, &program->vertex_constants[0][0],
				(UINT)program->vertex_constant_count);
		if (program->pixel_constant_count)
			IDirect3DDevice9_SetPixelShaderConstantF(gl.device, 0, &program->pixel_constants[0][0],
				(UINT)program->pixel_constant_count);
		constants_program = program;
	}
	else
	{
		if (program->vertex_dirty_low <= program->vertex_dirty_high)
			IDirect3DDevice9_SetVertexShaderConstantF(gl.device, (UINT)program->vertex_dirty_low,
				&program->vertex_constants[program->vertex_dirty_low][0],
				(UINT)(program->vertex_dirty_high - program->vertex_dirty_low + 1));
		if (program->pixel_dirty_low <= program->pixel_dirty_high)
			IDirect3DDevice9_SetPixelShaderConstantF(gl.device, (UINT)program->pixel_dirty_low,
				&program->pixel_constants[program->pixel_dirty_low][0],
				(UINT)(program->pixel_dirty_high - program->pixel_dirty_low + 1));
	}
	program->vertex_dirty_low = program->pixel_dirty_low = 256;
	program->vertex_dirty_high = program->pixel_dirty_high = -1;
}

/* ---------- draws */

/* The vertex declarations and the vertex shaders bound to them are kept for
the session, each found again by a hash of what makes it (CACHE_BUCKETS
lists). They were one list each, walked from the newest whenever a draw's
differed from the draw before it: a few hundred entries a map, and about a
thousand after a few maps in a row (a tester's log at the end of a night of
split screen), walked about a fifth of the draws. */
static unsigned long cache_hash(unsigned long hash, const void *data, size_t size)
{
	const unsigned char *bytes = data;
	size_t index;

	/* (FNV-1a) */
	for (index = 0; index < size; index++)
		hash = (hash ^ bytes[index]) * 16777619UL;
	return hash;
}

struct declaration_cache
{
	struct declaration_cache *next;
	D3DVERTEXELEMENT9 elements[ATTRIBUTES + 2];
	int count;
	D3DVertexDeclaration *declaration;
};

static DWORD vertex_type(const struct attribute *attribute, BOOL packed)
{
	DWORD type;

	if (packed)
		type = debug.packed_float ? D3DDECLTYPE_FLOAT1 : D3DDECLTYPE_D3DCOLOR;
	else if (attribute->type == GL_FLOAT)
		type = attribute->size == 1 ? D3DDECLTYPE_FLOAT1 : attribute->size == 2 ? D3DDECLTYPE_FLOAT2 :
			attribute->size == 3 ? D3DDECLTYPE_FLOAT3 : D3DDECLTYPE_FLOAT4;
	else if (attribute->type == GL_UNSIGNED_BYTE && attribute->size == GL_BGRA)
		type = D3DDECLTYPE_D3DCOLOR;
	else if (attribute->type == GL_UNSIGNED_BYTE)
		type = attribute->normalized ? D3DDECLTYPE_UBYTE4N : D3DDECLTYPE_UBYTE4;
	else if (attribute->type == GL_SHORT)
		type = attribute->size <= 2 ? (attribute->normalized ? D3DDECLTYPE_SHORT2N : D3DDECLTYPE_SHORT2) :
			(attribute->normalized ? D3DDECLTYPE_SHORT4N : D3DDECLTYPE_SHORT4);
	else if (attribute->type == GL_UNSIGNED_SHORT)
		type = attribute->size <= 2 ? (attribute->normalized ? D3DDECLTYPE_USHORT2N : D3DDECLTYPE_USHORT2) :
			(attribute->normalized ? D3DDECLTYPE_USHORT4N : D3DDECLTYPE_USHORT4);
	else
		type = D3DDECLTYPE_FLOAT4;
	/* (the stream's fetch constant has the byte order that counts:
	setup_vertices; this one is not used by the fetch) */
	if (debug.vertex_swap)
		return type;
	return (type & ~D3DDECLTYPE_ENDIAN_MASK) | (GPUENDIAN_NONE << D3DDECLTYPE_ENDIAN_SHIFT);
}

static unsigned long attribute_bytes(const struct attribute *attribute, BOOL packed)
{
	int size = attribute->size == GL_BGRA ? 4 : attribute->size;

	if (packed)
		return 4;
	switch (attribute->type)
	{
	case GL_FLOAT: case GL_UNSIGNED_INT: case GL_INT: return 4 * (unsigned long)size;
	case GL_SHORT: case GL_UNSIGNED_SHORT: return 2 * (unsigned long)size;
	default: return (unsigned long)size;
	}
}

static D3DVertexDeclaration *declaration_get(const D3DVERTEXELEMENT9 *elements, int count)
{
	/* (the last one found first: a run of draws shares its layout) */
	static struct declaration_cache *last;
	struct declaration_cache *entry;

	unsigned long bucket;

	if (last && last->count == count && !memcmp(last->elements, elements, sizeof(D3DVERTEXELEMENT9) * (size_t)count))
		return last->declaration;
	bucket = cache_hash(2166136261UL, elements, sizeof(D3DVERTEXELEMENT9) * (size_t)count) % CACHE_BUCKETS;
	for (entry = gl.declarations[bucket]; entry; entry = entry->next)
	{
		if (entry->count == count && !memcmp(entry->elements, elements, sizeof(D3DVERTEXELEMENT9) * (size_t)count))
		{
			last = entry;
			return entry->declaration;
		}
	}
	entry = calloc(1, sizeof(*entry));
	if (!entry)
		return NULL;
	last = entry;
	memcpy(entry->elements, elements, sizeof(D3DVERTEXELEMENT9) * (size_t)count);
	entry->count = count;
	{
		D3DVERTEXELEMENT9 terminated[ATTRIBUTES + 3];
		static const D3DVERTEXELEMENT9 end = D3DDECL_END();

		memcpy(terminated, elements, sizeof(D3DVERTEXELEMENT9) * (size_t)count);
		terminated[count] = end;
		entry->declaration = D3DDevice_CreateVertexDeclaration(terminated);
	}
	entry->next = gl.declarations[bucket];
	gl.declarations[bucket] = entry;
	return entry->declaration;
}

static D3DCMPFUNC compare_function(GLenum function)
{
	switch (function)
	{
	case GL_NEVER: return D3DCMP_NEVER;
	case GL_LESS: return D3DCMP_LESS;
	case GL_EQUAL: return D3DCMP_EQUAL;
	case GL_LEQUAL: return D3DCMP_LESSEQUAL;
	case GL_GREATER: return D3DCMP_GREATER;
	case GL_NOTEQUAL: return D3DCMP_NOTEQUAL;
	case GL_GEQUAL: return D3DCMP_GREATEREQUAL;
	default: return D3DCMP_ALWAYS;
	}
}

static D3DBLEND blend_factor(GLenum factor)
{
	switch (factor)
	{
	case GL_ZERO: return D3DBLEND_ZERO;
	case GL_ONE: return D3DBLEND_ONE;
	case GL_SRC_COLOR: return D3DBLEND_SRCCOLOR;
	case GL_ONE_MINUS_SRC_COLOR: return D3DBLEND_INVSRCCOLOR;
	case GL_SRC_ALPHA: return D3DBLEND_SRCALPHA;
	case GL_ONE_MINUS_SRC_ALPHA: return D3DBLEND_INVSRCALPHA;
	case GL_DST_ALPHA: return D3DBLEND_DESTALPHA;
	case GL_ONE_MINUS_DST_ALPHA: return D3DBLEND_INVDESTALPHA;
	case GL_DST_COLOR: return D3DBLEND_DESTCOLOR;
	case GL_ONE_MINUS_DST_COLOR: return D3DBLEND_INVDESTCOLOR;
	case GL_SRC_ALPHA_SATURATE: return D3DBLEND_SRCALPHASAT;
	case GL_CONSTANT_COLOR: return D3DBLEND_BLENDFACTOR;
	case GL_ONE_MINUS_CONSTANT_COLOR: return D3DBLEND_INVBLENDFACTOR;
	case GL_CONSTANT_ALPHA: return D3DBLEND_CONSTANTALPHA;
	case GL_ONE_MINUS_CONSTANT_ALPHA: return D3DBLEND_INVCONSTANTALPHA;
	default: return D3DBLEND_ONE;
	}
}

static D3DBLENDOP blend_operation(GLenum equation)
{
	switch (equation)
	{
	case GL_FUNC_SUBTRACT: return D3DBLENDOP_SUBTRACT;
	case GL_FUNC_REVERSE_SUBTRACT: return D3DBLENDOP_REVSUBTRACT;
	case GL_MIN: return D3DBLENDOP_MIN;
	case GL_MAX: return D3DBLENDOP_MAX;
	default: return D3DBLENDOP_ADD;
	}
}

static D3DSTENCILOP stencil_operation(GLenum operation)
{
	switch (operation)
	{
	case GL_ZERO: return D3DSTENCILOP_ZERO;
	case GL_REPLACE: return D3DSTENCILOP_REPLACE;
	case GL_INCR: return D3DSTENCILOP_INCRSAT;
	case GL_DECR: return D3DSTENCILOP_DECRSAT;
	case GL_INVERT: return D3DSTENCILOP_INVERT;
	case GL_INCR_WRAP: return D3DSTENCILOP_INCR;
	case GL_DECR_WRAP: return D3DSTENCILOP_DECR;
	default: return D3DSTENCILOP_KEEP;
	}
}

static D3DTEXTUREADDRESS address_mode(GLint wrap)
{
	switch (wrap)
	{
	case GL_CLAMP_TO_EDGE: return D3DTADDRESS_CLAMP;
	case GL_CLAMP_TO_BORDER: return D3DTADDRESS_BORDER;
	case GL_MIRRORED_REPEAT: return D3DTADDRESS_MIRROR;
	default: return D3DTADDRESS_WRAP;
	}
}

static D3DCOLOR border_color(const GLfloat *color)
{
	int channel;
	unsigned long value[4];

	for (channel = 0; channel < 4; channel++)
	{
		float c = color[channel] < 0.0f ? 0.0f : color[channel] > 1.0f ? 1.0f : color[channel];

		value[channel] = (unsigned long)(c * 255.0f + 0.5f);
	}
	return D3DCOLOR_ARGB(value[3], value[0], value[1], value[2]);
}

static void apply_render_state(void)
{
	D3DDevice *device = gl.device;
	D3DVIEWPORT9 viewport;
	DWORD cull = D3DCULL_NONE;

	IDirect3DDevice9_SetRenderState(device, D3DRS_HALFPIXELOFFSET, TRUE);
	IDirect3DDevice9_SetRenderState(device, D3DRS_HIZENABLE, D3DHIZ_DISABLE);
	IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, gl.blend);
	IDirect3DDevice9_SetRenderState(device, D3DRS_SRCBLEND, blend_factor(gl.blend_source));
	IDirect3DDevice9_SetRenderState(device, D3DRS_DESTBLEND, blend_factor(gl.blend_destination));
	IDirect3DDevice9_SetRenderState(device, D3DRS_BLENDOP, blend_operation(gl.blend_equation));
	IDirect3DDevice9_SetRenderState(device, D3DRS_SEPARATEALPHABLENDENABLE,
		gl.blend_source != gl.blend_source_alpha || gl.blend_destination != gl.blend_destination_alpha);
	IDirect3DDevice9_SetRenderState(device, D3DRS_SRCBLENDALPHA, blend_factor(gl.blend_source_alpha));
	IDirect3DDevice9_SetRenderState(device, D3DRS_DESTBLENDALPHA, blend_factor(gl.blend_destination_alpha));
	IDirect3DDevice9_SetRenderState(device, D3DRS_BLENDOPALPHA, blend_operation(gl.blend_equation));
	{
		D3DCOLOR factor = border_color(gl.blend_color);

		IDirect3DDevice9_SetRenderState(device, D3DRS_BLENDFACTOR, factor);
	}
	IDirect3DDevice9_SetRenderState(device, D3DRS_ZENABLE, gl.depth_test && gl.bound_depth);
	IDirect3DDevice9_SetRenderState(device, D3DRS_ZFUNC, compare_function(debug.depth_always ? GL_ALWAYS :
		debug.equal_as_lequal && gl.depth_func == GL_EQUAL ? GL_LEQUAL : gl.depth_func));
	IDirect3DDevice9_SetRenderState(device, D3DRS_ZWRITEENABLE, gl.depth_test && gl.depth_mask && gl.bound_depth);
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILENABLE, gl.stencil_test && gl.bound_depth);
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILFUNC, compare_function(gl.stencil_func));
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILREF, (DWORD)gl.stencil_reference & 0xff);
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILMASK, gl.stencil_mask & 0xff);
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILWRITEMASK, gl.stencil_write_mask & 0xff);
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILFAIL, stencil_operation(gl.stencil_fail));
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILZFAIL, stencil_operation(gl.stencil_zfail));
	IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILPASS, stencil_operation(gl.stencil_zpass));
	/* (the winding GL culls is Direct3D's of the same name: measured on
	the console, the menu's draws all culled with the names exchanged) */
	if (gl.cull_face)
	{
		GLenum culled = gl.cull_mode == GL_FRONT ? gl.front_face : gl.front_face == GL_CCW ? GL_CW : GL_CCW;

		cull = gl.cull_mode == GL_FRONT_AND_BACK ? D3DCULL_NONE : culled == GL_CCW ? D3DCULL_CCW : D3DCULL_CW;
	}
	IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, cull);
	IDirect3DDevice9_SetRenderState(device, D3DRS_COLORWRITEENABLE,
		(gl.color_mask[0] ? D3DCOLORWRITEENABLE_RED : 0) | (gl.color_mask[1] ? D3DCOLORWRITEENABLE_GREEN : 0) |
		(gl.color_mask[2] ? D3DCOLORWRITEENABLE_BLUE : 0) | (gl.color_mask[3] ? D3DCOLORWRITEENABLE_ALPHA : 0));
	IDirect3DDevice9_SetRenderState(device, D3DRS_FILLMODE, gl.polygon_mode == GL_LINE ? D3DFILL_WIREFRAME :
		gl.polygon_mode == GL_POINT ? D3DFILL_POINT : D3DFILL_SOLID);
	{
		float bias = gl.polygon_offset_fill ? gl.polygon_offset_units / 16777216.0f : 0.0f;
		float slope = gl.polygon_offset_fill ? gl.polygon_offset_factor : 0.0f;

		IDirect3DDevice9_SetRenderState(device, D3DRS_DEPTHBIAS, *(DWORD *)&bias);
		IDirect3DDevice9_SetRenderState(device, D3DRS_SLOPESCALEDEPTHBIAS, *(DWORD *)&slope);
	}
	IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, gl.scissor_test);
	if (gl.scissor_test)
	{
		RECT rectangle;

		rectangle.left = gl.scissor[0];
		rectangle.top = gl.scissor[1];
		rectangle.right = gl.scissor[0] + gl.scissor[2];
		rectangle.bottom = gl.scissor[1] + gl.scissor[3];
		IDirect3DDevice9_SetScissorRect(device, &rectangle);
	}
	if (debug.no_cull)
		IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
	if (debug.no_depth)
	{
		IDirect3DDevice9_SetRenderState(device, D3DRS_ZENABLE, FALSE);
		IDirect3DDevice9_SetRenderState(device, D3DRS_STENCILENABLE, FALSE);
	}
	if (debug.no_blend)
		IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, FALSE);
	viewport.X = (DWORD)(gl.viewport[0] < 0 ? 0 : gl.viewport[0]);
	viewport.Y = (DWORD)(gl.viewport[1] < 0 ? 0 : gl.viewport[1]);
	viewport.Width = (DWORD)gl.viewport[2];
	viewport.Height = (DWORD)gl.viewport[3];
	viewport.MinZ = (float)gl.depth_near;
	viewport.MaxZ = (float)gl.depth_far;
	shadow_viewport(device, &viewport);
}

static void apply_sampler(int sampler_register, struct texture *texture, const struct sampler *sampler)
{
	D3DDevice *device = gl.device;
	GLint min_filter = sampler ? sampler->min_filter : texture->min_filter;
	GLint mag_filter = sampler ? sampler->mag_filter : texture->mag_filter;
	GLfloat anisotropy = sampler ? sampler->anisotropy : texture->anisotropy;
	GLfloat lod_bias = sampler ? sampler->lod_bias : texture->lod_bias;
	const GLfloat *border = sampler ? sampler->border : texture->border;
	BOOL mipmapped = min_filter != GL_NEAREST && min_filter != GL_LINEAR;
	int top_level = texture->defined_levels > 0 ? texture->defined_levels - 1 : 0;

	if (texture->max_level < top_level)
		top_level = texture->max_level;
	if (debug.no_mips)
		top_level = 0;
	IDirect3DDevice9_SetTexture(device, (DWORD)sampler_register, texture->d3d);
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_ADDRESSU,
		address_mode(sampler ? sampler->wrap_s : texture->wrap_s));
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_ADDRESSV,
		address_mode(sampler ? sampler->wrap_t : texture->wrap_t));
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_ADDRESSW,
		address_mode(sampler ? sampler->wrap_r : texture->wrap_r));
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_MAGFILTER,
		mag_filter == GL_NEAREST ? D3DTEXF_POINT : D3DTEXF_LINEAR);
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_MINFILTER,
		anisotropy > 1.0f ? D3DTEXF_ANISOTROPIC :
		(min_filter == GL_NEAREST || min_filter == GL_NEAREST_MIPMAP_NEAREST ||
		min_filter == GL_NEAREST_MIPMAP_LINEAR) ? D3DTEXF_POINT : D3DTEXF_LINEAR);
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_MIPFILTER,
		!mipmapped || top_level == 0 ? D3DTEXF_NONE :
		(min_filter == GL_NEAREST_MIPMAP_NEAREST || min_filter == GL_LINEAR_MIPMAP_NEAREST) ? D3DTEXF_POINT :
		D3DTEXF_LINEAR);
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_MAXANISOTROPY,
		(DWORD)(anisotropy > 1.0f ? anisotropy : 1.0f));
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_MIPMAPLODBIAS, *(DWORD *)&lod_bias);
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_MAXMIPLEVEL, 0);
	IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_MINMIPLEVEL, (DWORD)top_level);
	{
		/* (the console's border is one of four colors, black or white,
		clear or opaque: the nearest; a motion tracker's 0x46000000 was
		taken as white) */
		D3DCOLOR color = border_color(border);
		D3DCOLOR alpha = (color >> 24) >= 0x80 ? 0xFF000000 : 0;
		D3DCOLOR white = ((color >> 16 & 0xFF) + (color >> 8 & 0xFF) + (color & 0xFF)) >= 3 * 0x80 ? 0x00FFFFFF : 0;

		IDirect3DDevice9_SetSamplerState(device, (DWORD)sampler_register, D3DSAMP_BORDERCOLOR,
			alpha ? alpha | white : 0);
	}
}

/* the texture a program's sampler reads, by its unit */
/* the texture a sampler of this type (slot: 2D, 3D, cube) reads on a unit:
that target's, or another's if it has none */
static struct texture *unit_texture(GLint unit, int wanted)
{
	struct texture *texture;
	int slot;

	if (unit < 0 || unit >= TEXTURE_UNITS)
		return NULL;
	texture = object_get(gl.textures[unit][wanted], _object_texture);
	if (texture && texture->d3d)
		return texture;
	for (slot = 0; slot < 3; slot++)
	{
		texture = object_get(gl.textures[unit][slot], _object_texture);
		if (texture && texture->d3d)
			return texture;
	}
	return NULL;
}

/* everything a draw needs but its vertices; FALSE if it cannot be drawn */
/* the draw framebuffer's targets and the textures sampled, for the log */
static void draw_log_targets_and_textures(struct program *program)
{
	struct framebuffer *framebuffer = object_get(gl.draw_framebuffer, _object_framebuffer);
	struct texture *color = framebuffer ? object_get(framebuffer->color, _object_texture) : NULL;
	struct texture *depth = framebuffer ? object_get(framebuffer->depth, _object_texture) : NULL;
	char textures[400];
	int index, length = 0;

	textures[0] = 0;
	for (index = 0; index < program->uniform_count && length < (int)sizeof(textures) - 24; index++)
	{
		struct uniform *uniform = &program->uniforms[index];
		struct texture *texture;

		if (!uniform->sampler || uniform->sampler_register < 0)
			continue;
		texture = unit_texture(uniform->unit, uniform->slot);
		{
			struct sampler *sampler = object_get(gl.samplers[uniform->unit], _object_sampler);
			const GLfloat *border = sampler ? sampler->border : texture ? texture->border : NULL;

			length += _snprintf(textures + length, sizeof(textures) - length, " s%d=%lux%lu%s[%x,%x b%08lx]",
				uniform->sampler_register, texture ? texture->width : 0, texture ? texture->height : 0,
				texture && texture->surface ? "(target)" : "",
				sampler ? sampler->wrap_s : texture ? texture->wrap_s : 0,
				sampler ? sampler->wrap_t : texture ? texture->wrap_t : 0,
				border ? (unsigned long)border_color(border) : 0UL);
		}
	}
	/* (each program's shaders once, to game:\glsl\p<program>.vs.glsl and so on) */
	{
		static GLuint dumped[256];
		static int dumped_count;
		int seen = 0, which;

		for (which = 0; which < dumped_count; which++)
			seen |= dumped[which] == gl.program;
		if (!seen && dumped_count < 256)
		{
			struct shader *stages[2];

			dumped[dumped_count++] = gl.program;
			/* (and its constants and uniforms as this draw has them) */
			{
				char path[64];
				FILE *file;
				int row, index;

				CreateDirectoryA("game:\\glsl", NULL);
				_snprintf(path, sizeof(path) - 1, "game:\\glsl\\p%u.constants.txt", gl.program);
				path[sizeof(path) - 1] = '\0';
				file = fopen(path, "wb");
				if (file)
				{
					for (index = 0; index < program->uniform_count; index++)
						fprintf(file, "uniform %s: vertex %d, pixel %d, sampler %d, count %d\n",
							program->uniforms[index].name, program->uniforms[index].vertex_register,
							program->uniforms[index].pixel_register, program->uniforms[index].sampler_register,
							program->uniforms[index].count);
					for (row = 0; row < program->vertex_constant_count; row++)
						fprintf(file, "vs c%d: %g %g %g %g\n", row, program->vertex_constants[row][0],
							program->vertex_constants[row][1], program->vertex_constants[row][2],
							program->vertex_constants[row][3]);
					for (row = 0; row < program->pixel_constant_count; row++)
						fprintf(file, "ps c%d: %g %g %g %g\n", row, program->pixel_constants[row][0],
							program->pixel_constants[row][1], program->pixel_constants[row][2],
							program->pixel_constants[row][3]);
					fclose(file);
				}
			}
			stages[0] = object_get(program->vertex, _object_shader);
			stages[1] = object_get(program->fragment, _object_shader);
			CreateDirectoryA("game:\\glsl", NULL);
			for (which = 0; which < 2; which++)
			{
				int text;

				for (text = 0; text < 2 && stages[which]; text++)
				{
					const char *body = text ? stages[which]->hlsl : stages[which]->source;
					char path[64];
					FILE *file;

					if (!body)
						continue;
					_snprintf(path, sizeof(path) - 1, "game:\\glsl\\p%u.%s.%s", gl.program, which ? "ps" : "vs",
						text ? "hlsl" : "glsl");
					path[sizeof(path) - 1] = '\0';
					file = fopen(path, "wb");
					if (file)
					{
						fputs(body, file);
						fclose(file);
					}
				}
			}
		}
	}
	x360_log("gl:   program %u, framebuffer %u: color %lux%lu, depth %lux%lu; textures%s", gl.program,
		gl.draw_framebuffer, color ? color->width : 0, color ? color->height : 0, depth ? depth->width : 0,
		depth ? depth->height : 0, textures);
}

/* whether this draw goes in the log (log_draws: the first 40; log_frame) */
static BOOL draw_logged(void)
{
	return (debug.log_draws && gl.draws < 40) || (debug.log_frame && gl.frame == debug.log_frame);
}

static BOOL program_skipped(GLuint program)
{
	int index;

	for (index = 0; index < debug.skip_program_count; index++)
	{
		if (debug.skip_programs[index] == program)
			return TRUE;
	}
	return FALSE;
}

static BOOL prepare_draw(struct program **program_out, struct shader **vertex_out)
{
	struct program *program = object_get(gl.program, _object_program);
	struct shader *vertex, *fragment;
	int index;

	if (!gl.ready || !program || !program->linked || program_skipped(gl.program))
		return FALSE;
	vertex = object_get(program->vertex, _object_shader);
	fragment = object_get(program->fragment, _object_shader);
	if (!vertex || !fragment || !vertex->vertex || !fragment->pixel)
		return FALSE;
	/* textures first: a resolve rebinds the targets */
	for (index = 0; index < program->uniform_count; index++)
	{
		struct uniform *uniform = &program->uniforms[index];
		struct texture *texture;

		if (!uniform->sampler || uniform->sampler_register < 0)
			continue;
		texture = unit_texture(uniform->unit, uniform->slot);
		if (texture)
			texture_resolve(texture);
	}
	if (!bind_targets())
		return FALSE;
	for (index = 0; index < program->uniform_count; index++)
	{
		struct uniform *uniform = &program->uniforms[index];
		struct texture *texture;

		if (!uniform->sampler || uniform->sampler_register < 0)
			continue;
		texture = unit_texture(uniform->unit, uniform->slot);
		if (texture && uniform->slot == 0 && ((debug.white_units >> uniform->unit) & 1))
		{
			/* bring-up: white_unit=N samples white on texture unit N */
			static D3DTexture *white;

			if (!white && SUCCEEDED(IDirect3DDevice9_CreateTexture(gl.device, 1, 1, 1, 0,
				(D3DFORMAT)MAKELEFMT(D3DFMT_LIN_A8R8G8B8), 0, &white, NULL)))
			{
				D3DLOCKED_RECT locked;

				IDirect3DTexture9_LockRect(white, 0, &locked, NULL, 0);
				memset(locked.pBits, 0xff, 4);
				IDirect3DTexture9_UnlockRect(white, 0);
			}
			IDirect3DDevice9_SetTexture(gl.device, (DWORD)uniform->sampler_register, (D3DBaseTexture *)white);
		}
		else if (texture)
			apply_sampler(uniform->sampler_register, texture,
				object_get(gl.samplers[uniform->unit], _object_sampler));
		else
			IDirect3DDevice9_SetTexture(gl.device, (DWORD)uniform->sampler_register, NULL);
	}
	apply_render_state();
	/* (the vertex shader is set with the vertices, setup_vertices: the one
	bound to their declaration) */
	IDirect3DDevice9_SetPixelShader(gl.device, debug.green && gl.green_pixel ? gl.green_pixel : fragment->pixel);
	if (debug.simple_world && vertex->inputs == 0x19f && gl.simple_vertex && gl.green_pixel)
	{
		/* bring-up: the world's draws with c0-c3 alone, green wireframe */
		IDirect3DDevice9_SetVertexShader(gl.device, debug.topdown && gl.topdown_vertex ? gl.topdown_vertex :
			gl.simple_vertex);
		IDirect3DDevice9_SetPixelShader(gl.device, gl.green_pixel);
		IDirect3DDevice9_SetRenderState(gl.device, D3DRS_FILLMODE, D3DFILL_WIREFRAME);
		IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ZENABLE, FALSE);
		IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ALPHABLENDENABLE, FALSE);
		IDirect3DDevice9_SetRenderState(gl.device, D3DRS_CULLMODE, D3DCULL_NONE);
	}
	if (draw_logged())
	{
		x360_log("gl:   viewport %d %d %d %d z %.4f-%.4f, scissor %d (%d %d %d %d), depth %d func 0x%x mask %d, blend %d 0x%x 0x%x, "
			"cull %d 0x%x 0x%x, colors %d%d%d%d, constants %d/%d, target %p/%p",
			gl.viewport[0], gl.viewport[1], gl.viewport[2], gl.viewport[3], gl.depth_near, gl.depth_far, gl.scissor_test, gl.scissor[0],
			gl.scissor[1], gl.scissor[2], gl.scissor[3], gl.depth_test, gl.depth_func, gl.depth_mask, gl.blend,
			gl.blend_source, gl.blend_destination, gl.cull_face, gl.cull_mode, gl.front_face, gl.color_mask[0],
			gl.color_mask[1], gl.color_mask[2], gl.color_mask[3], program->vertex_constant_count,
			program->pixel_constant_count, (void *)gl.bound_color, (void *)gl.bound_depth);
		draw_log_targets_and_textures(program);
	}
	constants_apply(program);
	*program_out = program;
	*vertex_out = vertex;
	return TRUE;
}

/* the vertex declaration and streams for vertices [0, vertex_end) of the
attributes the vertex shader reads */
/* (a draw's base vertex, applied to its streams' addresses: the GPU's own
base vertex does not take a negative one, which the renderer's draws from
the mirror use) */
static long draw_base_vertex;

/* A stream's byte order is its fetch constant's (the declaration's is not
used): the map's vertices are little-endian and read as they are; the
game's own are the CPU's and keep the default (8IN32). The field is set
through the dword: the SDK's bitfields are laid out from the low bit by
Microsoft's compiler, from the high bit by this one. */
static void fetch_little_endian(D3DVertexBuffer *stream)
{
	stream->Format.dword[1] = (stream->Format.dword[1] & ~3UL) | GPUENDIAN_NONE;
}

/* The console's vertex shaders fetch their inputs with formats and strides
written into their code, which D3DVertexShader_Bind sets from a declaration
and the streams' strides; a shader never bound fetches with the compiler's
defaults (32-bit floats, the CPU's byte order). Each pairing of a shader
with a layout gets a shader object of its own, bound once, so a binding is
never changed while the GPU may still run draws made with it. */
struct bound_shader
{
	struct shader *shader;
	D3DVertexDeclaration *declaration;
	DWORD strides[ATTRIBUTES + 1];
	D3DVertexShader *bound;
	struct bound_shader *next;
};

static struct bound_shader *bound_shaders[CACHE_BUCKETS];

static D3DVertexShader *vertex_shader_bound(struct shader *shader, D3DVertexDeclaration *declaration,
	const DWORD *strides, int stream_count)
{
	/* (the last one found first: a run of draws shares its shader) */
	static struct bound_shader *last;
	struct bound_shader *entry;
	static unsigned long made;
	unsigned long bucket;

	if (!shader->code)
		return NULL;
	if (last && last->shader == shader && last->declaration == declaration &&
		!memcmp(last->strides, strides, sizeof(last->strides)))
	{
		return last->bound;
	}
	bucket = cache_hash(2166136261UL, &shader, sizeof(shader));
	bucket = cache_hash(bucket, &declaration, sizeof(declaration));
	bucket = cache_hash(bucket, strides, sizeof(entry->strides)) % CACHE_BUCKETS;
	for (entry = bound_shaders[bucket]; entry; entry = entry->next)
	{
		if (entry->shader == shader && entry->declaration == declaration &&
			!memcmp(entry->strides, strides, sizeof(entry->strides)))
		{
			last = entry;
			return entry->bound;
		}
	}
	entry = calloc(1, sizeof(*entry));
	if (!entry)
		return NULL;
	last = entry;
	entry->shader = shader;
	entry->declaration = declaration;
	memcpy(entry->strides, strides, sizeof(entry->strides));
	entry->bound = D3DDevice_CreateVertexShader(((LPD3DXBUFFER)shader->code)->lpVtbl->GetBufferPointer((LPD3DXBUFFER)shader->code));
	if (entry->bound)
		D3DVertexShader_Bind(entry->bound, 0, declaration, entry->strides, NULL);
	entry->next = bound_shaders[bucket];
	bound_shaders[bucket] = entry;
	if (++made == 1 || made % 100 == 0)
		x360_log("gl: %lu vertex shader bindings (%d streams in the latest)", made, stream_count);
	return entry->bound;
}
/* A draw's constant attributes (a value every vertex reads: a decal's
tint, a model's color) are copied out once a vertex, as the GPU has no
stream that every vertex reads. The same values for as many vertices or
fewer are the same bytes, so the frame's copies are kept by their values
(forgotten with the indices', index_reuse_epoch): a split screen's views
draw the same models with the same values, and the copy made for the
first view serves the others. */
#define CONSTANT_REUSE_SLOTS 256

static struct constant_reuse
{
	unsigned long epoch;
	int count;
	float values[ATTRIBUTES * 4];
	unsigned long vertices;
	unsigned char *copy;
} constant_reuses[CONSTANT_REUSE_SLOTS];

static struct constant_reuse *constant_reuse_slot(const float *values, int count)
{
	const unsigned long *words = (const unsigned long *)values;
	unsigned long hash = 2166136261UL;
	int index;

	for (index = 0; index < count * 4; index++)
		hash = (hash ^ words[index]) * 16777619UL;
	return &constant_reuses[(hash ^ (hash >> 15)) % CONSTANT_REUSE_SLOTS];
}

/* bring-up (deindex): the draw's indices, its vertices copied out in their order */
static const unsigned short *deindex_indices;
static unsigned long deindex_count;

static BOOL setup_vertices(struct shader *vertex, unsigned long vertex_start, unsigned long vertex_end)
{
	D3DVERTEXELEMENT9 elements[ATTRIBUTES + 1];
	static D3DVertexBuffer stream_headers[2][ATTRIBUTES + 1];
	D3DVertexBuffer *streams = stream_headers[gl.frame_half];
	int element_count = 0, stream_count = 0;
	DWORD strides[ATTRIBUTES + 1];
	int stream_of_binding[BINDINGS];
	float *constants = NULL;
	int constant_stream = -1, constant_count = 0;
	int index;

	for (index = 0; index < BINDINGS; index++)
		stream_of_binding[index] = -1;
	memset(strides, 0, sizeof(strides));
	/* (the elements' padding too: the declarations are found again by their
	bytes, and a byte left from the stack made a copy of one already made) */
	memset(elements, 0, sizeof(elements));
	again.in_place = !deindex_indices && !draw_base_vertex;
	for (index = 0; index < ATTRIBUTES; index++)
	{
		struct attribute *attribute = &gl.attributes[index];
		BOOL packed = (vertex->packed_inputs >> index) & 1;
		D3DVERTEXELEMENT9 *element;

		if (!((vertex->inputs >> index) & 1))
			continue;
		element = &elements[element_count++];
		element->Method = D3DDECLMETHOD_DEFAULT;
		element->Usage = D3DDECLUSAGE_TEXCOORD;
		element->UsageIndex = (BYTE)index;
		if (attribute->enabled && attribute->binding < BINDINGS && gl.bindings[attribute->binding].buffer &&
			((attribute->relative_offset & 3) || (gl.bindings[attribute->binding].stride & 3)))
		{
			/* (the GPU fetches whole words: an attribute not on a word of its
			vertex, such as a model vertex's node weight at byte 30, is copied
			to a stream of its own, a word a vertex) */
			struct binding *binding = &gl.bindings[attribute->binding];
			struct buffer *buffer = object_get(binding->buffer, _object_buffer);
			unsigned long element_bytes = attribute_bytes(attribute, packed);
			unsigned long slot = (element_bytes + 3) & ~3UL;
			unsigned long stride = (unsigned long)binding->stride;
			unsigned long vertex_index;
			unsigned char *copy;
			int stream;

			if (!buffer || !buffer->data || !vertex_end || element_bytes > 16)
				return FALSE;
			again.in_place = FALSE;
			copy = ring_reserve(gl.vertex_ring, RING_VERTEX_SIZE, &gl.vertex_ring_offset, slot * vertex_end);
			if (!copy)
				return FALSE;
			memset(copy, 0, slot * vertex_end);
			for (vertex_index = 0; vertex_index < vertex_end; vertex_index++)
			{
				long source = (long)binding->offset + ((long)vertex_index + draw_base_vertex) * (long)stride +
					(long)attribute->relative_offset;

				if (source >= 0 && (unsigned long)source + element_bytes <= buffer->size)
					memcpy(copy + vertex_index * slot, buffer->data + source, element_bytes);
			}
			stream = stream_count++;
			XGSetVertexBufferHeader(slot * vertex_end, 0, 0, 0, &streams[stream]);
			XGOffsetResourceAddress((D3DResource *)&streams[stream], copy);
			if (buffer->alias)
				fetch_little_endian(&streams[stream]);
			IDirect3DDevice9_SetStreamSource(gl.device, (UINT)stream, &streams[stream], 0, (UINT)slot);
			strides[stream] = slot;
			element->Stream = (WORD)stream;
			element->Offset = 0;
			element->Type = vertex_type(attribute, packed);
		}
		else if (attribute->enabled && attribute->binding < BINDINGS && gl.bindings[attribute->binding].buffer)
		{
			struct binding *binding = &gl.bindings[attribute->binding];
			int stream = stream_of_binding[attribute->binding];

			if (stream < 0)
			{
				struct buffer *buffer = object_get(binding->buffer, _object_buffer);
				unsigned long stride = (unsigned long)binding->stride;
				unsigned long bytes, needed;
				unsigned char *copy;

				if (!buffer || !buffer->data || (unsigned long)binding->offset >= buffer->size)
					return FALSE;
				/* (read where it is: buffers are in memory the GPU reads) */
				copy = buffer->data + binding->offset;
				bytes = buffer->size - (unsigned long)binding->offset;
				/* (the vertices the draw reads, from the base vertex's on: a
				stream as long as the rest of a big buffer is megabytes the
				GPU never reads, which Xenia will not map) */
				needed = stride ? stride * (vertex_end + (draw_base_vertex > 0 ? (unsigned long)draw_base_vertex : 0))
					: 64;
				if (!deindex_indices && needed < bytes)
					bytes = needed;
				if (deindex_indices)
				{
					unsigned long k;

					bytes = stride * deindex_count;
					copy = ring_reserve(gl.vertex_ring, RING_VERTEX_SIZE, &gl.vertex_ring_offset, bytes);
					if (!copy)
						return FALSE;
					for (k = 0; k < deindex_count; k++)
					{
						long at = (long)binding->offset + ((long)deindex_indices[k] + draw_base_vertex) * (long)stride;

						if (at >= 0 && (unsigned long)at + stride <= buffer->size)
						{
							memcpy(copy + k * stride, buffer->data + at, stride);
							if (debug.deindex_swap && stride >= 12 && attribute->binding == gl.attributes[0].binding)
							{
								/* bring-up: positions made the CPU's floats */
								unsigned long word, w;

								for (w = 0; w < 3; w++)
								{
									memcpy(&word, copy + k * stride + w * 4, 4);
									word = __builtin_bswap32(word);
									memcpy(copy + k * stride + w * 4, &word, 4);
								}
							}
						}
						else
							memset(copy + k * stride, 0, stride);
					}
				}
				else if (((UINT_PTR)copy & 3) || debug.copy_vertices)
				{
					/* (a stream starts on 4 bytes: an odd one is copied) */
					again.in_place = FALSE;
					/* (from the buffer's start: the base vertex's are in it) */
					bytes = needed;
					if ((unsigned long)binding->offset + bytes > buffer->size)
						bytes = buffer->size - (unsigned long)binding->offset;
					copy = ring_reserve(gl.vertex_ring, RING_VERTEX_SIZE, &gl.vertex_ring_offset, bytes);
					if (!copy)
						return FALSE;
					ring_copy(copy, buffer->data + binding->offset, bytes);
				}
				else if (buffer->alias)
				{
					/* (read in place: the GPU may still be reading it when the
					game next writes it, which a lock of it asks about) */
					reads_mark(copy, bytes);
				}
				if (draw_base_vertex && !deindex_indices)
				{
					copy += draw_base_vertex * (long)stride;
					bytes = (unsigned long)((long)bytes - draw_base_vertex * (long)stride);
				}
				stream = stream_count++;
				stream_of_binding[attribute->binding] = stream;
				XGSetVertexBufferHeader(bytes, 0, 0, 0, &streams[stream]);
				XGOffsetResourceAddress((D3DResource *)&streams[stream], copy);
				/* (the map's vertices are little-endian: the stream reads them so) */
				{
					static int shown;
					DWORD before = streams[stream].Format.dword[1];

					if (buffer->alias)
						fetch_little_endian(&streams[stream]);
					if (shown < 4)
					{
						shown++;
						x360_log("gl: stream fetch constant %08lx %08lx (was %08lx)", (unsigned long)streams[stream].Format.dword[0],
							(unsigned long)streams[stream].Format.dword[1], (unsigned long)before);
					}
				}
				if (debug.rebind)
					IDirect3DDevice9_SetStreamSource(gl.device, (UINT)stream, NULL, 0, 0);
				IDirect3DDevice9_SetStreamSource(gl.device, (UINT)stream, &streams[stream], 0, (UINT)stride);
				strides[stream] = stride;
			}
			element->Stream = (WORD)stream;
			element->Offset = (WORD)attribute->relative_offset;
			element->Type = vertex_type(attribute, packed);
			if (draw_logged())
			{
				struct buffer *buffer = object_get(binding->buffer, _object_buffer);
				unsigned long at = (unsigned long)binding->offset + vertex_start * (unsigned long)binding->stride +
					attribute->relative_offset;
				const unsigned char *bytes = buffer && buffer->data && at + 16 <= buffer->size ? buffer->data + at : NULL;

				x360_log("gl:     attribute %d: size %d type 0x%x%s%s%s, offset %u, stride %d, declared 0x%08lx; "
					"vertex %lu: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x", index,
					attribute->size, attribute->type, attribute->normalized ? " normalized" : "",
					attribute->integer ? " integer" : "", packed ? " packed" : "", attribute->relative_offset,
					binding->stride, (unsigned long)element->Type, vertex_start,
					bytes ? bytes[0] : 0, bytes ? bytes[1] : 0, bytes ? bytes[2] : 0, bytes ? bytes[3] : 0,
					bytes ? bytes[4] : 0, bytes ? bytes[5] : 0, bytes ? bytes[6] : 0, bytes ? bytes[7] : 0,
					bytes ? bytes[8] : 0, bytes ? bytes[9] : 0, bytes ? bytes[10] : 0, bytes ? bytes[11] : 0,
					bytes ? bytes[12] : 0, bytes ? bytes[13] : 0, bytes ? bytes[14] : 0, bytes ? bytes[15] : 0);
			}
		}
		else
		{
			/* a constant attribute: from one vertex, read by every vertex */
			again.in_place = FALSE;
			if (!constants)
			{
				/* (put together in cached memory, then copied into the ring) */
				static float staged[ATTRIBUTES * 4];

				constants = staged;
				constant_stream = stream_count++;
			}
			/* (packed: only the constant attributes, one after another) */
			memcpy(constants + constant_count * 4, attribute->value, 16);
			if (draw_logged())
				x360_log("gl:     attribute %d: constant %g %g %g %g", index, attribute->value[0], attribute->value[1],
					attribute->value[2], attribute->value[3]);
			element->Stream = (WORD)constant_stream;
			element->Offset = (WORD)(constant_count * 16);
			constant_count++;
			element->Type = (D3DDECLTYPE_FLOAT4 & ~D3DDECLTYPE_ENDIAN_MASK) |
				(GPUENDIAN_NONE << D3DDECLTYPE_ENDIAN_SHIFT);
		}
	}
	if (constants)
	{
		/* (big-endian floats written here: swapped to the GPU's order, as the
		format has none of its own) */
		int value;
		unsigned long stride = 0, bytes = (unsigned long)constant_count * 16;
		float *data = constants;

		for (value = 0; value < constant_count * 4; value++)
		{
			unsigned long word;

			memcpy(&word, &constants[value], 4);
			word = __builtin_bswap32(word);
			memcpy(&constants[value], &word, 4);
		}
		if (debug.constant_stream)
		{
			data = ring_reserve(gl.vertex_ring, RING_VERTEX_SIZE, &gl.vertex_ring_offset, bytes);
			if (!data)
				return FALSE;
			ring_copy(data, constants, bytes);
		}
		else
		{
			/* (every vertex its own copy, rather than one read by all) */
			unsigned long vertex_index;

			unsigned long vertices;

			/* (only the vertices drawn: the stream starts that many before
			its copies, which the draw never reads) */
			stride = (unsigned long)constant_count * 16;
			if (vertex_end <= vertex_start)
				vertex_end = vertex_start + 1;
			vertices = vertex_end - vertex_start;
			{
				struct constant_reuse *reuse = constant_reuse_slot(constants, constant_count);

				if (reuse->epoch == index_reuse_epoch && reuse->count == constant_count &&
					reuse->vertices >= vertices && !memcmp(reuse->values, constants, stride))
				{
					data = (float *)reuse->copy;
					X360_COUNT(constant_reuses, 1);
					X360_COUNT(constant_reused_bytes, stride * vertices);
				}
				else
				{
					data = ring_reserve(gl.vertex_ring, RING_VERTEX_SIZE, &gl.vertex_ring_offset, stride * vertices);
					if (!data)
						return FALSE;
					for (vertex_index = 0; vertex_index < vertices; vertex_index++)
						ring_copy((unsigned char *)data + vertex_index * stride, constants, stride);
					/* (a ring that wrapped for this one forgot the others,
					not this) */
					reuse->epoch = index_reuse_epoch;
					reuse->count = constant_count;
					memcpy(reuse->values, constants, stride);
					reuse->vertices = vertices;
					reuse->copy = (unsigned char *)data;
				}
			}
			if ((UINT_PTR)data < vertex_start * stride + 0x100000)
			{
				x360_log("gl: a draw's constant attributes cannot start %lu vertices back", vertex_start);
				return FALSE;
			}
			data = (float *)((unsigned char *)data - vertex_start * stride);
			bytes = stride * vertex_end;
		}
		XGSetVertexBufferHeader(bytes, 0, 0, 0, &streams[constant_stream]);
		XGOffsetResourceAddress((D3DResource *)&streams[constant_stream], data);
		/* (swapped above: the GPU's byte order) */
		fetch_little_endian(&streams[constant_stream]);
		IDirect3DDevice9_SetStreamSource(gl.device, (UINT)constant_stream, &streams[constant_stream], 0,
			(UINT)stride);
		strides[constant_stream] = stride;
	}
	{
		D3DVertexDeclaration *declaration = declaration_get(elements, element_count);

		IDirect3DDevice9_SetVertexDeclaration(gl.device, declaration);
		/* the vertex shader as bound to these vertices (vertex_shader_bound),
		else as it is */
		if (draw_logged())
			x360_log("gl:     shader %p bound %d", (void *)vertex->vertex, (int)D3DVertexShader_IsBound(vertex->vertex));
		if (!(debug.simple_world && vertex->inputs == 0x19f && gl.simple_vertex && gl.green_pixel))
		{
			D3DVertexShader *bound = declaration ? vertex_shader_bound(vertex, declaration, strides, stream_count) :
				NULL;

			IDirect3DDevice9_SetVertexShader(gl.device, bound ? bound : vertex->vertex);
		}
	}
	return TRUE;
}

static D3DPRIMITIVETYPE primitive_type(GLenum mode, unsigned long *count)
{
	switch (mode)
	{
	case GL_POINTS: return D3DPT_POINTLIST;
	case GL_LINES: return D3DPT_LINELIST;
	case GL_LINE_STRIP: return D3DPT_LINESTRIP;
	case GL_TRIANGLE_STRIP: return D3DPT_TRIANGLESTRIP;
	case GL_TRIANGLE_FAN: return D3DPT_TRIANGLEFAN;
	default: *count -= *count % 3; return D3DPT_TRIANGLELIST;
	}
}

static unsigned long frame_first_draw;

/* bring-up: the draw framebuffer's color after one of a frame's draws */
static void dump_after_draw(unsigned long index)
{
	struct framebuffer *framebuffer = object_get(gl.draw_framebuffer, _object_framebuffer);
	struct texture *color = framebuffer ? object_get(framebuffer->color, _object_texture) : NULL;
	D3DLOCKED_RECT locked;
	unsigned long size;
	unsigned char *linear;
	char path[64];
	FILE *file;
	int which, wanted = 0;

	for (which = 0; which < debug.dump_draw_count; which++)
		wanted |= debug.dump_draws[which] == index;
	if (!wanted || !color || !color->surface || !color->d3d)
		return;
	color->unresolved = TRUE;
	texture_resolve(color);
	IDirect3DDevice9_BlockUntilIdle(gl.device);
	size = color->width * color->height * 4;
	linear = malloc(size);
	if (!linear)
		return;
	IDirect3DTexture9_LockRect((D3DTexture *)color->d3d, 0, &locked, NULL, D3DLOCK_READONLY);
	XGUntileSurface(linear, color->width * 4, NULL, locked.pBits, color->width, color->height, NULL, 4);
	IDirect3DTexture9_UnlockRect((D3DTexture *)color->d3d, 0);
	/* and its depth, after the color */
	{
		struct texture *depth = framebuffer ? object_get(framebuffer->depth, _object_texture) : NULL;
		static D3DTexture *depth_copy;

		if (depth && depth->surface && depth->width == color->width && depth->height == color->height)
		{
			if (!depth_copy)
				IDirect3DDevice9_CreateTexture(gl.device, color->width, color->height, 1, 0, D3DFMT_D24S8, 0,
					&depth_copy, NULL);
			if (depth_copy)
			{
				D3DRECT rectangle = { 0, 0, (LONG)color->width, (LONG)color->height };
				D3DPOINT point = { 0, 0 };
				unsigned char *depth_linear = malloc(size);

				IDirect3DDevice9_SetRenderTarget(gl.device, 0, color->surface);
				IDirect3DDevice9_SetDepthStencilSurface(gl.device, depth->surface);
				IDirect3DDevice9_Resolve(gl.device, D3DRESOLVE_DEPTHSTENCIL, &rectangle, (D3DBaseTexture *)depth_copy,
					&point, 0, 0, NULL, 1.0f, 0, NULL);
				IDirect3DDevice9_BlockUntilIdle(gl.device);
				gl.bound_color = color->surface;
				gl.bound_depth = depth->surface;
				gl.bound_screen = FALSE;
				if (depth_linear)
				{
					IDirect3DTexture9_LockRect(depth_copy, 0, &locked, NULL, D3DLOCK_READONLY);
					XGUntileSurface(depth_linear, color->width * 4, NULL, locked.pBits, color->width, color->height,
						NULL, 4);
					IDirect3DTexture9_UnlockRect(depth_copy, 0);
					_snprintf(path, sizeof(path) - 1, "game:\\depth%lu.raw", index);
					path[sizeof(path) - 1] = '\0';
					file = fopen(path, "wb");
					if (file)
					{
						fwrite(depth_linear, 1, size, file);
						fclose(file);
					}
					free(depth_linear);
				}
			}
		}
	}
	_snprintf(path, sizeof(path) - 1, "game:\\draw%lu.raw", index);
	path[sizeof(path) - 1] = '\0';
	file = fopen(path, "wb");
	if (file)
	{
		fwrite(linear, 1, size, file);
		fclose(file);
		x360_log("gl: draw %lu of frame %lu: %lux%lu picture in %s", index, gl.frame, color->width, color->height,
			path);
	}
	free(linear);
}

/* a draw's indices less a base below 0 (draw_timed), written in cached
memory, then copied into the ring */
static unsigned char folded_indices[0x40000];

static void draw_timed(GLenum mode, unsigned long first, unsigned long count, GLenum index_type,
	const void *indices, long base_vertex);

/* ---------- indices copied once a frame

A draw's indices are copied into the index ring, and read for the lowest
and highest vertex they name. A split screen draws the level's and the
models' same index ranges in every view, so each was read and copied once
a view (on Blood Gulch with 4 players, about 280 KB of indices a frame).
The first copy in a frame is kept by where it came from: a later draw of
the same range, from the same buffer with the same bytes (its generation),
with the same base vertex, points the GPU at the copy the frame already
has. The copies are forgotten at each present and when the ring wraps
(index_reuse_epoch). The first and last index are compared too, as a
check on the generation. */
#define INDEX_REUSE_SLOTS 4096

static struct index_reuse
{
	unsigned long epoch;
	const struct buffer *buffer;
	const unsigned char *data;
	unsigned long generation, offset, count, index_bytes;
	long base_vertex;
	unsigned long first_index, last_index;
	/* what the draw found and made: the indices' range, and their copy */
	unsigned long lowest, highest;
	void *copy;
} index_reuses[INDEX_REUSE_SLOTS];

static unsigned long index_word(const unsigned char *source, unsigned long index, unsigned long index_bytes)
{
	return index_bytes == 4 ? ((const unsigned long *)source)[index] : ((const unsigned short *)source)[index];
}

static struct index_reuse *index_reuse_slot(const struct buffer *buffer, unsigned long offset, unsigned long count,
	unsigned long index_bytes, long base_vertex)
{
	unsigned long hash = (unsigned long)(UINT_PTR)buffer->data;

	hash = hash * 31 + offset;
	hash = hash * 31 + count;
	hash = hash * 31 + index_bytes;
	hash = hash * 31 + (unsigned long)base_vertex;
	hash ^= hash >> 13;
	return &index_reuses[(hash * 2654435761UL >> 7) % INDEX_REUSE_SLOTS];
}

static BOOL index_reuse_matches(const struct index_reuse *reuse, const struct buffer *buffer, unsigned long offset,
	unsigned long count, unsigned long index_bytes, long base_vertex, const unsigned char *source)
{
	return reuse->epoch == index_reuse_epoch && reuse->buffer == buffer && reuse->data == buffer->data &&
		reuse->generation == buffer->generation && reuse->offset == offset && reuse->count == count &&
		reuse->index_bytes == index_bytes && reuse->base_vertex == base_vertex && count &&
		reuse->first_index == index_word(source, 0, index_bytes) &&
		reuse->last_index == index_word(source, count - 1, index_bytes);
}

static void draw(GLenum mode, unsigned long first, unsigned long count, GLenum index_type, const void *indices,
	long base_vertex)
{
	LARGE_INTEGER start;

	unsigned long long ticks = x360_ticks();

	STATS_NOW(start);
	draw_timed(mode, first, count, index_type, indices, base_vertex);
	stats.draw_ms += stats_ms_since(start);
	x360_frame_counters.device_ticks += x360_ticks() - ticks;
}

static void draw_timed(GLenum mode, unsigned long first, unsigned long count, GLenum index_type,
	const void *indices, long base_vertex)
{
	struct program *program;
	struct shader *vertex;
	D3DPRIMITIVETYPE type;
	unsigned long vertex_end = first + count;

	again.valid = FALSE;
	debug_load();
	if (debug.zclear_draw && gl.draws - frame_first_draw == debug.zclear_draw - 1)
	{
		/* bring-up: zclear_draw=K clears depth before each frame's draw K - 1 */
		D3DVECTOR4 none = { 0.0f, 0.0f, 0.0f, 0.0f };

		bind_targets();
		if (gl.bound_depth)
		{
			IDirect3DDevice9_SetRenderState(gl.device, D3DRS_SCISSORTESTENABLE, FALSE);
			IDirect3DDevice9_ClearF(gl.device, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, NULL, &none, 1.0f, 0);
		}
	}
	LARGE_INTEGER part;

	STATS_NOW(part);
	if (debug.no_draws || !count || !prepare_draw(&program, &vertex))
		return;
	stats.prepare_ms += stats_ms_since(part);
	STATS_NOW(part);
	type = primitive_type(mode, &count);
	if (!count)
		return;
	if (index_type)
	{
		struct buffer *buffer = object_get(gl.element_buffer, _object_buffer);
		unsigned long index_bytes = index_type == GL_UNSIGNED_INT ? 4 : 2;
		unsigned long offset = (unsigned long)(UINT_PTR)indices;
		const unsigned char *source;
		void *copy;
		static D3DIndexBuffer index_headers[2];
		unsigned long index, highest = 0, lowest = ~0UL;
		BOOL fold_base;
		struct index_reuse *reuse = NULL;
		BOOL reused = FALSE;
		unsigned long scanned_lowest, scanned_highest;

		if (!buffer || !buffer->data || offset + count * index_bytes > buffer->size)
			return;
		source = buffer->data + offset;
		/* (the bring-up switches that change the indices copy them each time) */
		if (count && !debug.first_indices && !debug.deindex && !debug.index_le)
		{
			reuse = index_reuse_slot(buffer, offset, count, index_bytes, base_vertex);
			reused = index_reuse_matches(reuse, buffer, offset, count, index_bytes, base_vertex, source);
		}
		if (reused)
		{
			lowest = reuse->lowest;
			highest = reuse->highest;
		}
		for (index = 0; !reused && index < count; index++)
		{
			/* (indices are the machine's words: the game's, and a model's
			made so as it loads, rasterizer_xbox_hardware_geometry.c) */
			unsigned long value = index_bytes == 4 ? ((const unsigned long *)source)[index] :
				((const unsigned short *)source)[index];

			if (index_bytes == 2 && value == 0xffff)
				continue;
			if (value > highest)
				highest = value;
			if (value < lowest)
				lowest = value;
		}
		if (lowest > highest)
			lowest = highest;
		scanned_lowest = lowest;
		scanned_highest = highest;
		if ((debug.skip_based && base_vertex) || (debug.skip_unbased && !base_vertex && mode == GL_TRIANGLES))
			return;
		if (debug.first_indices && mode == GL_TRIANGLES && count > debug.first_indices)
			count = debug.first_indices;
		if (debug.deindex && index_bytes == 2 && mode == GL_TRIANGLES)
		{
			/* bring-up: the same triangles without the index buffer */
			deindex_indices = (const unsigned short *)(buffer->data + offset);
			deindex_count = count;
			draw_base_vertex = base_vertex;
			if (setup_vertices(vertex, 0, count))
				IDirect3DDevice9_DrawVertices(gl.device, type, 0, (UINT)count);
			deindex_indices = NULL;
			draw_base_vertex = 0;
			gl.draws++;
			targets_written();
			return;
		}
		/* (a base below 0 would start the streams before their buffers,
		memory the draw never reads but that need not be there: Xenia drops
		such a draw. The base is taken off the indices instead, when none of
		them goes below 0) */
		fold_base = base_vertex < 0 && (long)lowest + base_vertex >= 0 && !debug.index_le &&
			count * index_bytes <= sizeof(folded_indices);
		if (fold_base)
		{
			lowest = (unsigned long)((long)lowest + base_vertex);
			highest = (unsigned long)((long)highest + base_vertex);
		}
		/* (vertices by index: the base is in the streams' addresses) */
		vertex_end = highest + 1;
		draw_base_vertex = fold_base ? 0 : base_vertex;
		if (reused)
		{
			copy = reuse->copy;
			X360_COUNT(index_reuses, 1);
			X360_COUNT(index_reused_bytes, count * index_bytes);
		}
		else
			copy = ring_reserve(gl.index_ring, RING_INDEX_SIZE, &gl.index_ring_offset, count * index_bytes);
		stats.index_ms += stats_ms_since(part);
		STATS_NOW(part);
		if (!copy || !setup_vertices(vertex, lowest, vertex_end))
		{
			draw_base_vertex = 0;
			return;
		}
		stats.vertices_ms += stats_ms_since(part);
		STATS_NOW(part);
		draw_base_vertex = 0;
		if (fold_base && !reused)
		{
			for (index = 0; index < count; index++)
			{
				if (index_bytes == 4)
					((unsigned long *)folded_indices)[index] =
						(unsigned long)((long)((const unsigned long *)source)[index] + base_vertex);
				else
				{
					unsigned short value = ((const unsigned short *)source)[index];

					((unsigned short *)folded_indices)[index] =
						value == 0xffff ? value : (unsigned short)((long)value + base_vertex);
				}
			}
			source = folded_indices;
		}
		if (!reused)
		{
			ring_copy(copy, source, count * index_bytes);
			if (reuse)
			{
				/* (kept for the frame's next draw of the same range; the
				checks are on the buffer's own indices, not the folded ones) */
				const unsigned char *own = buffer->data + offset;

				reuse->epoch = index_reuse_epoch;
				reuse->buffer = buffer;
				reuse->data = buffer->data;
				reuse->generation = buffer->generation;
				reuse->offset = offset;
				reuse->count = count;
				reuse->index_bytes = index_bytes;
				reuse->base_vertex = base_vertex;
				reuse->first_index = index_word(own, 0, index_bytes);
				reuse->last_index = index_word(own, count - 1, index_bytes);
				reuse->lowest = scanned_lowest;
				reuse->highest = scanned_highest;
				reuse->copy = copy;
			}
		}
		XGSetIndexBufferHeader(count * index_bytes, 0, index_bytes == 4 ? D3DFMT_INDEX32 : debug.index_le ? D3DFMT_LE_INDEX16 : D3DFMT_INDEX16, 0,
			0, &index_headers[gl.frame_half]);
		XGOffsetResourceAddress((D3DResource *)&index_headers[gl.frame_half], copy);
		if (debug.rebind)
			IDirect3DDevice9_SetIndices(gl.device, NULL);
		IDirect3DDevice9_SetIndices(gl.device, &index_headers[gl.frame_half]);
		if (draw_logged())
			x360_log("gl: draw %lu: indexed %lu (vertices to %lu, base %ld), mode 0x%x, program %u, inputs 0x%lx",
				gl.draws, count, vertex_end, base_vertex, mode, gl.program, vertex->inputs);
		if (draw_logged() && gl.attributes[0].enabled && gl.attributes[0].binding < BINDINGS)
		{
			/* (the first indices and their positions as the GPU reads them) */
			struct binding *binding = &gl.bindings[gl.attributes[0].binding];
			struct buffer *positions = object_get(binding->buffer, _object_buffer);
			int shown;

			for (shown = 0; shown < 6 && (unsigned long)shown < count && positions && positions->data; shown++)
			{
				unsigned long value = index_bytes == 4 ? ((const unsigned long *)source)[shown] :
					((const unsigned short *)source)[shown];
				long at = (long)binding->offset + ((long)value + base_vertex) * (long)binding->stride +
					(long)gl.attributes[0].relative_offset;
				float xyz[3] = { 0.0f, 0.0f, 0.0f };
				int axis;

				if (at >= 0 && (unsigned long)at + 12 <= positions->size)
				{
					for (axis = 0; axis < 3; axis++)
					{
						unsigned long word;

						memcpy(&word, positions->data + at + axis * 4, 4);
						word = __builtin_bswap32(word);
						memcpy(&xyz[axis], &word, 4);
					}
				}
				{
					struct program *current = object_get(gl.program, _object_program);
					float clip[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
					int row;

					for (row = 0; row < 4 && current; row++)
						clip[row] = current->vertex_constants[row][0] * xyz[0] + current->vertex_constants[row][1] * xyz[1] +
							current->vertex_constants[row][2] * xyz[2] + current->vertex_constants[row][3];
					x360_log("gl:     index %lu: position %.3f %.3f %.3f, screen %.3f %.3f w %.3f", value, xyz[0], xyz[1],
						xyz[2], clip[3] ? clip[0] / clip[3] : 0.0f, clip[3] ? clip[1] / clip[3] : 0.0f, clip[3]);
				}
			}
		}
		if (draw_logged() && gl.attributes[0].enabled && gl.attributes[0].binding < BINDINGS)
		{
			/* (every index's vertex through c0-c3: the nearest depth, and
			those behind the camera) */
			struct binding *binding = &gl.bindings[gl.attributes[0].binding];
			struct buffer *positions = object_get(binding->buffer, _object_buffer);
			struct program *current = object_get(gl.program, _object_program);
			unsigned long which, behind = 0, outside = 0, nearest_index = 0;
			float nearest = 2.0f;

			for (which = 0; which < count && positions && positions->data && current; which++)
			{
				unsigned long value = index_bytes == 4 ? ((const unsigned long *)source)[which] :
					((const unsigned short *)source)[which];
				long at = (long)binding->offset + ((long)value + base_vertex) * (long)binding->stride +
					(long)gl.attributes[0].relative_offset;
				float xyz[3], z, w;
				int axis;

				if (index_bytes == 2 && value == 0xffff)
					continue;
				if (at < 0 || (unsigned long)at + 12 > positions->size)
				{
					outside++;
					continue;
				}
				for (axis = 0; axis < 3; axis++)
				{
					unsigned long word;

					memcpy(&word, positions->data + at + axis * 4, 4);
					word = __builtin_bswap32(word);
					memcpy(&xyz[axis], &word, 4);
				}
				z = current->vertex_constants[2][0] * xyz[0] + current->vertex_constants[2][1] * xyz[1] +
					current->vertex_constants[2][2] * xyz[2] + current->vertex_constants[2][3];
				w = current->vertex_constants[3][0] * xyz[0] + current->vertex_constants[3][1] * xyz[1] +
					current->vertex_constants[3][2] * xyz[2] + current->vertex_constants[3][3];
				if (w <= 0.0f)
					behind++;
				else if (z / w < nearest)
				{
					nearest = z / w;
					nearest_index = value;
				}
			}
			x360_log("gl:     depth: nearest %.4f (index %lu), %lu behind the camera, %lu outside the buffer", nearest,
				nearest_index, behind, outside);
		}
		stats.index_ms += stats_ms_since(part);
		STATS_NOW(part);
		IDirect3DDevice9_DrawIndexedVertices(gl.device, type, 0, 0, (UINT)count);
		stats.issue_ms += stats_ms_since(part);
	}
	else
	{
		if (!setup_vertices(vertex, first, vertex_end))
			return;
		if (draw_logged())
			x360_log("gl: draw %lu: %lu from %lu, mode 0x%x, program %u, inputs 0x%lx", gl.draws, count, first, mode,
				gl.program, vertex->inputs);
		IDirect3DDevice9_DrawVertices(gl.device, type, (UINT)first, (UINT)count);
		again.valid = again.in_place && !debug.zclear_draw && !debug.dump_draw_count;
		again.program = program;
	}
	gl.draws++;
	targets_written();
	if (debug.dump_draw_count && gl.frame == debug.dump_at)
		dump_after_draw(gl.draws - 1 - frame_first_draw);
}

/* The last draw again, its vertices from `first` (d3d8_gl.c's visibility
test runs, by name through SDL_GL_GetProcAddress): the caller has changed
nothing since but the bound buffers' bytes and the queries, so the device
already has the program, state and streams; only the draw call is made. A
draw that cannot be repeated so is made in full. */
static void console_gl_draw_again(GLenum mode, GLint first, GLsizei count)
{
	struct program *program = object_get(gl.program, _object_program);
	unsigned long vertices = (unsigned long)count;
	D3DPRIMITIVETYPE type;
	LARGE_INTEGER start;
	int index;

	if (!again.valid || !program || program != again.program || first < 0)
	{
		draw(mode, (unsigned long)first, (unsigned long)count, 0, NULL, 0);
		return;
	}
	/* (a texture it samples that a draw has made newer is resolved first,
	by a draw in full) */
	for (index = 0; index < program->uniform_count; index++)
	{
		struct uniform *uniform = &program->uniforms[index];
		struct texture *texture;

		if (!uniform->sampler || uniform->sampler_register < 0)
			continue;
		texture = unit_texture(uniform->unit, uniform->slot);
		if (texture && texture->unresolved)
		{
			draw(mode, (unsigned long)first, (unsigned long)count, 0, NULL, 0);
			return;
		}
	}
	STATS_NOW(start);
	type = primitive_type(mode, &vertices);
	if (vertices)
	{
		IDirect3DDevice9_DrawVertices(gl.device, type, (UINT)first, (UINT)vertices);
		gl.draws++;
		targets_written();
	}
	stats.draw_ms += stats_ms_since(start);
}

/* ---------- blits: a textured quad */

static void blit_quad(struct texture *source, float u0, float v0, float u1, float v1, float x0, float y0, float x1,
	float y1, unsigned long width, unsigned long height, BOOL linear, BOOL to_screen)
{
	float vertices[4][6];
	int corner;
	D3DVIEWPORT9 viewport;

	again.valid = FALSE;
	if (to_screen && source->d3d)
	{
		/* the screen: the final pass, with display.gamma (x360_video.c);
		it sets the device's state without the shadow */
		float uv[4], rectangle[4];

		uv[0] = u0; uv[1] = v0; uv[2] = u1; uv[3] = v1;
		rectangle[0] = x0 * 1280.0f / (float)width;
		rectangle[1] = y0 * 720.0f / (float)height;
		rectangle[2] = x1 * 1280.0f / (float)width;
		rectangle[3] = y1 * 720.0f / (float)height;
		if (x360_video_final_pass(source->d3d, uv, rectangle, linear))
		{
			shadow_forget();
			return;
		}
	}
	if (!gl.blit_vertex || !gl.blit_pixel || !source->d3d)
		return;
	for (corner = 0; corner < 4; corner++)
	{
		float x = (corner & 1) ? x1 : x0, y = (corner & 2) ? y1 : y0;

		vertices[corner][0] = x / (float)width * 2.0f - 1.0f;
		vertices[corner][1] = 1.0f - y / (float)height * 2.0f;
		vertices[corner][2] = 0.0f;
		vertices[corner][3] = 1.0f;
		vertices[corner][4] = (corner & 1) ? u1 : u0;
		vertices[corner][5] = (corner & 2) ? v1 : v0;
	}
	viewport.X = 0;
	viewport.Y = 0;
	viewport.Width = width;
	viewport.Height = height;
	viewport.MinZ = 0.0f;
	viewport.MaxZ = 1.0f;
	shadow_viewport(gl.device, &viewport);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_HALFPIXELOFFSET, TRUE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ALPHABLENDENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ZENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ZWRITEENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_STENCILENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_CULLMODE, D3DCULL_NONE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_SCISSORTESTENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_FILLMODE, D3DFILL_SOLID);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
	IDirect3DDevice9_SetVertexDeclaration(gl.device, gl.blit_declaration);
	IDirect3DDevice9_SetVertexShader(gl.device, gl.blit_vertex);
	IDirect3DDevice9_SetPixelShader(gl.device, gl.blit_pixel);
	IDirect3DDevice9_SetTexture(gl.device, 0, source->d3d);
	IDirect3DDevice9_SetSamplerState(gl.device, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
	IDirect3DDevice9_SetSamplerState(gl.device, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	IDirect3DDevice9_SetSamplerState(gl.device, 0, D3DSAMP_MAGFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
	IDirect3DDevice9_SetSamplerState(gl.device, 0, D3DSAMP_MINFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
	IDirect3DDevice9_SetSamplerState(gl.device, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	IDirect3DDevice9_SetSamplerState(gl.device, 0, D3DSAMP_MINMIPLEVEL, 0);
	IDirect3DDevice9_DrawVerticesUP(gl.device, D3DPT_TRIANGLESTRIP, 4, vertices, sizeof(vertices[0]));
}

/* ---------- the entry points: state */

static void APIENTRY x360_glEnable(GLenum cap)
{
	switch (cap)
	{
	case GL_BLEND: gl.blend = TRUE; break;
	case GL_DEPTH_TEST: gl.depth_test = TRUE; break;
	case GL_STENCIL_TEST: gl.stencil_test = TRUE; break;
	case GL_CULL_FACE: gl.cull_face = TRUE; break;
	case GL_SCISSOR_TEST: gl.scissor_test = TRUE; break;
	case GL_POLYGON_OFFSET_FILL: gl.polygon_offset_fill = TRUE; break;
	default: break;
	}
}

static void APIENTRY x360_glDisable(GLenum cap)
{
	switch (cap)
	{
	case GL_BLEND: gl.blend = FALSE; break;
	case GL_DEPTH_TEST: gl.depth_test = FALSE; break;
	case GL_STENCIL_TEST: gl.stencil_test = FALSE; break;
	case GL_CULL_FACE: gl.cull_face = FALSE; break;
	case GL_SCISSOR_TEST: gl.scissor_test = FALSE; break;
	case GL_POLYGON_OFFSET_FILL: gl.polygon_offset_fill = FALSE; break;
	default: break;
	}
}

static GLboolean APIENTRY x360_glIsEnabled(GLenum cap)
{
	switch (cap)
	{
	case GL_BLEND: return (GLboolean)gl.blend;
	case GL_DEPTH_TEST: return (GLboolean)gl.depth_test;
	case GL_STENCIL_TEST: return (GLboolean)gl.stencil_test;
	case GL_CULL_FACE: return (GLboolean)gl.cull_face;
	case GL_SCISSOR_TEST: return (GLboolean)gl.scissor_test;
	case GL_POLYGON_OFFSET_FILL: return (GLboolean)gl.polygon_offset_fill;
	default: return GL_FALSE;
	}
}

static void APIENTRY x360_glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
	gl.blend_color[0] = r; gl.blend_color[1] = g; gl.blend_color[2] = b; gl.blend_color[3] = a;
}
static void APIENTRY x360_glBlendEquation(GLenum mode) { gl.blend_equation = mode; }
static void APIENTRY x360_glBlendFunc(GLenum source, GLenum destination)
{
	gl.blend_source = gl.blend_source_alpha = source;
	gl.blend_destination = gl.blend_destination_alpha = destination;
}
static void APIENTRY x360_glBlendFuncSeparate(GLenum source, GLenum destination, GLenum source_alpha,
	GLenum destination_alpha)
{
	gl.blend_source = source;
	gl.blend_destination = destination;
	gl.blend_source_alpha = source_alpha;
	gl.blend_destination_alpha = destination_alpha;
}
static void APIENTRY x360_glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
	gl.clear_color[0] = r; gl.clear_color[1] = g; gl.clear_color[2] = b; gl.clear_color[3] = a;
}
static void APIENTRY x360_glClearDepth(GLclampd depth) { gl.clear_depth = depth; }
static void APIENTRY x360_glClearStencil(GLint s) { gl.clear_stencil = s; }
static void APIENTRY x360_glClipControl(GLenum origin, GLenum depth) { (void)origin; (void)depth; }
static void APIENTRY x360_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
	gl.color_mask[0] = r; gl.color_mask[1] = g; gl.color_mask[2] = b; gl.color_mask[3] = a;
}
static void APIENTRY x360_glCullFace(GLenum mode) { gl.cull_mode = mode; }
static void APIENTRY x360_glFrontFace(GLenum mode) { gl.front_face = mode; }
static void APIENTRY x360_glDepthFunc(GLenum func) { gl.depth_func = func; }
static void APIENTRY x360_glDepthMask(GLboolean flag) { gl.depth_mask = flag; }
static void APIENTRY x360_glDepthRange(GLclampd near_value, GLclampd far_value)
{
	gl.depth_near = near_value;
	gl.depth_far = far_value;
}
static void APIENTRY x360_glStencilFunc(GLenum func, GLint reference, GLuint mask)
{
	gl.stencil_func = func;
	gl.stencil_reference = reference;
	gl.stencil_mask = mask;
}
static void APIENTRY x360_glStencilMask(GLuint mask) { gl.stencil_write_mask = mask; }
static void APIENTRY x360_glStencilOp(GLenum fail, GLenum zfail, GLenum zpass)
{
	gl.stencil_fail = fail;
	gl.stencil_zfail = zfail;
	gl.stencil_zpass = zpass;
}
static void APIENTRY x360_glLineWidth(GLfloat width) { (void)width; }
static void APIENTRY x360_glPolygonMode(GLenum face, GLenum mode) { (void)face; gl.polygon_mode = mode; }
static void APIENTRY x360_glPolygonOffset(GLfloat factor, GLfloat units)
{
	gl.polygon_offset_factor = factor;
	gl.polygon_offset_units = units;
}
static void APIENTRY x360_glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{
	gl.scissor[0] = x; gl.scissor[1] = y; gl.scissor[2] = width; gl.scissor[3] = height;
}
static void APIENTRY x360_glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
	gl.viewport[0] = x; gl.viewport[1] = y; gl.viewport[2] = width; gl.viewport[3] = height;
}
static void APIENTRY x360_glPixelStorei(GLenum name, GLint value) { (void)name; (void)value; }
static void APIENTRY x360_glFinish(void) { if (gl.ready) IDirect3DDevice9_BlockUntilIdle(gl.device); }
static void APIENTRY x360_glFlush(void) { }
static void APIENTRY x360_glMemoryBarrier(GLbitfield barriers) { (void)barriers; }
static void APIENTRY x360_glDebugMessageCallback(GLDEBUGPROC callback, const void *user) { (void)callback; (void)user; }
static GLenum APIENTRY x360_glGetError(void) { return GL_NO_ERROR; }

static void APIENTRY x360_glGetIntegerv(GLenum name, GLint *value)
{
	switch (name)
	{
	case GL_MAJOR_VERSION: *value = 4; break;
	case GL_MINOR_VERSION: *value = 5; break;
	case GL_MAX_SAMPLES: *value = 1; break;
	case GL_MAX_TEXTURE_SIZE: *value = 4096; break;
	case GL_MAX_RENDERBUFFER_SIZE: *value = 4096; break;
	case GL_VIEWPORT: memcpy(value, gl.viewport, sizeof(gl.viewport)); break;
	case GL_SCISSOR_BOX: memcpy(value, gl.scissor, sizeof(gl.scissor)); break;
	case GL_DRAW_FRAMEBUFFER_BINDING: *value = (GLint)gl.draw_framebuffer; break;
	case GL_READ_FRAMEBUFFER_BINDING: *value = (GLint)gl.read_framebuffer; break;
	case GL_CURRENT_PROGRAM: *value = (GLint)gl.program; break;
	case GL_ACTIVE_TEXTURE: *value = (GLint)(GL_TEXTURE0 + gl.active_unit); break;
	case GL_TEXTURE_BINDING_2D: *value = (GLint)*bound_texture_slot(GL_TEXTURE_2D); break;
	case GL_ARRAY_BUFFER_BINDING: *value = (GLint)gl.array_buffer; break;
	case GL_ELEMENT_ARRAY_BUFFER_BINDING: *value = (GLint)gl.element_buffer; break;
	default: *value = 0; break;
	}
}

static const GLubyte *APIENTRY x360_glGetString(GLenum name)
{
	switch (name)
	{
	case GL_VENDOR: return (const GLubyte *)"ChupathingyCE";
	case GL_RENDERER: return (const GLubyte *)"Xbox 360 Xenos (Direct3D 9)";
	case GL_VERSION: return (const GLubyte *)"4.5 (on Direct3D 9)";
	case GL_SHADING_LANGUAGE_VERSION: return (const GLubyte *)"4.50 (to HLSL)";
	default: return (const GLubyte *)"";
	}
}

/* ---------- the entry points: textures and samplers */

static void APIENTRY x360_glGenTextures(GLsizei n, GLuint *names)
{
	GLsizei index;

	generate(n, names, _object_texture, sizeof(struct texture));
	for (index = 0; index < n; index++)
	{
		struct texture *texture = object_get(names[index], _object_texture);

		if (texture)
			texture_defaults(texture);
	}
}

static void APIENTRY x360_glDeleteTextures(GLsizei n, const GLuint *names)
{
	GLsizei index;

	for (index = 0; index < n; index++)
	{
		struct texture *texture = object_get(names[index], _object_texture);
		int unit, slot;

		if (!texture)
			continue;
		/* (unbound wherever it was bound, as GL does) */
		for (unit = 0; unit < TEXTURE_UNITS; unit++)
		{
			for (slot = 0; slot < 3; slot++)
			{
				if (gl.textures[unit][slot] == names[index])
					gl.textures[unit][slot] = 0;
			}
		}
		/* (not while the GPU may read it: released two frames on) */
		texture_retire(texture);
		stats.textures_deleted++;
		objects[names[index]].type = _object_none;
		objects[names[index]].data = NULL;
	}
}

static void APIENTRY x360_glActiveTexture(GLenum unit) { gl.active_unit = unit - GL_TEXTURE0; }
static void APIENTRY x360_glBindTexture(GLenum target, GLuint name) { *bound_texture_slot(target) = name; }

/* (GL 4.4's multi-bind: each unit's texture bound to the target it was
made as; none unbinds all of the unit's targets) */
static void APIENTRY x360_glBindTextures(GLuint first, GLsizei count, const GLuint *names)
{
	GLsizei index;

	for (index = 0; index < count; index++)
	{
		GLuint unit = first + (GLuint)index;
		GLuint name = names ? names[index] : 0;
		struct texture *texture = object_get(name, _object_texture);

		if (unit >= TEXTURE_UNITS)
			break;
		if (!name)
		{
			gl.textures[unit][0] = gl.textures[unit][1] = gl.textures[unit][2] = 0;
			continue;
		}
		if (!texture)
			continue;
		gl.textures[unit][texture->target == GL_TEXTURE_3D ? 1 :
			texture->target == GL_TEXTURE_CUBE_MAP ? 2 : 0] = name;
	}
}

static void APIENTRY x360_glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height,
	GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
	(void)border;
	image(target, level, internal, width, height, 1, format, type, pixels, FALSE);
}

static void APIENTRY x360_glTexImage3D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height,
	GLsizei depth, GLint border, GLenum format, GLenum type, const void *pixels)
{
	(void)border;
	image(target, level, internal, width, height, depth, format, type, pixels, FALSE);
}

static void APIENTRY x360_glCompressedTexImage2D(GLenum target, GLint level, GLenum format, GLsizei width,
	GLsizei height, GLint border, GLsizei size, const void *data)
{
	(void)border;
	(void)size;
	image(target, level, (GLint)format, width, height, 1, 0, 0, data, TRUE);
}

static void APIENTRY x360_glCompressedTexImage3D(GLenum target, GLint level, GLenum format, GLsizei width,
	GLsizei height, GLsizei depth, GLint border, GLsizei size, const void *data)
{
	(void)border;
	(void)size;
	image(target, level, (GLint)format, width, height, depth, 0, 0, data, TRUE);
}

static void APIENTRY x360_glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width,
	GLsizei height, GLenum format, GLenum type, const GLvoid *pixels)
{
	struct texture *texture = bound_texture(target);

	(void)type;
	if (texture)
		texture_upload(texture, target, level, (unsigned long)x, (unsigned long)y, (unsigned long)width,
			(unsigned long)height, 1, pixels, format);
}

static void texture_parameter(struct texture *texture, struct sampler *sampler, GLenum name, const GLint *integer,
	const GLfloat *real)
{
	GLint value = integer ? *integer : (GLint)*real;
	GLfloat value_float = real ? *real : (GLfloat)*integer;

	switch (name)
	{
	case GL_TEXTURE_MIN_FILTER: if (texture) texture->min_filter = value; if (sampler) sampler->min_filter = value; break;
	case GL_TEXTURE_MAG_FILTER: if (texture) texture->mag_filter = value; if (sampler) sampler->mag_filter = value; break;
	case GL_TEXTURE_WRAP_S: if (texture) texture->wrap_s = value; if (sampler) sampler->wrap_s = value; break;
	case GL_TEXTURE_WRAP_T: if (texture) texture->wrap_t = value; if (sampler) sampler->wrap_t = value; break;
	case GL_TEXTURE_WRAP_R: if (texture) texture->wrap_r = value; if (sampler) sampler->wrap_r = value; break;
	case GL_TEXTURE_BASE_LEVEL: if (texture) texture->base_level = value; break;
	case GL_TEXTURE_MAX_LEVEL: if (texture) texture->max_level = value; break;
	case GL_TEXTURE_LOD_BIAS: if (texture) texture->lod_bias = value_float; if (sampler) sampler->lod_bias = value_float; break;
	case GL_TEXTURE_MAX_ANISOTROPY_EXT:
		if (texture) texture->anisotropy = value_float;
		if (sampler) sampler->anisotropy = value_float;
		break;
	case GL_TEXTURE_BORDER_COLOR:
		if (real)
		{
			if (texture) memcpy(texture->border, real, sizeof(texture->border));
			if (sampler) memcpy(sampler->border, real, sizeof(sampler->border));
		}
		break;
	default: break;
	}
}

static void APIENTRY x360_glTexParameteri(GLenum target, GLenum name, GLint value)
{
	texture_parameter(bound_texture(target), NULL, name, &value, NULL);
}
static void APIENTRY x360_glTexParameteriv(GLenum target, GLenum name, const GLint *value)
{
	texture_parameter(bound_texture(target), NULL, name, value, NULL);
}
static void APIENTRY x360_glTexParameterf(GLenum target, GLenum name, GLfloat value)
{
	texture_parameter(bound_texture(target), NULL, name, NULL, &value);
}
static void APIENTRY x360_glTexParameterfv(GLenum target, GLenum name, const GLfloat *value)
{
	texture_parameter(bound_texture(target), NULL, name, NULL, value);
}

static void APIENTRY x360_glGenSamplers(GLsizei n, GLuint *names)
{
	GLsizei index;

	generate(n, names, _object_sampler, sizeof(struct sampler));
	for (index = 0; index < n; index++)
	{
		struct sampler *sampler = object_get(names[index], _object_sampler);

		if (sampler)
		{
			sampler->min_filter = GL_NEAREST_MIPMAP_LINEAR;
			sampler->mag_filter = GL_LINEAR;
			sampler->wrap_s = sampler->wrap_t = sampler->wrap_r = GL_REPEAT;
			sampler->anisotropy = 1.0f;
		}
	}
}
static void APIENTRY x360_glBindSampler(GLuint unit, GLuint sampler)
{
	if (unit < TEXTURE_UNITS)
		gl.samplers[unit] = sampler;
}
static void APIENTRY x360_glDeleteSamplers(GLsizei n, const GLuint *names)
{
	GLsizei index;

	for (index = 0; index < n; index++)
	{
		struct sampler *sampler = object_get(names[index], _object_sampler);
		int unit;

		if (!sampler)
			continue;
		free(sampler);
		objects[names[index]].type = _object_none;
		for (unit = 0; unit < TEXTURE_UNITS; unit++)
		{
			if (gl.samplers[unit] == names[index])
				gl.samplers[unit] = 0;
		}
	}
}
static void APIENTRY x360_glSamplerParameteri(GLuint sampler, GLenum name, GLint value)
{
	texture_parameter(NULL, object_get(sampler, _object_sampler), name, &value, NULL);
}
static void APIENTRY x360_glSamplerParameterf(GLuint sampler, GLenum name, GLfloat value)
{
	texture_parameter(NULL, object_get(sampler, _object_sampler), name, NULL, &value);
}
static void APIENTRY x360_glSamplerParameterfv(GLuint sampler, GLenum name, const GLfloat *value)
{
	texture_parameter(NULL, object_get(sampler, _object_sampler), name, NULL, value);
}

static void APIENTRY x360_glGenerateMipmap(GLenum target)
{
	struct texture *texture = bound_texture(target);

	if (texture)
		generate_mipmaps(texture);
}

static void APIENTRY x360_glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, GLvoid *pixels)
{
	FIRST_USE();
	(void)target; (void)level; (void)format; (void)type; (void)pixels;
}

static void APIENTRY x360_glCopyImageSubData(GLuint a, GLenum b, GLint c, GLint d, GLint e, GLint f, GLuint g,
	GLenum h, GLint i, GLint j, GLint k, GLint l, GLsizei m, GLsizei n, GLsizei o)
{
	FIRST_USE();
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l;
	(void)m; (void)n; (void)o;
}

/* ---------- the entry points: framebuffers */

static void APIENTRY x360_glGenFramebuffers(GLsizei n, GLuint *names)
{
	generate(n, names, _object_framebuffer, sizeof(struct framebuffer));
}

static void APIENTRY x360_glDeleteFramebuffers(GLsizei n, const GLuint *names)
{
	GLsizei index;

	for (index = 0; index < n; index++)
	{
		void *framebuffer = object_get(names[index], _object_framebuffer);

		if (!framebuffer)
			continue;
		free(framebuffer);
		objects[names[index]].type = _object_none;
		if (gl.draw_framebuffer == names[index])
			gl.draw_framebuffer = 0;
		if (gl.read_framebuffer == names[index])
			gl.read_framebuffer = 0;
	}
}

static void APIENTRY x360_glBindFramebuffer(GLenum target, GLuint framebuffer)
{
	if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
		gl.draw_framebuffer = framebuffer;
	if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER)
		gl.read_framebuffer = framebuffer;
}

static void APIENTRY x360_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum texture_target,
	GLuint texture, GLint level)
{
	struct framebuffer *framebuffer = object_get(target == GL_READ_FRAMEBUFFER ? gl.read_framebuffer :
		gl.draw_framebuffer, _object_framebuffer);

	(void)texture_target;
	if (!framebuffer)
		return;
	if (attachment == GL_COLOR_ATTACHMENT0)
	{
		framebuffer->color = texture;
		framebuffer->color_level = level;
	}
	else if (attachment == GL_DEPTH_STENCIL_ATTACHMENT || attachment == GL_DEPTH_ATTACHMENT)
	{
		framebuffer->depth = texture;
	}
	/* (the bound surfaces are looked at again at the next draw) */
	gl.bound_color = (D3DSurface *)1;
}

static void APIENTRY x360_glDrawBuffers(GLsizei n, const GLenum *buffers) { (void)n; (void)buffers; }
/* (a framebuffer's reads are of its one color attachment, as glDrawBuffers's
writes are: the OpenSauce post-processing's choice of another is not kept) */
static void APIENTRY x360_glReadBuffer(GLenum buffer) { (void)buffer; }
static GLenum APIENTRY x360_glCheckFramebufferStatus(GLenum target) { (void)target; return GL_FRAMEBUFFER_COMPLETE; }

static void APIENTRY x360_glGenRenderbuffers(GLsizei n, GLuint *names)
{
	generate(n, names, _object_renderbuffer, sizeof(struct renderbuffer));
}
static void APIENTRY x360_glDeleteRenderbuffers(GLsizei n, const GLuint *names)
{
	GLsizei index;

	for (index = 0; index < n; index++)
	{
		void *renderbuffer = object_get(names[index], _object_renderbuffer);

		if (!renderbuffer)
			continue;
		free(renderbuffer);
		objects[names[index]].type = _object_none;
		if (gl.renderbuffer == names[index])
			gl.renderbuffer = 0;
	}
}
static void APIENTRY x360_glBindRenderbuffer(GLenum target, GLuint renderbuffer)
{
	(void)target;
	gl.renderbuffer = renderbuffer;
}
static void APIENTRY x360_glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum format,
	GLsizei width, GLsizei height)
{
	FIRST_USE();
	(void)target; (void)samples; (void)format; (void)width; (void)height;
}
static void APIENTRY x360_glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffer_target,
	GLuint renderbuffer)
{
	FIRST_USE();
	(void)target; (void)attachment; (void)renderbuffer_target; (void)renderbuffer;
}

/* The color channels the color mask lets through filled with a color: a
quad over the bound target under D3DRS_COLORWRITEENABLE, the scissor kept
(the console's clear writes every channel: the fog screen clears the 3D
view's alpha alone before it draws the fog's density into it, and a whole
clear wiped the view to black on The Library and the swamp levels). The
states it sets are forgotten by the shadow, so the next draw sends its own. */
static void fill_masked(const D3DVECTOR4 *color, unsigned long width, unsigned long height)
{
	float vertices[4][6];
	int corner;
	D3DVIEWPORT9 viewport;
	DWORD write = (gl.color_mask[0] ? D3DCOLORWRITEENABLE_RED : 0) | (gl.color_mask[1] ? D3DCOLORWRITEENABLE_GREEN : 0) |
		(gl.color_mask[2] ? D3DCOLORWRITEENABLE_BLUE : 0) | (gl.color_mask[3] ? D3DCOLORWRITEENABLE_ALPHA : 0);

	again.valid = FALSE;
	if (!gl.blit_vertex || !gl.fill_pixel || !gl.blit_declaration || !write)
		return;
	for (corner = 0; corner < 4; corner++)
	{
		vertices[corner][0] = (corner & 1) ? 1.0f : -1.0f;
		vertices[corner][1] = (corner & 2) ? -1.0f : 1.0f;
		vertices[corner][2] = 0.0f;
		vertices[corner][3] = 1.0f;
		vertices[corner][4] = 0.0f;
		vertices[corner][5] = 0.0f;
	}
	viewport.X = 0;
	viewport.Y = 0;
	viewport.Width = width;
	viewport.Height = height;
	viewport.MinZ = 0.0f;
	viewport.MaxZ = 1.0f;
	IDirect3DDevice9_SetViewport(gl.device, &viewport);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_HALFPIXELOFFSET, TRUE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ALPHABLENDENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ALPHATESTENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ZENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_ZWRITEENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_STENCILENABLE, FALSE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_CULLMODE, D3DCULL_NONE);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_FILLMODE, D3DFILL_SOLID);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_COLORWRITEENABLE, write);
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_SCISSORTESTENABLE, gl.scissor_test ? TRUE : FALSE);
	if (gl.scissor_test)
	{
		RECT scissor;

		scissor.left = gl.scissor[0];
		scissor.top = gl.scissor[1];
		scissor.right = gl.scissor[0] + gl.scissor[2];
		scissor.bottom = gl.scissor[1] + gl.scissor[3];
		IDirect3DDevice9_SetScissorRect(gl.device, &scissor);
	}
	IDirect3DDevice9_SetVertexDeclaration(gl.device, gl.blit_declaration);
	IDirect3DDevice9_SetVertexShader(gl.device, gl.blit_vertex);
	IDirect3DDevice9_SetPixelShader(gl.device, gl.fill_pixel);
	IDirect3DDevice9_SetPixelShaderConstantF(gl.device, 0, (const float *)color, 1);
	IDirect3DDevice9_DrawVerticesUP(gl.device, D3DPT_TRIANGLESTRIP, 4, vertices, sizeof(vertices[0]));
	shadow_forget();
	X360_COUNT(clears, 1);
}

static void APIENTRY x360_glClear(GLbitfield mask)
{
	DWORD flags = 0;
	BOOL fill = FALSE;
	D3DVECTOR4 color;
	D3DRECT rectangle;

	again.valid = FALSE;
	if (!gl_ready() || !bind_targets())
		return;
	/* D3D's clear has no color mask. A clear of the screen's alpha alone is
	none: d3d8_gl.c's frame end makes the window opaque that way after the
	picture is drawn there, and cleared as a whole color it wiped the
	picture to black. (The screen's alpha is never shown.) */
	if ((mask & GL_COLOR_BUFFER_BIT) && (gl.bound_color || gl.bound_screen) &&
		(gl.color_mask[0] || gl.color_mask[1] || gl.color_mask[2] || (gl.color_mask[3] && gl.draw_framebuffer)))
	{
		if (gl.draw_framebuffer && !(gl.color_mask[0] && gl.color_mask[1] && gl.color_mask[2] && gl.color_mask[3]))
			fill = TRUE;
		else
			flags |= D3DCLEAR_TARGET;
	}
	if ((mask & GL_DEPTH_BUFFER_BIT) && gl.bound_depth)
		flags |= D3DCLEAR_ZBUFFER;
	if ((mask & GL_STENCIL_BUFFER_BIT) && gl.bound_depth)
		flags |= D3DCLEAR_STENCIL;
	if (!flags && !fill)
		return;
	if (draw_logged())
	{
		x360_log("gl: clear 0x%lx (color %.2f %.2f %.2f %.2f, depth %.2f), scissor %d (%d %d %d %d), framebuffer %u",
			(unsigned long)flags, gl.clear_color[0], gl.clear_color[1], gl.clear_color[2], gl.clear_color[3],
			gl.clear_depth, gl.scissor_test, gl.scissor[0], gl.scissor[1], gl.scissor[2], gl.scissor[3],
			gl.draw_framebuffer);
	}
	color.x = gl.clear_color[0];
	color.y = gl.clear_color[1];
	color.z = gl.clear_color[2];
	color.w = gl.clear_color[3];
	debug_load();
	if (debug.clear_red && gl.draw_framebuffer)
	{
		color.x = 1.0f;
		color.y = 0.0f;
		color.z = 0.0f;
		color.w = 1.0f;
	}
	if (gl.scissor_test)
	{
		rectangle.x1 = gl.scissor[0];
		rectangle.y1 = gl.scissor[1];
		rectangle.x2 = gl.scissor[0] + gl.scissor[2];
		rectangle.y2 = gl.scissor[1] + gl.scissor[3];
	}
	if (fill)
	{
		struct framebuffer *draw = object_get(gl.draw_framebuffer, _object_framebuffer);
		struct texture *target = draw ? object_get(draw->color, _object_texture) : NULL;

		if (target)
			fill_masked(&color, target->width, target->height);
		if (!flags)
		{
			targets_written();
			return;
		}
	}
	IDirect3DDevice9_SetRenderState(gl.device, D3DRS_SCISSORTESTENABLE, FALSE);
	IDirect3DDevice9_ClearF(gl.device, flags, gl.scissor_test ? &rectangle : NULL, &color,
		(float)gl.clear_depth,
		(DWORD)gl.clear_stencil);
	if ((flags & D3DCLEAR_TARGET) || fill)
		targets_written();
}

/* the read framebuffer's color, or the screen's for 0 (presenting) */
static void APIENTRY x360_glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0,
	GLint dx1, GLint dy1, GLbitfield mask, GLenum filter)
{
	struct framebuffer *read = object_get(gl.read_framebuffer, _object_framebuffer);
	struct texture *source = read ? object_get(read->color, _object_texture) : NULL;
	unsigned long width, height;
	float u0, v0, u1, v1;

	if (!(mask & GL_COLOR_BUFFER_BIT) || !source || !gl_ready())
	{
		FIRST_USE();
		return;
	}
	texture_resolve(source);
	bind_targets();
	if (!gl.draw_framebuffer)
	{
		/* the screen: GL counts its rows from the bottom */
		D3DSurface *back_buffer = NULL;
		D3DSURFACE_DESC description;

		IDirect3DDevice9_GetBackBuffer(gl.device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buffer);
		D3DSurface_GetDesc(back_buffer, &description);
		width = description.Width;
		height = description.Height;
		if (back_buffer)
			IDirect3DResource9_Release((D3DResource *)back_buffer);
		dy0 = (GLint)height - dy0;
		dy1 = (GLint)height - dy1;
	}
	else
	{
		struct framebuffer *draw = object_get(gl.draw_framebuffer, _object_framebuffer);
		struct texture *destination = draw ? object_get(draw->color, _object_texture) : NULL;

		if (!destination)
			return;
		width = destination->width;
		height = destination->height;
	}
	u0 = (float)sx0 / (float)source->width;
	u1 = (float)sx1 / (float)source->width;
	v0 = (float)sy0 / (float)source->height;
	v1 = (float)sy1 / (float)source->height;
	blit_quad(source, u0, v0, u1, v1, (float)dx0, (float)dy0, (float)dx1, (float)dy1, width, height,
		filter == GL_LINEAR, !gl.draw_framebuffer);
	if (!gl.draw_framebuffer)
		gl.presented = source;
	targets_written();
}

static void APIENTRY x360_glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type,
	GLvoid *pixels)
{
	FIRST_USE();
	(void)x; (void)y; (void)width; (void)height; (void)format; (void)type;
	if (pixels && width > 0 && height > 0)
		memset(pixels, 0, (size_t)width * (size_t)height * 4);
}

/* ---------- the entry points: buffers */

static struct buffer *bound_buffer(GLenum target)
{
	GLuint name = target == GL_ELEMENT_ARRAY_BUFFER ? gl.element_buffer : target == GL_ARRAY_BUFFER ?
		gl.array_buffer : target == GL_COPY_WRITE_BUFFER ? gl.copy_write_buffer : 0;

	return object_get(name, _object_buffer);
}

static void APIENTRY x360_glGenBuffers(GLsizei n, GLuint *names)
{
	generate(n, names, _object_buffer, sizeof(struct buffer));
}

static void APIENTRY x360_glDeleteBuffers(GLsizei n, const GLuint *names)
{
	GLsizei index;

	for (index = 0; index < n; index++)
	{
		struct buffer *buffer = object_get(names[index], _object_buffer);

		if (!buffer)
			continue;
		if (!buffer->alias)
			storage_retire(buffer->data, buffer->size);
		free(buffer);
		objects[names[index]].type = _object_none;
	}
}

static void APIENTRY x360_glBindBuffer(GLenum target, GLuint buffer)
{
	if (target == GL_ARRAY_BUFFER)
		gl.array_buffer = buffer;
	else if (target == GL_ELEMENT_ARRAY_BUFFER)
		gl.element_buffer = buffer;
	else if (target == GL_COPY_WRITE_BUFFER)
		gl.copy_write_buffer = buffer;
}

static void APIENTRY x360_glBindBufferBase(GLenum target, GLuint index, GLuint buffer)
{
	FIRST_USE();
	(void)target; (void)index; (void)buffer;
}

/* new storage each time (what the GPU may still read of the old is kept
until it is done: a stream buffer orphaned when full) */
static void APIENTRY x360_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
	struct buffer *buffer = bound_buffer(target);
	unsigned char *storage;

	(void)usage;
	if (!buffer)
		return;
	storage = storage_allocate((unsigned long)size);
	if (!storage)
	{
		x360_log("gl: out of memory for a %lu byte buffer", (unsigned long)size);
		return;
	}
	if (!buffer->alias)
		storage_retire(buffer->data, buffer->size);
	buffer->data = storage;
	buffer->size = (unsigned long)size;
	buffer->alias = FALSE;
	buffer->generation++;
	if (data)
	{
		memcpy(buffer->data, data, (size_t)size);
		storage_flush(buffer->data, (unsigned long)size);
	}
}

static void APIENTRY x360_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
	struct buffer *buffer = bound_buffer(target);
	LARGE_INTEGER start;

	STATS_NOW(start);

	if (!buffer || !buffer->data || (unsigned long)offset + (unsigned long)size > buffer->size)
		return;
	buffer->generation++;
	/* (an alias given its own bytes: they are there already) */
	if (data != buffer->data + offset)
		memcpy(buffer->data + offset, data, (size_t)size);
	storage_flush(buffer->data + offset, (unsigned long)size);
	stats.buffer_ms += stats_ms_since(start);
}

static struct
{
	struct buffer *buffer;
	unsigned long offset, length;
} mapped;

static void *APIENTRY x360_glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
	struct buffer *buffer = bound_buffer(target);

	(void)access;
	if (!buffer || !buffer->data)
		return NULL;
	buffer->generation++;
	mapped.buffer = buffer;
	mapped.offset = (unsigned long)offset;
	mapped.length = (unsigned long)length;
	return buffer->data + offset;
}

static GLboolean APIENTRY x360_glUnmapBuffer(GLenum target)
{
	(void)target;
	if (mapped.buffer && mapped.buffer->data)
	{
		mapped.buffer->generation++;
		storage_flush(mapped.buffer->data + mapped.offset, mapped.length);
	}
	mapped.buffer = NULL;
	return GL_TRUE;
}

/* the buffer bound to target made an alias of memory the GPU can read in
place (the Xbox window's: d3d8_gl.c's mirror) */
void console_gl_buffer_alias(GLenum target, void *memory, unsigned long size)
{
	struct buffer *buffer = bound_buffer(target);

	if (!buffer)
		return;
	if (!buffer->alias)
		storage_retire(buffer->data, buffer->size);
	buffer->data = memory;
	buffer->size = size;
	buffer->alias = TRUE;
	buffer->generation++;
}

/* ---------- the entry points: vertex attributes */

/* a vertex array object keeps the attribute formats, their bindings and the
index buffer; binding one swaps them in for the current ones (the generic
attribute values are not part of it) */
struct vertex_array
{
	BOOL made;
	BOOL enabled[ATTRIBUTES];
	GLint size[ATTRIBUTES];
	GLenum type[ATTRIBUTES];
	BOOL normalized[ATTRIBUTES], integer[ATTRIBUTES];
	GLuint relative_offset[ATTRIBUTES], binding[ATTRIBUTES];
	struct binding bindings[BINDINGS];
	GLuint element_buffer;
};

static struct vertex_array default_vertex_array;
static GLuint current_vertex_array_name;

static void vertex_array_save(struct vertex_array *array)
{
	int index;

	for (index = 0; index < ATTRIBUTES; index++)
	{
		const struct attribute *attribute = &gl.attributes[index];

		array->enabled[index] = attribute->enabled;
		array->size[index] = attribute->size;
		array->type[index] = attribute->type;
		array->normalized[index] = attribute->normalized;
		array->integer[index] = attribute->integer;
		array->relative_offset[index] = attribute->relative_offset;
		array->binding[index] = attribute->binding;
	}
	memcpy(array->bindings, gl.bindings, sizeof(array->bindings));
	array->element_buffer = gl.element_buffer;
	array->made = TRUE;
}

static void vertex_array_load(const struct vertex_array *array)
{
	int index;

	for (index = 0; index < ATTRIBUTES; index++)
	{
		struct attribute *attribute = &gl.attributes[index];

		attribute->enabled = array->enabled[index];
		attribute->size = array->size[index];
		attribute->type = array->type[index];
		attribute->normalized = array->normalized[index];
		attribute->integer = array->integer[index];
		attribute->relative_offset = array->relative_offset[index];
		attribute->binding = array->binding[index];
	}
	memcpy(gl.bindings, array->bindings, sizeof(array->bindings));
	gl.element_buffer = array->element_buffer;
}

static void APIENTRY x360_glGenVertexArrays(GLsizei n, GLuint *names)
{
	generate(n, names, _object_vertex_array, sizeof(struct vertex_array));
}
static void APIENTRY x360_glBindVertexArray(GLuint name)
{
	struct vertex_array *current, *next;
	int index;

	if (name == current_vertex_array_name)
		return;
	current = current_vertex_array_name ? object_get(current_vertex_array_name, _object_vertex_array) :
		&default_vertex_array;
	next = name ? object_get(name, _object_vertex_array) : &default_vertex_array;
	if (!next)
		return;
	if (current)
		vertex_array_save(current);
	if (!next->made)
	{
		/* (a new one: nothing enabled, each attribute on its own binding) */
		for (index = 0; index < ATTRIBUTES; index++)
		{
			next->size[index] = 4;
			next->type[index] = GL_FLOAT;
			next->binding[index] = (GLuint)index;
		}
		next->made = TRUE;
	}
	vertex_array_load(next);
	current_vertex_array_name = name;
}
static void APIENTRY x360_glEnableVertexAttribArray(GLuint index)
{
	if (index < ATTRIBUTES)
		gl.attributes[index].enabled = TRUE;
}
static void APIENTRY x360_glDisableVertexAttribArray(GLuint index)
{
	if (index < ATTRIBUTES)
		gl.attributes[index].enabled = FALSE;
}

static void attribute_format(GLuint index, GLint size, GLenum type, GLboolean normalized, BOOL integer,
	GLuint offset)
{
	struct attribute *attribute;

	if (index >= ATTRIBUTES)
		return;
	attribute = &gl.attributes[index];
	attribute->size = size;
	attribute->type = type;
	attribute->normalized = normalized;
	attribute->integer = integer;
	attribute->relative_offset = offset;
}

static void APIENTRY x360_glVertexAttribFormat(GLuint index, GLint size, GLenum type, GLboolean normalized,
	GLuint offset)
{
	attribute_format(index, size, type, normalized, FALSE, offset);
}
static void APIENTRY x360_glVertexAttribIFormat(GLuint index, GLint size, GLenum type, GLuint offset)
{
	attribute_format(index, size, type, GL_FALSE, TRUE, offset);
}
static void APIENTRY x360_glVertexAttribBinding(GLuint index, GLuint binding)
{
	if (index < ATTRIBUTES)
		gl.attributes[index].binding = binding;
}
static void APIENTRY x360_glBindVertexBuffer(GLuint binding, GLuint buffer, GLintptr offset, GLsizei stride)
{
	if (binding >= BINDINGS)
		return;
	gl.bindings[binding].buffer = buffer;
	gl.bindings[binding].offset = offset;
	gl.bindings[binding].stride = stride;
}

/* (the older form: a binding of the attribute's own) */
static void attribute_pointer(GLuint index, GLint size, GLenum type, GLboolean normalized, BOOL integer,
	GLsizei stride, const void *pointer)
{
	unsigned long bytes;

	if (index >= ATTRIBUTES)
		return;
	attribute_format(index, size, type, normalized, integer, 0);
	gl.attributes[index].binding = index;
	bytes = attribute_bytes(&gl.attributes[index], FALSE);
	x360_glBindVertexBuffer(index, gl.array_buffer, (GLintptr)pointer, stride ? stride : (GLsizei)bytes);
}

static void APIENTRY x360_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
	GLsizei stride, const void *pointer)
{
	attribute_pointer(index, size, type, normalized, FALSE, stride, pointer);
}
static void APIENTRY x360_glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride,
	const void *pointer)
{
	attribute_pointer(index, size, type, GL_FALSE, TRUE, stride, pointer);
}
static void APIENTRY x360_glVertexAttrib4fv(GLuint index, const GLfloat *v)
{
	if (index < ATTRIBUTES)
		memcpy(gl.attributes[index].value, v, sizeof(gl.attributes[index].value));
}
static void APIENTRY x360_glVertexAttribI4ui(GLuint index, GLuint x, GLuint y, GLuint z, GLuint w)
{
	if (index >= ATTRIBUTES)
		return;
	gl.attributes[index].value[0] = (float)x;
	gl.attributes[index].value[1] = (float)y;
	gl.attributes[index].value[2] = (float)z;
	gl.attributes[index].value[3] = (float)w;
}

/* ---------- the entry points: draws */

static void APIENTRY x360_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
	draw(mode, (unsigned long)first, (unsigned long)count, 0, NULL, 0);
}
static void APIENTRY x360_glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices)
{
	draw(mode, 0, (unsigned long)count, type, indices, 0);
}
static void APIENTRY x360_glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices,
	GLint base)
{
	draw(mode, 0, (unsigned long)count, type, indices, base);
}

/* ---------- the entry points: shaders and programs */

static GLuint APIENTRY x360_glCreateShader(GLenum type)
{
	struct shader *shader = calloc(1, sizeof(*shader));
	GLuint name;

	if (!shader)
		return 0;
	shader->type = type;
	name = object_new(_object_shader, shader);
	if (!name)
		free(shader);
	return name;
}

static void APIENTRY x360_glShaderSource(GLuint name, GLsizei count, const GLchar *const *strings,
	const GLint *lengths)
{
	struct shader *shader = object_get(name, _object_shader);
	size_t total = 0;
	GLsizei index;

	if (!shader)
		return;
	for (index = 0; index < count; index++)
		total += lengths && lengths[index] >= 0 ? (size_t)lengths[index] : strlen(strings[index]);
	free(shader->source);
	shader->source = malloc(total + 1);
	if (!shader->source)
		return;
	total = 0;
	for (index = 0; index < count; index++)
	{
		size_t length = lengths && lengths[index] >= 0 ? (size_t)lengths[index] : strlen(strings[index]);

		memcpy(shader->source + total, strings[index], length);
		total += length;
	}
	shader->source[total] = '\0';
	shader->compiled = FALSE;
}

static void APIENTRY x360_glCompileShader(GLuint name)
{
	struct shader *shader = object_get(name, _object_shader);

	if (shader && gl_ready())
		shader_compile(shader);
}

static void APIENTRY x360_glGetShaderiv(GLuint name, GLenum parameter, GLint *value)
{
	struct shader *shader = object_get(name, _object_shader);

	switch (parameter)
	{
	case GL_COMPILE_STATUS: *value = shader && (shader->vertex || shader->pixel) ? GL_TRUE : GL_FALSE; break;
	case GL_INFO_LOG_LENGTH: *value = 1; break;
	default: *value = 0; break;
	}
}

static void APIENTRY x360_glGetShaderInfoLog(GLuint shader, GLsizei size, GLsizei *length, GLchar *log)
{
	(void)shader;
	if (size > 0)
		log[0] = '\0';
	if (length)
		*length = 0;
}

/* a deleted shader goes when no program has it (a program made from it
uses its compiled code) */
static void shader_free_if_unused(GLuint name)
{
	struct shader *shader = object_get(name, _object_shader);

	if (!shader || !shader->deleted || shader->attachments > 0)
		return;
	objects[name].type = _object_none;
	objects[name].data = NULL;
	shader_retire(shader);
}

static void shader_detach(GLuint name)
{
	struct shader *shader = object_get(name, _object_shader);

	if (!shader)
		return;
	shader->attachments--;
	shader_free_if_unused(name);
}

static void APIENTRY x360_glDeleteShader(GLuint name)
{
	struct shader *shader = object_get(name, _object_shader);

	if (!shader)
		return;
	shader->deleted = TRUE;
	shader_free_if_unused(name);
}

static GLuint APIENTRY x360_glCreateProgram(void)
{
	struct program *program = calloc(1, sizeof(*program));
	GLuint name;

	if (!program)
		return 0;
	name = object_new(_object_program, program);
	if (!name)
		free(program);
	return name;
}

static void APIENTRY x360_glAttachShader(GLuint program_name, GLuint shader_name)
{
	struct program *program = object_get(program_name, _object_program);
	struct shader *shader = object_get(shader_name, _object_shader);

	if (!program || !shader)
		return;
	if (shader->type == GL_VERTEX_SHADER)
	{
		if (program->vertex == shader_name)
			return;
		shader->attachments++;
		shader_detach(program->vertex);
		program->vertex = shader_name;
	}
	else
	{
		if (program->fragment == shader_name)
			return;
		shader->attachments++;
		shader_detach(program->fragment);
		program->fragment = shader_name;
	}
}

/* (its shaders detached: those deleted go with it) */
static void program_free(GLuint name)
{
	struct program *program = object_get(name, _object_program);

	if (!program)
		return;
	objects[name].type = _object_none;
	objects[name].data = NULL;
	shader_detach(program->vertex);
	shader_detach(program->fragment);
	if (constants_program == program)
		constants_program = NULL;
	free(program);
}

static void APIENTRY x360_glDeleteProgram(GLuint name)
{
	struct program *program = object_get(name, _object_program);

	if (!program)
		return;
	/* (the one in use stays until another is: GL's rule) */
	if (name == gl.program)
		program->deleted = TRUE;
	else
		program_free(name);
}

static void APIENTRY x360_glBindAttribLocation(GLuint program, GLuint index, const GLchar *name)
{
	(void)program; (void)index; (void)name;
}
static void APIENTRY x360_glBindFragDataLocation(GLuint program, GLuint color, const GLchar *name)
{
	(void)program; (void)color; (void)name;
}

static void APIENTRY x360_glLinkProgram(GLuint name)
{
	struct program *program = object_get(name, _object_program);
	struct shader *vertex, *fragment;

	if (!program || !gl_ready())
		return;
	vertex = object_get(program->vertex, _object_shader);
	fragment = object_get(program->fragment, _object_shader);
	program->linked = vertex && fragment && shader_compile(vertex) && shader_compile(fragment);
	if (program->linked)
		program_uniforms(program, vertex, fragment);
	if (constants_program == program)
		constants_program = NULL;
	program->vertex_dirty_low = program->pixel_dirty_low = 256;
	program->vertex_dirty_high = program->pixel_dirty_high = -1;
}

static void APIENTRY x360_glGetProgramiv(GLuint name, GLenum parameter, GLint *value)
{
	struct program *program = object_get(name, _object_program);

	switch (parameter)
	{
	case GL_LINK_STATUS: *value = program && program->linked ? GL_TRUE : GL_FALSE; break;
	case GL_INFO_LOG_LENGTH: *value = 1; break;
	default: *value = 0; break;
	}
}

static void APIENTRY x360_glGetProgramInfoLog(GLuint program, GLsizei size, GLsizei *length, GLchar *log)
{
	(void)program;
	if (size > 0)
		log[0] = '\0';
	if (length)
		*length = 0;
}

static void APIENTRY x360_glUseProgram(GLuint name)
{
	struct program *previous = object_get(gl.program, _object_program);

	if (previous && previous->deleted && gl.program != name)
		program_free(gl.program);
	gl.program = name;
}

static GLint APIENTRY x360_glGetUniformLocation(GLuint name, const GLchar *uniform_name)
{
	struct program *program = object_get(name, _object_program);
	char base[32];
	const char *bracket = strchr(uniform_name, '[');
	size_t length = bracket ? (size_t)(bracket - uniform_name) : strlen(uniform_name);
	int element = bracket ? atoi(bracket + 1) : 0;
	int index;

	if (!program || length >= sizeof(base))
		return -1;
	memcpy(base, uniform_name, length);
	base[length] = '\0';
	for (index = 0; index < program->uniform_count; index++)
	{
		struct uniform *uniform = &program->uniforms[index];

		if (strcmp(uniform->name, base))
			continue;
		if (!uniform->sampler && element >= uniform->count)
			return -1;
		return LOCATION(index, element);
	}
	return -1;
}

static void APIENTRY x360_glUniform1i(GLint location, GLint v0)
{
	struct program *program = object_get(gl.program, _object_program);
	int index = location >= 0 ? LOCATION_UNIFORM(location) : -1;

	if (!program || index < 0 || index >= program->uniform_count)
		return;
	if (program->uniforms[index].sampler)
		program->uniforms[index].unit = v0;
	else
	{
		float value = (float)v0;

		uniform_set(location, &value, 1, 1);
	}
}
static void APIENTRY x360_glUniform1iv(GLint location, GLsizei count, const GLint *values)
{
	GLsizei index;

	for (index = 0; index < count; index++)
		x360_glUniform1i(location + index, values[index]);
}
static void APIENTRY x360_glUniform1f(GLint location, GLfloat v0) { uniform_set(location, &v0, 1, 1); }
static void APIENTRY x360_glUniform2f(GLint location, GLfloat v0, GLfloat v1)
{
	float values[2] = { v0, v1 };

	uniform_set(location, values, 1, 2);
}
static void APIENTRY x360_glUniform4fv(GLint location, GLsizei count, const GLfloat *values)
{
	uniform_set(location, values, (int)count, 4);
}

/* ---------- the entry points: queries (occlusion) */

static void APIENTRY x360_glGenQueries(GLsizei n, GLuint *names)
{
	generate(n, names, _object_query, sizeof(struct query));
}

static GLuint active_query;

static void APIENTRY x360_glBeginQuery(GLenum target, GLuint name)
{
	struct query *query = object_get(name, _object_query);

	(void)target;
	LARGE_INTEGER start;

	STATS_NOW(start);
	if (!query || !gl_ready())
		return;
	if (!query->d3d)
		IDirect3DDevice9_CreateQuery(gl.device, D3DQUERYTYPE_OCCLUSION, &query->d3d);
	if (!query->d3d)
		return;
	bind_targets();
	D3DQuery_Issue(query->d3d, D3DISSUE_BEGIN);
	X360_COUNT(queries, 1);
	STATS_COUNT(stats.queries);
	stats.query_ms += stats_ms_since(start);
	query->issued = TRUE;
	query->available = FALSE;
	active_query = name;
}

static void APIENTRY x360_glEndQuery(GLenum target)
{
	struct query *query = object_get(active_query, _object_query);

	LARGE_INTEGER start;

	STATS_NOW(start);
	(void)target;
	if (query && query->d3d && query->issued)
		D3DQuery_Issue(query->d3d, D3DISSUE_END);
	stats.query_ms += stats_ms_since(start);
	active_query = 0;
}

static void APIENTRY x360_glGetQueryObjectuiv(GLuint name, GLenum parameter, GLuint *value)
{
	struct query *query = object_get(name, _object_query);
	LARGE_INTEGER start;

	STATS_NOW(start);
	*value = 0;
	if (!query || !query->d3d || !query->issued)
	{
		if (parameter == GL_QUERY_RESULT_AVAILABLE)
			*value = GL_TRUE;
		return;
	}
	if (!query->available)
	{
		DWORD result = 0;

		if (D3DQuery_GetData(query->d3d, &result, sizeof(result),
			parameter == GL_QUERY_RESULT ? D3DGETDATA_FLUSH : 0) == S_OK)
		{
			query->available = TRUE;
			query->result = result;
		}
		else if (parameter == GL_QUERY_RESULT)
		{
			STATS_COUNT(stats.query_spins);
			X360_COUNT(query_waits, 1);
			while (D3DQuery_GetData(query->d3d, &result, sizeof(result), D3DGETDATA_FLUSH) != S_OK)
				;
			query->available = TRUE;
			query->result = result;
		}
	}
	if (parameter == GL_QUERY_RESULT_AVAILABLE)
		*value = query->available ? GL_TRUE : GL_FALSE;
	else
		*value = (GLuint)query->result;
	stats.query_ms += stats_ms_since(start);
}

static void APIENTRY x360_glGetQueryBufferObjectuiv(GLuint id, GLuint buffer, GLenum name, GLintptr offset)
{
	FIRST_USE();
	(void)id; (void)buffer; (void)name; (void)offset;
}

/* ---------- presenting */

/* the frame (sdl_platform.c's platform_video_swap): the screen presented */
static void x360_gl_swap_timed(void);

void x360_gl_swap(void)
{
	LARGE_INTEGER start;

	unsigned long long ticks = x360_ticks();

	STATS_NOW(start);
	x360_gl_swap_timed();
	stats.present_ms += stats_ms_since(start);
	x360_frame_counters.present_ticks += x360_ticks() - ticks;
	x360_frame_counters_present("GL layer");
}

/* (the game's settings: port_config.c) */
long config_integer(const char *name);

static void x360_gl_swap_timed(void)
{
	/* console.picture_frame: the pictures for comparing the renderers
	(d3d8_x360.c writes the same) */
	static long picture_frame = -1;

	again.valid = FALSE;
	if (!gl_ready())
		return;
	debug_load();
	if (debug.probe && gl.presented && gl.presented->d3d && gl.frame % 150 == 149)
	{
		/* what the game's picture holds: its texels' colors, counted */
		D3DLOCKED_RECT locked;
		unsigned long colors[6] = { 0 }, counts[6] = { 0 }, others = 0, y, x;
		int distinct = 0, index;

		IDirect3DDevice9_BlockUntilIdle(gl.device);
		IDirect3DTexture9_LockRect((D3DTexture *)gl.presented->d3d, 0, &locked, NULL, D3DLOCK_READONLY);
		for (y = 0; y < gl.presented->height; y++)
		{
			const unsigned long *row = (const unsigned long *)((const unsigned char *)locked.pBits + y * locked.Pitch);

			for (x = 0; x < gl.presented->width; x++)
			{
				for (index = 0; index < distinct && colors[index] != row[x]; index++)
					;
				if (index < distinct)
					counts[index]++;
				else if (distinct < 6)
				{
					colors[distinct] = row[x];
					counts[distinct++] = 1;
				}
				else
					others++;
			}
		}
		IDirect3DTexture9_UnlockRect((D3DTexture *)gl.presented->d3d, 0);
		x360_log("gl: picture %lux%lu: %08lx x%lu, %08lx x%lu, %08lx x%lu, %08lx x%lu, %08lx x%lu, %08lx x%lu, "
			"others %lu", gl.presented->width, gl.presented->height, colors[0], counts[0], colors[1], counts[1],
			colors[2], counts[2], colors[3], counts[3], colors[4], counts[4], colors[5], counts[5], others);
	}
	if (picture_frame < 0)
		picture_frame = config_integer("console.picture_frame");
	if (gl.presented && gl.presented->d3d && ((debug.dump && (gl.frame == 300 || gl.frame == 900 ||
		gl.frame == debug.dump_at)) || (picture_frame > 0 && (gl.frame == (unsigned long)picture_frame ||
		gl.frame == (unsigned long)picture_frame * 3))))
	{
		/* the game's picture, untiled, to game:\picture<n>.raw (BGRA rows) */
		D3DLOCKED_RECT locked;
		unsigned long size = gl.presented->width * gl.presented->height * 4;
		unsigned char *linear = malloc(size);
		char path[64];
		FILE *file;

		IDirect3DDevice9_BlockUntilIdle(gl.device);
		if (linear)
		{
			IDirect3DTexture9_LockRect((D3DTexture *)gl.presented->d3d, 0, &locked, NULL, D3DLOCK_READONLY);
			XGUntileSurface(linear, gl.presented->width * 4, NULL, locked.pBits, gl.presented->width,
				gl.presented->height, NULL, 4);
			IDirect3DTexture9_UnlockRect((D3DTexture *)gl.presented->d3d, 0);
			_snprintf(path, sizeof(path) - 1, "game:\\picture%lu.raw", gl.frame);
			path[sizeof(path) - 1] = '\0';
			file = fopen(path, "wb");
			if (file)
			{
				fwrite(linear, 1, size, file);
				fclose(file);
				x360_log("gl: the picture (%lux%lu) written to %s", gl.presented->width, gl.presented->height, path);
			}
			free(linear);
		}
	}
	D3DDevice_Present(gl.device);
	shadow_forget();
	index_reuse_epoch++;
	gl.bound_screen = FALSE;
	gl.bound_color = (D3DSurface *)1;
	rings_next_frame();
	texture_memory_check();
	stats.frames++;
	stats.frame_ms += stats_ms_since(stats.frame_start);
	STATS_NOW(stats.frame_start);
#ifdef HALO_CONSOLE_DEBUG_TOOLS
	if (GetTickCount() - stats.last_report >= 5000)
	{
		if (stats.frames)
		{
			x360_log("gl: %lu frames, %.1f ms a frame; a frame: %lu draws, %lu KB of draw data; waits: %lu idle "
				"(%.1f ms), %lu fence (%.1f ms); %lu textures deleted, %lu dropped for memory, %lu made again",
				stats.frames, stats.frame_ms / stats.frames, (gl.draws - stats.draws) / stats.frames,
				stats.ring_bytes / stats.frames / 1024, stats.idle_waits, stats.idle_wait_ms, stats.fence_waits,
				stats.fence_wait_ms, stats.textures_deleted, stats.textures_dropped, stats.textures_reloaded);
			x360_log("gl: a frame's time in the GL layer: draws %.1f ms, textures %.1f ms, buffers %.1f ms, "
				"present %.1f ms; the rest (the game) %.1f ms; a draw's parts: program and state %.1f ms, indices %.1f ms, "
				"vertices %.1f ms, draw calls %.1f ms", stats.draw_ms / stats.frames,
				stats.texture_ms / stats.frames, stats.buffer_ms / stats.frames, stats.present_ms / stats.frames,
				(stats.frame_ms - stats.draw_ms - stats.texture_ms - stats.buffer_ms - stats.present_ms) / stats.frames,
				stats.prepare_ms / stats.frames, stats.index_ms / stats.frames, stats.vertices_ms / stats.frames,
				stats.issue_ms / stats.frames);
			x360_log("gl: a frame's occlusion queries: %lu, %.1f ms; %lu waited for", stats.queries / stats.frames,
				stats.query_ms / stats.frames, stats.query_spins);
		}
		stats.last_report = GetTickCount();
		stats.frames = stats.idle_waits = stats.fence_waits = stats.ring_bytes = stats.textures_deleted = 0;
		stats.textures_dropped = stats.textures_reloaded = 0;
		stats.idle_wait_ms = stats.fence_wait_ms = stats.frame_ms = 0.0;
		stats.draw_ms = stats.texture_ms = stats.buffer_ms = stats.present_ms = 0.0;
		stats.prepare_ms = stats.index_ms = stats.vertices_ms = stats.issue_ms = stats.query_ms = 0.0;
		stats.queries = stats.query_spins = 0;
		stats.draws = gl.draws;
	}
#endif
	gl.frame++;
	if (gl.frame == 1 || gl.frame == 120 || gl.frame % 1800 == 0)
		x360_memory_report("frame");
	if ((gl.frame == 1 || gl.frame % 300 == 0) &&
		shader_stats.logged != shader_stats.compiled + shader_stats.read)
	{
		shader_stats.logged = shader_stats.compiled + shader_stats.read;
		x360_log("gl: shaders so far: %lu compiled (%lu ms), %lu read (%lu ms; %lu from the shader pack, %lu of "
			"them by their GLSL, %lu from game:\\shaders), %lu written there; %lu ms translating",
			shader_stats.compiled, shader_stats.compile_ms, shader_stats.read, shader_stats.read_ms,
			shader_stats.read_from_pack, shader_stats.read_by_glsl, shader_stats.read - shader_stats.read_from_pack,
			shader_stats.written, shader_stats.translate_ms);
	}
	frame_first_draw = gl.draws;
	if (debug.flush_window_every && gl.frame % debug.flush_window_every == 0)
		x360_window_flush();
#ifdef HALO_CONSOLE_DEBUG_TOOLS
	if (gl.frame == 1 || gl.frame % 600 == 0)
		x360_log("gl: frame %lu, %lu draws so far", gl.frame, gl.draws);
#endif
}

/* ---------- the entry points by name (SDL_GL_GetProcAddress) */

#define ENTRY(name) { #name, (void *)x360_##name },

static const struct
{
	const char *name;
	void *function;
} entries[] =
{
	ENTRY(glActiveTexture) ENTRY(glAttachShader) ENTRY(glBeginQuery) ENTRY(glBindAttribLocation) ENTRY(glBindBuffer)
	ENTRY(glBindBufferBase) ENTRY(glBindFragDataLocation) ENTRY(glBindFramebuffer) ENTRY(glBindRenderbuffer)
	ENTRY(glBindSampler) ENTRY(glBindTexture) ENTRY(glBindTextures) ENTRY(glBindVertexArray) ENTRY(glBindVertexBuffer) ENTRY(glBlendColor)
	ENTRY(glBlendEquation) ENTRY(glBlendFunc) ENTRY(glBlendFuncSeparate) ENTRY(glBlitFramebuffer) ENTRY(glBufferData)
	ENTRY(glBufferSubData) ENTRY(glCheckFramebufferStatus) ENTRY(glClear) ENTRY(glClearColor)
	ENTRY(glClearDepth) ENTRY(glClearStencil) ENTRY(glClipControl) ENTRY(glColorMask) ENTRY(glCompileShader)
	ENTRY(glCompressedTexImage2D) ENTRY(glCompressedTexImage3D) ENTRY(glCreateProgram)
	ENTRY(glCreateShader) ENTRY(glCullFace) ENTRY(glDeleteBuffers) ENTRY(glDeleteProgram)
	ENTRY(glDeleteFramebuffers) ENTRY(glDeleteRenderbuffers) ENTRY(glDeleteSamplers) ENTRY(glDeleteShader) ENTRY(glDeleteTextures) ENTRY(glDepthFunc) ENTRY(glDepthMask)
	ENTRY(glDepthRange) ENTRY(glDisable) ENTRY(glDisableVertexAttribArray) ENTRY(glDrawArrays) ENTRY(glDrawBuffers)
	ENTRY(glDrawElements) ENTRY(glDrawElementsBaseVertex) ENTRY(glEnable) ENTRY(glEnableVertexAttribArray)
	ENTRY(glEndQuery) ENTRY(glFinish) ENTRY(glFlush) ENTRY(glFramebufferRenderbuffer) ENTRY(glFramebufferTexture2D)
	ENTRY(glFrontFace) ENTRY(glGenBuffers) ENTRY(glGenFramebuffers) ENTRY(glGenQueries) ENTRY(glGenRenderbuffers)
	ENTRY(glGenSamplers) ENTRY(glGenTextures) ENTRY(glGenVertexArrays) ENTRY(glGenerateMipmap) ENTRY(glGetError)
	ENTRY(glGetIntegerv) ENTRY(glGetProgramInfoLog) ENTRY(glGetProgramiv) ENTRY(glGetQueryBufferObjectuiv)
	ENTRY(glGetQueryObjectuiv) ENTRY(glGetShaderInfoLog) ENTRY(glGetShaderiv) ENTRY(glGetString) ENTRY(glGetTexImage)
	ENTRY(glGetUniformLocation) ENTRY(glIsEnabled) ENTRY(glLineWidth) ENTRY(glLinkProgram) ENTRY(glMapBufferRange)
	ENTRY(glPixelStorei) ENTRY(glPolygonMode) ENTRY(glPolygonOffset) ENTRY(glReadBuffer) ENTRY(glReadPixels)
	ENTRY(glRenderbufferStorageMultisample) ENTRY(glSamplerParameterf) ENTRY(glSamplerParameterfv)
	ENTRY(glSamplerParameteri) ENTRY(glScissor) ENTRY(glShaderSource) ENTRY(glStencilFunc) ENTRY(glStencilMask)
	ENTRY(glStencilOp) ENTRY(glTexImage2D) ENTRY(glTexImage3D) ENTRY(glTexParameterf) ENTRY(glTexParameterfv)
	ENTRY(glTexParameteri) ENTRY(glTexParameteriv) ENTRY(glTexSubImage2D) ENTRY(glUniform1f) ENTRY(glUniform1i)
	ENTRY(glUniform1iv) ENTRY(glUniform2f) ENTRY(glUniform4fv) ENTRY(glUnmapBuffer) ENTRY(glUseProgram)
	ENTRY(glVertexAttrib4fv) ENTRY(glVertexAttribBinding) ENTRY(glVertexAttribFormat) ENTRY(glVertexAttribI4ui)
	ENTRY(glVertexAttribIFormat) ENTRY(glVertexAttribIPointer) ENTRY(glVertexAttribPointer) ENTRY(glViewport)
	/* (the optional ones the renderer manages without: glBufferStorage,
	glCopyImageSubData, glMemoryBarrier, glDebugMessageCallback) */
	/* (not GL's: the renderer's visibility test runs, d3d8_gl.c) */
	{ "console_gl_draw_again", (void *)console_gl_draw_again },
};

void *x360_gl_function(const char *name)
{
	size_t index;

	for (index = 0; index < sizeof(entries) / sizeof(entries[0]); index++)
	{
		if (!strcmp(entries[index].name, name))
			return entries[index].function;
	}
	return NULL;
}
