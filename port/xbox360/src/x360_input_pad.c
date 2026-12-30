/*
X360_INPUT_PAD.C

The console's controllers (XInput) as the original Xbox's gamepad
(xbox360_input.c gives them to the game): the digital buttons keep their
bits (the D-pad, Start, Back and the sticks' clicks are the same on both),
A, B, X and Y become the Xbox's analog buttons, the shoulder buttons the
white (left) and black (right) buttons, as the desktop builds map them
(port/linux/src/xinput_sdl.c).

debug.test_input "bot:<seed>" drives controller 1 for automated runs, as on
the desktop builds: it walks and strafes, turns, fires every few seconds,
jumps now and then and throws a grenade every seven seconds.

debug.test_input "menu:<buttons>" presses buttons one after another, for
testing the menus without a controller, as on the desktop builds: a, b, x,
y, lb, rb, up, down, left, right, start, back, or wait (none), separated by
spaces or commas. "2:a" presses it on controller 2 (1 to 4; a controller
named anywhere in the list is connected from the start). "bot" hands
controller 1 to the bot above from then on. A step lasts a second, or six
frames when those take longer (an emulator), and its button is down for
the first two frames (one when they are slow, so a held d-pad never
repeats).
*/

#include <xtl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "x360_port.h"

/* the original Xbox's analog buttons */
enum
{
	XBOX_A,
	XBOX_B,
	XBOX_X,
	XBOX_Y,
	XBOX_BLACK,
	XBOX_WHITE,
	XBOX_LEFT_TRIGGER,
	XBOX_RIGHT_TRIGGER,
};

static DWORD reported_ports;

#ifdef HALO_CONSOLE_DEBUG_TOOLS
/* Developer tools: "fake_pad" in game:\gl.txt keeps controller 1 connected (at
rest) while it is not, so an automated run is never paused for it. A normal
build does not read it: a real controller is detected without it. */
static int fake_pad(void)
{
	static int loaded = -1;

	if (loaded < 0)
	{
		FILE *file = fopen("game:\\gl.txt", "rb");
		char word[64];

		loaded = 0;
		if (file)
		{
			while (fscanf(file, "%63s", word) == 1)
			{
				if (!strcmp(word, "fake_pad"))
					loaded = 1;
			}
			fclose(file);
		}
	}
	return loaded;
}
#else
static int fake_pad(void)
{
	return 0;
}
#endif
/* (the game's settings: port_config.c) */
int config_text(const char *name, char *text, size_t size);

/* debug.test_input's seed for "bot:<seed>", or -1 for no bot */
static long test_input_bot_seed(void)
{
	static long seed = -2;

	if (seed == -2)
	{
		char text[64];

		seed = -1;
		if (config_text("debug.test_input", text, sizeof(text)) && !strncmp(text, "bot:", 4))
		{
			seed = atol(text + 4);
			if (seed < 0)
				seed = -seed;
			x360_log("controller 1: debug.test_input bot, seed %ld", seed);
		}
	}
	return seed;
}

/* the bot's controller at this moment: a pattern of its own for each seed */
static void test_input_bot(long seed, struct x360_pad *pad)
{
	DWORD now = GetTickCount() + (DWORD)seed * 977;
	DWORD walk = now % 4000, fire = now % 3000, grenade = (now + 2000) % 7000, jump = (now + 500) % 11000;

	memset(pad, 0, sizeof(*pad));
	pad->thumb_ly = walk < 3000 ? 22000 : 0;
	pad->thumb_lx = (now / 5000) % 2 ? 12000 : -12000;
	pad->thumb_rx = (short)(seed % 2 ? 9000 : -9000);
	pad->thumb_ry = (now / 2500) % 2 ? 4000 : -4000;
	pad->analog[XBOX_RIGHT_TRIGGER] = fire < 300 ? 255 : 0;
	pad->analog[XBOX_LEFT_TRIGGER] = grenade < 200 ? 255 : 0;
	pad->analog[XBOX_A] = jump < 150 ? 255 : 0;
}

/* ---------- debug.test_input "menu:<buttons>" */

enum
{
	MENU_STEP_MILLISECONDS = 1000,
	MENU_STEP_FRAMES = 6,
	MENU_PRESS_FRAMES = 2,
	MENU_PRESS_MILLISECONDS = 150,
};

