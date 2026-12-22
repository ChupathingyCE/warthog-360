# Xbox 360

`ninja xbox360` builds the game for the Xbox 360: `build/xbox360/default.xex`. It is the game's Windows build's arrangement (the game's port/windows/README.md) on the console's PowerPC: the game's sources and the desktop platform layer (the game's `port/linux/src`, in the `chupathingyce` submodule), with the console's own units in `src`. `build.py` is the build, which the game's `configure.py` loads (`--console-port port/xbox360`).

## Status

Blood Gulch loads, draws and plays (driven in a Ghost on hardware, still a little laggy). Networking works on hardware: the console lists and joins servers (below). A multiplayer game plays on the console. The campaign is not a goal yet. There is no high-res HUD on the 360: it is built without the high-res HUD's pictures, and the maps' own HUD is drawn. The build is a console build (`HALO_CONSOLE`): the desktop extras stay out until the baseline holds, then come back one at a time. It is sized for the 360's 512 MB, not the original Xbox's 64 MB.

Test builds run on real consoles with testers, and each is checked in Xenia first ("Smoke test in Xenia", below). Test builds hold 32 players (`--console-players 32`; the game's default is 16). The known issues are in the repository's README.

How it is put together:

- The game and `port/linux/src` see the original Xbox's SDK declarations (`port/include/xdk`), as on every other port. `src/x360_*.c` see the console's own SDK. Functions both define are renamed for the game's side (`include/halo_xbox360_api_names.h`).
- Pointers are 32 bits, but the Xbox's addresses are the console's executable's, so the game runs with the 64-bit builds' pointer mode over a relocatable window (`HALO_64BIT` and `HALO_WINDOW_TRANSLATED`, the game's `source/cseries/xbox_address.h`): Xbox addresses 0x7A000000 to 0x88000000 (a 96 MB heap, `HALO_CONSOLE_WINDOW_LOW` in `include/halo_xbox360_prefix.h`, then 128 MB of contiguous memory) are one 224 MB block wherever the console has it, and an Xbox address is one add away from its pointer (`src/x360_memory.c`).
- `src/x360_posix.c`, `x360_files.c`, `x360_net.c` and `x360_system.c` give the platform layer the POSIX, file, socket and SDL calls it makes, on the console's kernel, XNet and C runtime. Paths are made the console's: backslashes, below `game:\`.
- Thread-local variables are emulated (`-femulated-tls`, `src/x360_tls.c`): the console's TLS is Microsoft's compiler's.
- `src/xbox360_platform.c` and `src/xbox360_input.c` stand in for `sdl_platform.c` and `xinput_sdl.c`, as the dedicated server's units do; the controllers are the console's (`src/x360_input_pad.c`).
- The shared code's hooks are the game's console capabilities, turned on from `HALO_XBOX360_CONSOLE` (the game's `port/linux/include/halo_console_features.h`): the debug channel (`console_debug_print`), halts back to the launcher (`console_exit_to_launcher`), the GL layer (`console_gl_buffer_alias`), the Xbox's texture cache and draw limits, no write watch, and the bring-up logs with the developer tools. The maps are byte-swapped as they load by the game's `port/console/game` (`HALO_BIG_ENDIAN`).

## Renderers

The game draws with one of two renderers, chosen by `display.renderer` in `game:\config.toml` when the game starts:

- `"gl"`, the default: the desktop renderer (the game's `port/linux/src/d3d8_gl.c`) over the OpenGL layer of `src/x360_gl.c`, whose GLSL `src/x360_glsl.c` turns into HLSL.
- `"native"`, a test: the game's Direct3D 8 device handed to the console's Direct3D 9 directly, without the OpenGL layer (the game's `port/linux/src/d3d8_console.inl` over its `console_renderer.h`, defined here by `src/d3d8_x360.c`). Textures are made once (in the GPU's tiled layout with `console.native_tiled_textures = true`, a test), shaders are read from the shader pack or compiled once and kept in `game:\shaders`, state and constants are set only when they change, the map's vertices and indices are read where they are, and occlusion queries are never waited for. If it cannot start, the game draws with `"gl"`.

`configure.py --x360-renderer native` makes `"native"` the default of a new `config.toml`. Either renderer can be set in the file afterwards.

Shaders are compiled on the console by the SDK's compiler, about 70 to 230 ms each. The ones the build ships are one file, `shader_pack.bin` (`src/x360_shader_pack.h`), read whole once as the renderer starts (`src/x360_shader_cache.c`); the game's own list of the shaders it has drawn with, `shader_cache.bin`, makes every one of them at start-up, before the first frame, so a shader in the pack is a lookup in memory, never a compile or a file to open in play. Each is named by a hash of its HLSL text and the cache's version (`src/x360_shader_key.h`, which has the XDK's version in it). The HLSL text is the key on purpose: a change to `src/x360_glsl.c` that leaves a shader's text alone keeps its entry, and one that changes it must compile it again anyway. The pack also has a GLSL index (`port/xbox360/shaders/glsl_index.txt`, made by `tests/shader_cache_test --index`): which compiled shader each GLSL text in the list translates to, so start-up finds every shader without translating it (that was most of the start-up's shader time). The index is used only when it was made by the build's own translator and cache version: `X360_GLSL_TRANSLATOR` in `src/x360_shader_key.h` is the hash of `src/x360_glsl.c` (`tools/xbox360_shader_pack.py stamp`), and with another translator's index `port.txt` says so and each shader is translated to find it, as before. A shader the pack does not have is compiled on the console, named in `port.txt` (`gl: compiled ... (not in the shader pack)`), and kept in `game:\shaders` so the next run reads it from there. Xenia runs the console's own code, the SDK's compiler with it, so the shaders are made there: configure with `--x360-shader-cache-build` (the game's shader prep kept in; never a build to ship), `ninja xbox360`, then `tools/xbox360_shader_cache.sh` runs that build through every multiplayer and campaign map, with and without per-pixel lighting, where `debug.draw_every_shader` draws each map's first frame through every shader its tags hold and the bot plays a minute; the compiled shaders go in `port/xbox360/shaders` (one file each, so a new shader is a new file in a change), with `coverage.txt` in its logs, and `tools/xbox360_package.py` packs them (`tools/xbox360_shader_pack.py`) into the game's folder. Split screen needs no runs of its own: a view's size and place are shader constants. `tests/run.sh` checks that every shader in the shipped list has its entry in the pack, by its HLSL and by its GLSL (`tests/shader_cache_test.c`, with the console's own lookups), and that `X360_GLSL_TRANSLATOR` is `src/x360_glsl.c`'s hash: after any change to `src/x360_glsl.c`, set it to the hash the check gives and make the index again (the command is in the message); make the shaders again when the pack check fails, after a change to `src/x360_glsl.c`'s output, to the game's renderer, to the XDK or to the cache's version.

Every build logs a frame's counts and times every 10 seconds (`src/x360_frame_counters.c`): the frame rate, the time in the game, the renderer and the present, the free memory, and what a frame sets on the device and copies for the GPU.

Every map load logs its steps as `map load:` lines in `port.txt` (the game's `HALO_CONSOLE_LOAD_TIMING`, `port/console/game/map_load_timing.c`): whether the map was in a cache file already, its copy into one (the drive's reads and writes, and the unpacking), the scenario's load, the game's start, the time to the first frame, and the texture and sound reads in the first 10 seconds of play. A map copied into its cache file is read ahead and written behind on threads of their own, so the drive works while the map is unpacked (`HALO_CONSOLE_COPY_OVERLAP`), and a new map goes over the cache file used longest ago (`HALO_CONSOLE_CACHE_FILES_BY_USE`).

## Requirements

- [OXDK](https://github.com/MrMilenko/OXDK)'s Xbox 360 tools, its `xbox360` folder: `~/OXDK/xbox360` (`--oxdk360 DIR`; an old OXDK360 checkout in `~/OXDK360` is found too), with `tools/cxex` built.
- Its patched clang (the Xenon calling convention) in `~/llvm-xenon` (`--llvm-xenon DIR`).
- Your own extracted Xbox 360 SDK, the folder holding `lib/xbox/xboxkrnl.lib` (`--xdk360 DIR` or `XDK_DIR`). Without it there is no target, and `ninja xbox360` says what is missing. Nothing from the SDK is in this repository, and none of it may be committed.

## Build

From the repository's root:

```sh
python3 chupathingyce/configure.py --console-port port/xbox360 --xdk360 ~/xdk360-extract/sdk/XDK --console-players 32
ninja xbox360
```

`--console-players` (16 by default, 32 for test builds) and `--console-no-debug-asserts` are the game's options for every console (the game's docs/building.md, "Console ports").

For the developer tools (below), configure with `--console-debug-tools`.

Every build stamps its first log line with the version, commit and build time, so a test can tell which build ran (a failed upload leaves the old XEX in place).

## Run

Put `default.xex` in a folder of its own on the console (`Hdd1:\Games\Warthog360\`), with the Xbox disc's `maps` folder beside it (the NTSC maps, 01.10.12.2276: at least `ui.map`). The log is on the debug channel (XBDM) and in `game:\port.txt` (the console's layer) and `game:\debug.txt` (the game's). Settings are `game:\config.toml`, written at the first start.

## Smoke test in Xenia

`tools/xenia_smoke.sh` boots `default.xex` in Xenia Canary (the Linux build) twice: once to the main menu, then straight into Blood Gulch, which it runs for 60 seconds. It needs Xvfb, Vulkan (Mesa's llvmpipe works, slowly), python3, a C compiler, and a script that makes a data root of links to your own maps. The maps are linked, never copied. Xenia's settings, content and cache stay in the test's folder. A pass in Xenia is not a pass on an Xbox 360.

A phase fails on a halt, on Xenia leaving, on the time running out, on a shader that did not compile (`gl: a ... shader did not compile`, or the native renderer's), or when the game reported no frames drawn (its `x360: frame (...)` lines; the map's must come after its scripts are read). Each phase's folder has `result.txt` with the reason, the game's logs, and a screenshot every 15 seconds in `shots/` (`--shots-every`, 0 for none; needs ImageMagick). `summary.txt` has both phases on a line each.

From a Mac, run it on a Linux machine you can reach over ssh:

```sh
tools/xenia_smoke_remote.sh --host linux-box \
    --xenia '~/xenia-canary/xenia_canary' \
    --maps-root '~/my-maps/make-data-root.sh'
```

`XENIA_SMOKE_HOST`, `XENIA_SMOKE_XENIA` and `XENIA_SMOKE_MAPS_ROOT` stand in for the three options. The script copies the build to a new folder on the host, runs the test there, brings the logs back to `build/xbox360/xenia-smoke`, and removes the folder (`--keep` leaves it). `--map`, `--seconds`, `--timeout` and `--shots-every` go to the test.

What the test works around in Xenia:

- No sound: it runs with `--apu=nop`, where XAudio2 cannot make its mastering voice. The game says so and goes on silent.
- Xenia's Linux build opens a file asked for with read and write access as write-only, so every read of the game's cache files fails. The test preloads a small library into Xenia that opens such files in its own folder for reading too.
- Xenia leaves files in `/dev/shm` when it is killed. The test removes the ones it made.
- Xenia's Linux build gets five socket calls wrong for a game that joins another: UDP datagrams go to their address and port with the bytes reversed, the port a datagram came from reaches the game reversed, a socket bound to any port is bound to 10000 (so the second one fails), a connection under way reads as an error, and `select` looks at the host's first file only. The same library puts all five right, and refuses any datagram for an address outside 127.0.0.0/8, so a test never reaches the network.

## Developer tools

A normal build has none of the following. Configured with `--console-debug-tools` (`HALO_CONSOLE_DEBUG_TOOLS`), the build adds them; the code is kept, off by default:

- The debug build's own developer tools: the profiler and its frame history, the AI, render and collision debug data, and `d:\gamestate.txt`. Without them (`HALO_CONSOLE_NO_DEBUG_TOOLS`, as on the original Xbox), a console command that needs one says so (`game/x360_debug_tools.c`).

- Harness files read from the build's folder: `game:\gl.txt` (one switch per word: `fake_pad`, `log_draws`, `no_draws`, `clear_red`, `index_le`, `log_frame=N`, `dump_at=N` and others, listed in `src/x360_gl.c`) which a normal build ignores. (`d:\camera.txt` is the game's own saved camera, read only when a script calls `director_load_camera`, as on the Xbox.) `fake_pad` keeps controller 1 connected at rest for automated runs; a real controller is detected without it. `init.txt` is the game's own start-up file and is read in every build.
- The probe triangle at start-up, the main loop's pulse and the frame profiler in the log.
- The allocation counting (every `malloc` and `free` counted by call site, and the GPU layer's physical memory by kind), with a report at the first refusal. A normal build uses the C runtime's allocator directly, with no cost per call.

Settings for testing the renderers, in `game:\config.toml`:

| Setting | What it does |
| --- | --- |
| `console.native_tiled_textures` | A test for the native renderer: `true` keeps textures in the GPU's tiled layout. Off by default. |
| `console.native_in_place` | The native renderer reads the map's vertices where they are. `false` copies them each frame instead, to compare when models look broken. On by default. |
| `console.visibility_test_runs` | Draws the lens flares' visibility tests as one run. The picture is the same. `false` draws each one in full, to compare. On by default. |
| `console.widget_pool_log` | `true` logs each new high in the menus' widget memory. For development. |
| `console.map_swap_cache` | `true` keeps each map's tags and structure BSPs, as the game swapped them to the console's byte order, in `game:\cache\maps\<map>\` the first time the map loads, and reads them there on later loads instead of swapping again (`src/x360_map_swap_cache.c`, the game's `port/console/include/map_swap_cache.h`). A copy is used only when it matches the map's header, its file's size and time, the swap code's version and its own hash; otherwise the map loads as before. Nothing is kept when the drive would have under 32 MB left. Off by default. |
| `console.picture_frame` | For comparing the renderers: saves the picture of this frame number beside the game. `0` (the default) saves none. |

## Tag swap tables

The tables that byte-swap the tags (the game's `port/console/game/tag_byte_swap_tables.c`) are generated from the game's structures as this build compiles them. After a change to a tag structure, regenerate them from a configured build and send the result to the game:

```sh
python3 chupathingyce/tools/tag_swap_generate.py --build . --maps /path/to/maps
sh chupathingyce/port/console/tests/run_tag_byte_swap_test.sh /path/to/maps/bloodgulch.map
```

## Networking

Works on hardware (RGH). The network comes up as Butter and Jelly (a Jellyfin client that runs networking and verified HTTPS on an RGH 360) brings it up, in `src/x360_net.c`:

- XNet starts with `XNET_STARTUP_BYPASS_SECURITY`, restarted on those terms if it was already up, then Winsock, then a wait of up to 8 seconds for the console's address.
- Every socket gets `setsockopt` `SO_UNENCRYPTED` (0x5801): without it the console encrypts what it sends and drops replies while reporting success. The startup flag alone is not enough.
- `socket()` always names `IPPROTO_TCP` or `IPPROTO_UDP`: protocol 0 gives a handle that never connects.
- DNS is `XNetDnsLookup`, polled until it is done; a connecting socket that `select` leaves out of the writable set is asked with `getpeername`.
- `XNetStartupParams` and `XNADDR` come from the console's own SDK headers, so their sizes are the linked `xnet.lib`'s. The game's own XNet calls never reach the SDK: they are the platform layer's (the game's `port/linux/src/xnet.c`, renamed in `include/halo_xbox360_api_names.h`).

At start-up a self-test runs on a thread of its own (`src/x360_online.c`) and logs `net test:` lines to `port.txt` and the debug channel: XNet and the link, a UDP datagram to the console's own port read back, `warthog.milenko.org` looked up, and `GET /v1/console/games?coop=1&packs=1`. The list comes over HTTPS from stats.chupathingy.org first, the site's key pinned (the game's `port/console/https`, over `src/x360_https.c`); if the site cannot be reached that way it comes over plain HTTP from `warthog.milenko.org`. A refused key or name ends the fetch: no list is taken, ONLINE GAMES says so, and the next refresh asks over HTTPS again. The same thread fetches the signed legacy table when it is due, kept beside `config.toml`. That list is the Multiplayer menu's ONLINE GAMES (`game/x360_browser_screen.c`, `HALO_CONSOLE_ONLINE_GAMES`): the original Xbox's screen and list parser (ChupathingyCE/warthog-xbox), joining a game through its invite and internet play's tunnel, as on the Xbox. X refreshes, Y changes the filter (all games, multiplayer or co-op, as Join Game's), B goes back. Co-op games are listed too: the 360 plays network co-op.

Start on ONLINE GAMES opens DELTA PROFILE (the game's `port/console/link`, `src/x360_console_link.c`): A asks for a code, shown as XXXX-XXXX with its QR code, to enter at stats.chupathingy.org/connect while signed in; then A on the console confirms. The console makes its own key the first time (`game:\delta_device.key`; it never leaves the console, and nothing secret goes over the plain HTTP the console uses) and keeps the profile's handle in `game:\delta_link.txt`. The screen then shows DELTA: @handle. The 360's Delta Peer PROFILE carries the console's ID, so its games count toward the profile. Unlink it on the site's profile page. Keep `delta_device.key` to yourself.

Byte order: the game's own network code converts every message, game advertisement and settings record to the wire's little-endian on a big-endian build (`HALO_BIG_ENDIAN`; the game's `port/linux/game/network_distributed.c`). The start-up self-test writes `net test: byte order: all N samples as the PC's bytes` to `port.txt` when the conversion matches the PC's bytes (`network_wire_self_test`), and `FAILED` with the message kinds that differ when it doesn't. Only a build with the developer tools carries the samples; other builds say `net test: byte order: not checked`.

Delta: the console is a Delta Peer client (`HALO_CONSOLE_DELTA`, as on the original Xbox). It joins a Delta host by its wire and range, whatever OpenCE number the host announces, and reads the host's game settings in the layout of that number. A game it cannot join says why on the Online Games screen. It hears text chat and says the controller's quick lines (no keyboard). It never hosts on Delta. `sh port/xbox360/tests/run.sh` checks the join decision on the host.

Logs never show an address, only its kind (private, public).

## Notes for the port

From earlier ports built with OXDK's Xbox 360 tools:

- Paths: backslashes only, and device names longer than a letter (`game:`). A forward slash fails silently on writes, and `path[1] == ':'` checks miss the device.
- `game:` is writable when launched from Aurora; `Hdd:` and `Hdd1:` may not be mounted.
- Exit with `XLaunchNewImage("", 0)`. Tearing Direct3D or sound down mid-present can hang the console.
- OXDK's patched clang returned 64-bit values in a register pair where the SDK uses one register, and saved r14-r31 as 32-bit words. Current OXDK matches the SDK for both, and for structures of up to 8 bytes and `char`/`short` arguments; a structure over 8 bytes passed by value to the SDK still is not (OXDK's `tools/abitest/sdkguard.py` lists any). The build still passes `-D_USE_32BIT_TIME_T=1`; dropping it is a change of its own.
- Variadic doubles format as garbage: `%f` through the SDK's `printf` family is broken. The game's debug and HUD text use it widely.
- `_byteswap_ushort`, `_ulong` and `_uint64` are declared by the SDK and defined nowhere: the port provides them as functions (not macros).
- No C++ exceptions, no VMX128 (XNA math is the scalar fallback), no `vsnprintf` (`_vsnprintf`).
- Direct3D 9 on Xenos has no fixed function and no `UpdateTexture`; textures are tiled (linear uploads use the `D3DFMT_LIN_*` formats). Shaders are compiled offline with the SDK's `fxc` under Wine (`/Zpr`, `row_major`).
- The XEX's DOS header: Xenia refuses an image without the header Microsoft's linker writes. OXDK's cxex writes it (older OXDKs wrote only `MZ`; the build asks for a current one).
- The SDK's `.XBMOVIE$` sections hold variables its libraries write (XAudio2 sets one when it makes its mastering voice). Microsoft's linker puts them in a writable section, and so does OXDK's `title.ld` (older ones put them in the read-only data).
- Bitfields: the console units build with `-mms-bitfields`, so the SDK's structures with mixed-type bitfields have the SDK's layout. The SDK's `#pragma bitfield_order` is still ignored.
- Big-endian: every binary loader byte-swaps after its reads, and unaligned `*(int *)` reads fault; use memcpy readers. Pointer and integer type mismatches are real bugs here: don't silence them.

## Compile census

The game units the original Xbox build compiles (478: `source/`, `port/linux/game`'s shared netcode, `port/xbox/game`, `d3d_intimacy.cpp`), compiled for Xenon with the patched clang, no link, against the Xbox build's own declarations (`port/include/xdk` and the original Xbox SDK's C runtime headers, `_WIN32` defined):

| Configuration | Compiles |
|---|---|
| as the Xbox build (`HALO_XBOX_CONSOLE`) | 102 of 478: `fast_ftol`'s x86 `__asm` in `cseries.h` stops 366 |
| the same, `fast_ftol`'s asm gated on `_M_IX86` | 461 |
| the native builds' code paths (no `HALO_XBOX_CONSOLE`) | **465** |

What fails without `HALO_XBOX_CONSOLE`: 10 libtiff units (K&R prototypes for an unknown platform, as on the Wii U; tools only), `real_math.c` (x87 `CW_DEFAULT`), `shell_xbox.c` (SEH `__try`), `transport_endpoint_set_winsock.c` (the prefix must define `FD_SETSIZE` first). With `HALO_XBOX_CONSOLE`, add x86 `__asm` in `profile.c`, `stack_walk_windows.c`, `decals.c`, `hud_draw.c` (`naked`) and `bink_playback.c`.

Compiling is the easy part: byte order and alignment show up at run time, not here. Warnings worth a look on this target: 165 implicit declarations (`snprintf`, `vsnprintf`, `debug_malloc`), and a handful of pointer mismatches, one a real big-endian bug (`ui_widget_event_handler_functions.c` passes a `word *` as `long *`).
