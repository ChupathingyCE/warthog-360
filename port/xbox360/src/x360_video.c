/*
X360_VIDEO.C

The console's screen: its Direct3D 9 device, made once, and shaders
compiled from HLSL on the console (D3DX's compiler, which the SDK's d3dx9
library has: the game's shaders are made at run time from the Xbox's
microcode, so they cannot all be compiled ahead of time).

Before the renderer exists, x360_video_probe checks the pieces it will
stand on, and says so in the log: the device, the compiler, a triangle
drawn with what it compiled, and the frame presented.

The screen's gamma ramp: Direct3D treats the frame as sRGB and bends the
ramp for the display the console reports (VdGetCurrentDisplayGamma: BT.709
on an HDTV), which darkens the dark half (17 of 255 came out 6, 34 came out
18). The game was made for the original Xbox, whose TV got the frame as
drawn, so x360_video_device hands Direct3D the inverse ramp and the screen
gets the frame as drawn. The ramp is made again only when the display the
console reports changes (looked at every second, in the final pass).

The final pass (x360_video_final_pass): the frame copied to the screen,
with display.gamma, the last thing drawn before the present. Both renderers
draw the frame into a texture of their own and hand it here. The pass sets
every state it draws with, and display.gamma is a table in a texture, not
a shader constant: nothing it leaves on the device can reach the next
frame's draws (the gamma blit used to leave pixel constant c0 behind,
warthog-360 #121). The renderer forgets its own record of the device's
state after it.
*/

#include <xtl.h>
#include <math.h>
#include <string.h>

#include "x360_port.h"
#include "x360_frame_counters.h"
#include "x360_gamma_table.h"

static D3DDevice *device;

/* (the game's settings: port_config.c) */
double config_real(const char *name);

/* the display the ramp was made for */
static DWORD ramp_type = 0xFFFFFFFFUL;
static float ramp_power;

/* the kernel's display gamma (xboxkrnl): 1 sRGB, 2 BT.709, 3 a power
(*power), anything else linear; Direct3D bends the ramp for all but sRGB, and
linear the same as BT.709 */
void __stdcall VdGetCurrentDisplayGamma(DWORD *type, float *power);

static double srgb_encode(double light)
{
	return light <= 0.0031308 ? light * 12.92 : 1.055 * pow(light, 1.0 / 2.4) - 0.055;
}

static double bt709_decode(double value)
{
	return value < 0.081 ? value / 4.5 : pow((value + 0.099) / 1.099, 1.0 / 0.45);
}

/* a ramp that Direct3D's display correction turns back into a straight line */
static void output_ramp_straight(void)
{
	static D3DGAMMARAMP ramp;
	DWORD type = 0;
	float power = 0.0f;
	int index;

	VdGetCurrentDisplayGamma(&type, &power);
	ramp_type = type;
	ramp_power = power;
	for (index = 0; index < 256; index++)
	{
		double value = index / 255.0;
		double wanted;

		switch (type)
		{
		case 1: wanted = value; break; /* (sRGB: left as it is) */
		case 3: wanted = power > 0.1f && power < 10.0f ? srgb_encode(pow(value, (double)power)) : value; break;
		default: wanted = srgb_encode(bt709_decode(value)); break; /* (BT.709, and linear's the same) */
		}
		if (wanted < 0.0)
			wanted = 0.0;
		if (wanted > 1.0)
			wanted = 1.0;
		/* (10.6 fixed point, as GetGammaRamp gives them) */
		ramp.red[index] = ramp.green[index] = ramp.blue[index] = (WORD)((DWORD)(wanted * 1023.0 + 0.5) << 6);
	}
	D3DDevice_SetGammaRamp(device, 0, &ramp);
	x360_log("video: display gamma type %lu (power %.2f): ramp set so the screen gets the frame as drawn",
		(unsigned long)type, (double)power);
}

/* the ramp made again if the console reports another display than the one
it was made for */
static void output_ramp_check(void)
{
	DWORD type = 0;
	float power = 0.0f;

	VdGetCurrentDisplayGamma(&type, &power);
	if (type != ramp_type || power != ramp_power)
		output_ramp_straight();
}