/* (x360_frame_counters.c) */
extern unsigned long x360_frames_presented;

static char menu_text[4096];
static int menu_loaded;
static DWORD menu_ports; /* the controllers the list names */
static const char *menu_token; /* this step's, or NULL when the list is done */
static DWORD menu_step_since;
static unsigned long menu_frame_at; /* the frame counted last */
static int menu_step_frames;
static int menu_bot; /* "bot" was reached */

/* a token's controller (0 to 3) and where its button's name starts */
static int menu_token_port(const char **token)
{
	if ((*token)[0] >= '1' && (*token)[0] <= '4' && (*token)[1] == ':')
	{
		int port = (*token)[0] - '1';

		*token += 2;
		return port;
	}
	return 0;
}

static const char *menu_token_after(const char *token)
{
	token += strcspn(token, " ,");
	token += strspn(token, " ,");
	return *token ? token : NULL;
}

static int menu_token_is(const char *token, const char *name)
{
	size_t length = strcspn(token, " ,");

	return length == strlen(name) && !strncmp(token, name, length);
}

/* nonzero when debug.test_input is a menu list */
static int test_input_menu(void)
{
	if (!menu_loaded)
	{
		char text[sizeof(menu_text) + 8];

		menu_loaded = 1;
		if (config_text("debug.test_input", text, sizeof(text)) && !strncmp(text, "menu:", 5))
		{
			const char *token;

			snprintf(menu_text, sizeof(menu_text), "%s", text + 5);
			menu_token = menu_text + strspn(menu_text, " ,");
			if (!*menu_token)
				menu_token = NULL;
			menu_ports = 1;
			for (token = menu_token; token; token = menu_token_after(token))
			{
				const char *name = token;

				menu_ports |= 1UL << menu_token_port(&name);
			}
			menu_step_since = GetTickCount();
			menu_frame_at = x360_frames_presented;
			x360_log("controller 1: debug.test_input menu list (controllers 0x%lx)", menu_ports);
		}
	}
	return menu_text[0] != 0;
}

/* the list's controller at this moment */
static void test_input_menu_read(int port, struct x360_pad *pad)
{
	DWORD now = GetTickCount();
	const char *name;

	memset(pad, 0, sizeof(*pad));
	if (menu_token && x360_frames_presented != menu_frame_at)
	{
		menu_frame_at = x360_frames_presented;
		menu_step_frames++;
		if (menu_step_frames >= MENU_STEP_FRAMES && now - menu_step_since >= MENU_STEP_MILLISECONDS)
		{
			menu_token = menu_token_after(menu_token);
			menu_step_since = now;
			menu_step_frames = 0;
			if (menu_token && menu_token_is(menu_token, "bot"))
			{
				menu_bot = 1;
				menu_token = NULL;
			}
			if (!menu_token)
				x360_log("controller 1: debug.test_input menu list done%s", menu_bot ? ", the bot plays" : "");
		}
	}
	/* (down for two frames, or one when the second would come late enough to
	count as the d-pad's repeat) */
	if (!menu_token || menu_step_frames >= MENU_PRESS_FRAMES ||
		(menu_step_frames >= 1 && now - menu_step_since >= MENU_PRESS_MILLISECONDS))
		return;
	name = menu_token;
	if (menu_token_port(&name) != port)
		return;
	if (menu_token_is(name, "a"))
		pad->analog[XBOX_A] = 255;
	else if (menu_token_is(name, "b"))
		pad->analog[XBOX_B] = 255;
	else if (menu_token_is(name, "x"))
		pad->analog[XBOX_X] = 255;
	else if (menu_token_is(name, "y"))
		pad->analog[XBOX_Y] = 255;
	else if (menu_token_is(name, "lb"))
		pad->analog[XBOX_WHITE] = 255;
	else if (menu_token_is(name, "rb"))
		pad->analog[XBOX_BLACK] = 255;
	else if (menu_token_is(name, "up"))
		pad->buttons = XINPUT_GAMEPAD_DPAD_UP;
	else if (menu_token_is(name, "down"))
		pad->buttons = XINPUT_GAMEPAD_DPAD_DOWN;
	else if (menu_token_is(name, "left"))
		pad->buttons = XINPUT_GAMEPAD_DPAD_LEFT;
	else if (menu_token_is(name, "right"))
		pad->buttons = XINPUT_GAMEPAD_DPAD_RIGHT;
	else if (menu_token_is(name, "start"))
		pad->buttons = XINPUT_GAMEPAD_START;
	else if (menu_token_is(name, "back"))
		pad->buttons = XINPUT_GAMEPAD_BACK;
}

#ifdef HALO_CONSOLE_DEBUG_TOOLS
static WORD last_buttons[XUSER_MAX_COUNT];
static int button_logs;
#endif

int x360_pad_read(int port, struct x360_pad *pad)
{
	XINPUT_STATE state;
	WORD buttons;
	DWORD result;

	memset(pad, 0, sizeof(*pad));
	if (port < 0 || port >= XUSER_MAX_COUNT)
		return 0;
	if (port == 0 && test_input_bot_seed() >= 0)
	{
		test_input_bot(test_input_bot_seed(), pad);
		return 1;
	}
	if (test_input_menu() && (menu_ports & (1UL << port)))
	{
		test_input_menu_read(port, pad);
		if (port == 0 && menu_bot)
			test_input_bot(1, pad);
		return 1;
	}
	memset(&state, 0, sizeof(state));
	result = XInputGetState((DWORD)port, &state);
	if (result != ERROR_SUCCESS)
	{
		if (reported_ports & (1UL << port))
		{
			reported_ports &= ~(1UL << port);
			x360_log("controller %d: disconnected", port + 1);
		}
		return port == 0 && fake_pad();
	}
	if (!(reported_ports & (1UL << port)))
	{
		reported_ports |= 1UL << port;
		x360_log("controller %d: connected", port + 1);
	}
	buttons = state.Gamepad.wButtons;
#ifdef HALO_CONSOLE_DEBUG_TOOLS
	/* (developer tools: the first presses, in the log; a normal build keeps
	port.txt free of them) */
	if (buttons != last_buttons[port] && button_logs < 200)
	{
		button_logs++;
		x360_log("controller %d: buttons 0x%04x, triggers %d %d, left stick %d %d", port + 1, buttons,
			state.Gamepad.bLeftTrigger, state.Gamepad.bRightTrigger, state.Gamepad.sThumbLX, state.Gamepad.sThumbLY);
	}
	last_buttons[port] = buttons;
#endif
	/* D-pad, Start, Back, the sticks' clicks: the same bits */
	pad->buttons = buttons & 0x00ff;
	pad->analog[XBOX_A] = (buttons & XINPUT_GAMEPAD_A) ? 255 : 0;
	pad->analog[XBOX_B] = (buttons & XINPUT_GAMEPAD_B) ? 255 : 0;
	pad->analog[XBOX_X] = (buttons & XINPUT_GAMEPAD_X) ? 255 : 0;
	pad->analog[XBOX_Y] = (buttons & XINPUT_GAMEPAD_Y) ? 255 : 0;
	pad->analog[XBOX_WHITE] = (buttons & XINPUT_GAMEPAD_LEFT_SHOULDER) ? 255 : 0;
	pad->analog[XBOX_BLACK] = (buttons & XINPUT_GAMEPAD_RIGHT_SHOULDER) ? 255 : 0;
	pad->analog[XBOX_LEFT_TRIGGER] = state.Gamepad.bLeftTrigger;
	pad->analog[XBOX_RIGHT_TRIGGER] = state.Gamepad.bRightTrigger;
	pad->thumb_lx = state.Gamepad.sThumbLX;
	pad->thumb_ly = state.Gamepad.sThumbLY;
	pad->thumb_rx = state.Gamepad.sThumbRX;
	pad->thumb_ry = state.Gamepad.sThumbRY;
	return 1;
}

void x360_pad_rumble(int port, unsigned short left, unsigned short right)
{
	XINPUT_VIBRATION vibration;

	if (port < 0 || port >= XUSER_MAX_COUNT)
		return;
	vibration.wLeftMotorSpeed = left;
	vibration.wRightMotorSpeed = right;
	XInputSetState((DWORD)port, &vibration);
}