void *x360_video_device(void)
{
	D3DPRESENT_PARAMETERS parameters;
	HRESULT result;

	if (device)
		return device;
	memset(&parameters, 0, sizeof(parameters));
	parameters.BackBufferWidth = 1280;
	parameters.BackBufferHeight = 720;
	parameters.BackBufferFormat = D3DFMT_A8R8G8B8;
	parameters.BackBufferCount = 1;
	parameters.MultiSampleType = D3DMULTISAMPLE_NONE;
	parameters.SwapEffect = D3DSWAPEFFECT_DISCARD;
	/* (no depth for the screen: nothing drawn to it tests depth, and its
	depth's EDRAM would be the game's render targets', which follow the back
	buffer: x360_gl.c) */
	parameters.EnableAutoDepthStencil = FALSE;
	parameters.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
	result = Direct3D_CreateDevice(0, D3DDEVTYPE_HAL, NULL, D3DCREATE_HARDWARE_VERTEXPROCESSING, &parameters,
		&device);
	x360_log("video: device 1280x720: 0x%08lx", (unsigned long)result);
	if (FAILED(result))
		device = NULL;
	else
	{
		output_ramp_straight();
		/* (the frame line's waits on the GPU: x360_frame_counters.c) */
		D3DDevice_SetBlockCallback(device, 0, (D3DBLOCKCALLBACK)x360_frame_counters_block);
	}
	return device;
}

/* compiles HLSL source for a profile ("vs_3_0", "ps_3_0"); the microcode,
or NULL with the compiler's message in the log. The caller frees it with
x360_video_shader_free. */
void *x360_video_compile(const char *source, const char *profile, unsigned long *size)
{
	LPD3DXBUFFER shader = NULL, errors = NULL;
	HRESULT result = D3DXCompileShader(source, (UINT)strlen(source), NULL, NULL, "main", profile, 0, &shader,
		&errors, NULL);

	if (FAILED(result) || !shader)
	{
		x360_log("video: %s compile failed (0x%08lx): %s", profile, (unsigned long)result,
			errors ? (const char *)errors->lpVtbl->GetBufferPointer(errors) : "(no message)");
		if (errors)
			errors->lpVtbl->Release(errors);
		return NULL;
	}
	if (errors)
		errors->lpVtbl->Release(errors);
	if (size)
		*size = shader->lpVtbl->GetBufferSize(shader);
	return shader;
}

const void *x360_video_shader_code(void *shader)
{
	LPD3DXBUFFER buffer = shader;

	return buffer->lpVtbl->GetBufferPointer(buffer);
}

void x360_video_shader_free(void *shader)
{
	LPD3DXBUFFER buffer = shader;

	if (buffer)
		buffer->lpVtbl->Release(buffer);
}

void x360_video_probe(void)
{
	static const char vertex_source[] =
		"struct output { float4 position : POSITION; float4 color : COLOR0; };\n"
		"output main(float4 position : POSITION, float4 color : COLOR0)\n"
		"{ output result; result.position = position; result.color = color; return result; }\n";
	static const char pixel_source[] =
		"float4 main(float4 color : COLOR0) : COLOR { return color; }\n";
	static const D3DVERTEXELEMENT9 elements[] =
	{
		{ 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
		{ 0, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
		D3DDECL_END()
	};
	static const float triangle[3][8] =
	{
		{ 0.0f, 0.6f, 0.5f, 1.0f, 1.0f, 0.2f, 0.2f, 1.0f },
		{ 0.6f, -0.6f, 0.5f, 1.0f, 0.2f, 1.0f, 0.2f, 1.0f },
		{ -0.6f, -0.6f, 0.5f, 1.0f, 0.2f, 0.2f, 1.0f, 1.0f },
	};
	D3DDevice *probe_device = x360_video_device();
	void *vertex_code, *pixel_code;
	D3DVertexShader *vertex_shader = NULL;
	D3DPixelShader *pixel_shader = NULL;
	D3DVertexDeclaration *declaration;
	unsigned long vertex_size = 0, pixel_size = 0;
	int frame;

	if (!probe_device)
		return;
	/* the compile runs in every build: D3DX's first compile has to come
	here, before the game starts (a first compile from the renderer faults
	inside the compiler and every later one fails); only the triangle is the
	console developer tools' */
	vertex_code = x360_video_compile(vertex_source, "vs_3_0", &vertex_size);
	pixel_code = x360_video_compile(pixel_source, "ps_3_0", &pixel_size);
	x360_log("video: compiled a vertex shader (%lu bytes) and a pixel shader (%lu bytes)", vertex_size, pixel_size);
	if (vertex_code)
		vertex_shader = D3DDevice_CreateVertexShader(x360_video_shader_code(vertex_code));
	if (pixel_code)
		pixel_shader = D3DDevice_CreatePixelShader(x360_video_shader_code(pixel_code));
	declaration = D3DDevice_CreateVertexDeclaration(elements);
	x360_log("video: shaders %s, declaration %s", vertex_shader && pixel_shader ? "made" : "not made",
		declaration ? "made" : "not made");
#ifdef HALO_CONSOLE_DEBUG_TOOLS
	for (frame = 0; frame < 60; frame++)
	{
		D3DDevice_Clear(probe_device, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0x10, 0x20, 0x30),
			1.0f, 0, FALSE);
		if (vertex_shader && pixel_shader && declaration)
		{
			D3DDevice_SetVertexDeclaration(probe_device, declaration);
			D3DDevice_SetVertexShader(probe_device, vertex_shader);
			D3DDevice_SetPixelShader(probe_device, pixel_shader);
			D3DDevice_DrawVerticesUP(probe_device, D3DPT_TRIANGLELIST, 3, triangle, sizeof(triangle[0]));
		}
		D3DDevice_Present(probe_device);
	}
	x360_log("video: probe drew 60 frames");
#else
	(void)frame;
	(void)triangle;
#endif
	x360_video_shader_free(vertex_code);
	x360_video_shader_free(pixel_code);
}

/* ---------- the final pass */

static const char final_vertex_source[] =
	"struct output { float4 position : POSITION; float2 uv : TEXCOORD0; };\n"
	"output main(float4 position : POSITION, float2 uv : TEXCOORD0)\n"
	"{ output result; result.position = position; result.uv = uv; return result; }\n";
static const char final_copy_source[] =
	"sampler2D picture : register(s0);\n"
	"float4 main(float2 uv : TEXCOORD0) : COLOR { return tex2D(picture, uv); }\n";
/* (each channel looked up in display.gamma's table, 256 texels across:
value v is texel v's middle, (v + 0.5) / 256) */
static const char final_gamma_source[] =
	"sampler2D picture : register(s0);\n"
	"sampler2D gamma_table : register(s1);\n"
	"float4 main(float2 uv : TEXCOORD0) : COLOR\n"
	"{\n"
	"	float4 c = tex2D(picture, uv);\n"
	"	float3 at = saturate(c.rgb) * (255.0 / 256.0) + (0.5 / 256.0);\n"
	"	c.r = tex2D(gamma_table, float2(at.r, 0.5)).r;\n"
	"	c.g = tex2D(gamma_table, float2(at.g, 0.5)).r;\n"
	"	c.b = tex2D(gamma_table, float2(at.b, 0.5)).r;\n"
	"	return c;\n"
	"}\n";

static struct
{
	BOOL tried, ready;
	D3DVertexShader *vertex;
	D3DPixelShader *copy, *gamma;
	D3DVertexDeclaration *declaration;
	/* display.gamma's table (NULL at 1.0: the picture is copied as it is) */
	D3DTexture *table;
	unsigned long passes;
} final;

static void *final_shader(const char *source, const char *profile, BOOL vertex)
{
	void *code = x360_video_compile(source, profile, NULL);
	void *shader = NULL;

	if (!code)
		return NULL;
	if (vertex)
		shader = D3DDevice_CreateVertexShader(x360_video_shader_code(code));
	else
		shader = D3DDevice_CreatePixelShader(x360_video_shader_code(code));
	x360_video_shader_free(code);
	return shader;
}

/* display.gamma's table as a 256x1 texture, or none at 1.0 */
static void final_table_make(void)
{
	unsigned char table[256];
	double gamma = x360_gamma_clamped(config_real("display.gamma"));
	D3DLOCKED_RECT locked;
	int index;

	if (gamma == 1.0)
		return;
	x360_gamma_table(table, gamma);
	if (FAILED(IDirect3DDevice9_CreateTexture(device, 256, 1, 1, 0, D3DFMT_LIN_A8R8G8B8, 0, &final.table, NULL)) ||
		!final.table)
	{
		final.table = NULL;
		x360_log("video: display.gamma %.2f: no texture for its table, the picture goes out as drawn", gamma);
		return;
	}
	IDirect3DTexture9_LockRect(final.table, 0, &locked, NULL, 0);
	for (index = 0; index < 256; index++)
	{
		/* (the same value in every channel: the byte order does not matter) */
		((DWORD *)locked.pBits)[index] = 0xFF000000UL | (DWORD)table[index] * 0x010101UL;
	}
	IDirect3DTexture9_UnlockRect(final.table, 0);
	x360_log("video: display.gamma %.2f: the picture raised to %.3f in the final pass (17 -> %u, 128 -> %u)", gamma,
		1.0 / gamma, table[17], table[128]);
}

static BOOL final_ready(void)
{
	static const D3DVERTEXELEMENT9 elements[] =
	{
		{ 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
		{ 0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
		D3DDECL_END()
	};

	if (final.tried)
		return final.ready;
	final.tried = TRUE;
	if (!x360_video_device())
		return FALSE;
	final.vertex = final_shader(final_vertex_source, "vs_3_0", TRUE);
	final.copy = final_shader(final_copy_source, "ps_3_0", FALSE);
	final.declaration = D3DDevice_CreateVertexDeclaration(elements);
	final_table_make();
	if (final.table)
	{
		final.gamma = final_shader(final_gamma_source, "ps_3_0", FALSE);
		if (!final.gamma)
		{
			IDirect3DResource9_Release((D3DResource *)final.table);
			final.table = NULL;
		}
	}
	final.ready = final.vertex && final.copy && final.declaration;
	if (!final.ready)
		x360_log("video: cannot make the final pass's shaders");
	return final.ready;
}

static void final_sampler(DWORD sampler, BOOL linear)
{
	DWORD filter = linear ? D3DTEXF_LINEAR : D3DTEXF_POINT;

	D3DDevice_SetSamplerState(device, sampler, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
	D3DDevice_SetSamplerState(device, sampler, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	D3DDevice_SetSamplerState(device, sampler, D3DSAMP_MAGFILTER, filter);
	D3DDevice_SetSamplerState(device, sampler, D3DSAMP_MINFILTER, filter);
	D3DDevice_SetSamplerState(device, sampler, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	D3DDevice_SetSamplerState(device, sampler, D3DSAMP_MAXMIPLEVEL, 0);
	D3DDevice_SetSamplerState(device, sampler, D3DSAMP_MINMIPLEVEL, 0);
}

BOOL x360_video_final_pass(void *picture, const float uv[4], const float rectangle[4], BOOL linear)
{
	float vertices[4][6];
	D3DVIEWPORT9 viewport = { 0, 0, 1280, 720, 0.0f, 1.0f };
	int corner;

	if (!picture || !final_ready())
		return FALSE;
	/* (the display the ramp was made for, once a second) */
	if (final.passes++ % 60 == 0)
		output_ramp_check();
	for (corner = 0; corner < 4; corner++)
	{
		float x = (corner & 1) ? rectangle[2] : rectangle[0], y = (corner & 2) ? rectangle[3] : rectangle[1];

		vertices[corner][0] = x / 1280.0f * 2.0f - 1.0f;
		vertices[corner][1] = 1.0f - y / 720.0f * 2.0f;
		vertices[corner][2] = 0.0f;
		vertices[corner][3] = 1.0f;
		vertices[corner][4] = (corner & 1) ? uv[2] : uv[0];
		vertices[corner][5] = (corner & 2) ? uv[3] : uv[1];
	}
	/* every state the pass draws with, set here (the screen is the
	caller's bound target) */
	D3DDevice_SetViewport(device, &viewport);
	D3DDevice_SetRenderState(device, D3DRS_HALFPIXELOFFSET, TRUE);
	D3DDevice_SetRenderState(device, D3DRS_ALPHABLENDENABLE, FALSE);
	D3DDevice_SetRenderState(device, D3DRS_ALPHATESTENABLE, FALSE);
	D3DDevice_SetRenderState(device, D3DRS_ZENABLE, FALSE);
	D3DDevice_SetRenderState(device, D3DRS_ZWRITEENABLE, FALSE);
	D3DDevice_SetRenderState(device, D3DRS_STENCILENABLE, FALSE);
	D3DDevice_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
	D3DDevice_SetRenderState(device, D3DRS_SCISSORTESTENABLE, FALSE);
	D3DDevice_SetRenderState(device, D3DRS_FILLMODE, D3DFILL_SOLID);
	D3DDevice_SetRenderState(device, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
	D3DDevice_SetVertexDeclaration(device, final.declaration);
	D3DDevice_SetVertexShader(device, final.vertex);
	D3DDevice_SetTexture_Inline(device, 0, (D3DBaseTexture *)picture);
	final_sampler(0, linear);
	if (final.table && final.gamma)
	{
		D3DDevice_SetPixelShader(device, final.gamma);
		D3DDevice_SetTexture_Inline(device, 1, (D3DBaseTexture *)final.table);
		final_sampler(1, FALSE);
	}
	else
		D3DDevice_SetPixelShader(device, final.copy);
	D3DDevice_DrawVerticesUP(device, D3DPT_TRIANGLESTRIP, 4, vertices, sizeof(vertices[0]));
	/* (the table is no texture of the renderer's: not left bound) */
	if (final.table && final.gamma)
		D3DDevice_SetTexture_Inline(device, 1, NULL);
	return TRUE;
}
