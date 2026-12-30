#!/bin/sh
# The Xbox 360 port's checks on the host, under AddressSanitizer and
# UndefinedBehaviorSanitizer where the compiler has them:
#
#   port/xbox360/tests/run.sh    which hosts the console joins (a Delta host
#                                by its wire and range, whatever OpenCE
#                                number it announces), and that the build
#                                and the game take the Delta path,
#                                that the GL layer has every function the
#                                game's renderer loads, and that every
#                                render target the game draws into gets
#                                EDRAM (edram_test.c), and that the shader
#                                cache that ships with the build has a file
#                                for every shader in its list, and the
#                                shader pack made of them an entry for each
#                                (shader_cache_test.c), and that the
#                                translator's stamp is x360_glsl.c's and
#                                the pack's GLSL index this translator's,
#                                and that the game's shader translators are
#                                the ones the pack was made from,
#                                and that display.gamma's table is right
#                                (gamma_table_test.c), and that a map's
#                                swapped copy is used only for its own map,
#                                part and swap version, and whole
#                                (map_swap_cache_test.c)
#
# CC picks the compiler (default: cc). The binaries go to build/xbox360-tests.
# Run from this repository, with the game in chupathingyce/ (git submodule
# update --init; GAME names another checkout of it).
set -e
cd "$(dirname "$0")/../../.."
G=${GAME:-chupathingyce}
if [ ! -f "$G/port/linux/src/delta_compat.c" ]; then
	echo "$0: the game is not in $G (git submodule update --init, or GAME=DIR)" >&2
	exit 2
fi
CC=${CC:-cc}
OUT=build/xbox360-tests
mkdir -p "$OUT"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"
echo 'int main(void) { return 0; }' > "$OUT/probe.c"
$CC $SAN "$OUT/probe.c" -o "$OUT/probe" 2>/dev/null || SAN=
# the console's defines (include/halo_xbox360_prefix.h, build.py)
CONSOLE="-DHALO_XBOX360_CONSOLE -DHALO_CONSOLE -DHALO_BIG_ENDIAN -DHALO_CONSOLE_PLAYERS=16 -DHALO_CONSOLE_DELTA"
# which hosts the console joins (delta_compat.c as the console builds it)
$CC -std=c89 -pedantic -Wall -Wextra -Werror $SAN $CONSOLE \
	-I$G/port/linux/src -idirafter $G/port/linux/include port/xbox360/tests/delta_join_test.c \
	$G/port/linux/src/delta_compat.c -o "$OUT/delta_join_test"
"$OUT/delta_join_test"
# the table of the window's memory the GPU reads in place (x360_gpu_reads.c)
$CC -std=c89 -pedantic -Wall -Wextra -Werror $SAN port/xbox360/tests/gpu_reads_test.c \
	port/xbox360/src/x360_gpu_reads.c -o "$OUT/gpu_reads_test"
"$OUT/gpu_reads_test"
# every GL function the game's renderer loads is in the GL layer's table, or
# the game stops at gl_functions_load with a black screen (the game's
# tools/console_gl_check.py; a game from before it has none to run)
if [ -f "$G/tools/console_gl_check.py" ]; then
	python3 "$G/tools/console_gl_check.py" port/xbox360/src/x360_gl.c
else
	echo "$0: the game has no tools/console_gl_check.py yet: the GL table is not checked"
fi
# the build defines HALO_CONSOLE_DELTA, and the game's join check takes the
# Delta wire path on a console
grep -q '"-DHALO_CONSOLE_DELTA"' port/xbox360/build.py || {
	echo "$0: build.py does not build Delta Peer's client (HALO_CONSOLE_DELTA)" >&2
	exit 1
}
grep -q '^#if defined(HALO_GAME_BROWSER) || defined(HALO_CONSOLE_DELTA) || defined(HALO_CONSOLE_ONLINE_GAMES)$' \
	$G/source/networking/network_client_manager.c || {
	echo "$0: the game's join check does not take the Delta wire path on the console" >&2
	exit 1
}
# the console's own units (the list's request among them) get the build's
# players, as the game units do
grep -q '^        players_flag,$' port/xbox360/build.py || {
	echo "$0: build.py does not give the console's units HALO_CONSOLE_PLAYERS" >&2
	exit 1
}
# a build of 32 players (configure.py --console-players 32, the tester
# build) asks the console list for the games of up to 32
path=$(printf '#include "x360_game_list.h"\nGAME_LIST_PATH\n' |
	$CC -E -P -DHALO_CONSOLE_PLAYERS=32 -Iport/xbox360/include - | tail -1)
[ "$path" = '"/v1/console/games?coop=1&packs=1&players=" "32"' ] || {
	echo "$0: a 32-player build asks the list for $path" >&2
	exit 1
}
# the EDRAM allocator (x360_gl.c's struct texture and its EDRAM section,
# with Direct3D stood in for): every target the game draws into gets EDRAM,
# at 1280x720 and with the sharper mirrors' screen-sized secondary target,
# and again after the shadow maps and the 3D view are freed and made anew
SRC=port/xbox360/src/x360_gl.c
{
	grep '^#define EDRAM_TILES ' "$SRC"
	awk '/^struct texture$/{on=1} on{print} on&&/^};/{exit}' "$SRC"
	awk '/^\/\* ---------- EDRAM: a framebuffer attachment.s surface \*\//{on=1} on{print}
		on&&/^static BOOL texture_surface\(/{body=1} body&&/^}/{exit}' "$SRC"
} > "$OUT/edram_under_test.inc"
grep -q '^static BOOL texture_surface(' "$OUT/edram_under_test.inc" || {
	echo "$0: texture_surface is not in $SRC's EDRAM section" >&2
	exit 1
}
$CC -std=c99 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter $SAN -I"$OUT" \
	port/xbox360/tests/edram_test.c -o "$OUT/edram_test"
for screen in 1280x720 1280x720-sharp-mirrors 1280x720-settings; do
	"$OUT/edram_test" $screen
done
# (1920x1080 does not fit: its 3D view and depth alone take 3,264 of the
# 2,048 tiles, so the console draws at 1280x720; shown, not required)
"$OUT/edram_test" 1920x1080 || echo "$0: 1920x1080 does not fit EDRAM (the console draws at 1280x720)"
# display.gamma's table for the final pass (x360_gamma_table.h)
$CC -std=c99 -Wall -Wextra -Werror $SAN -Iport/xbox360/src port/xbox360/tests/gamma_table_test.c -lm \
	-o "$OUT/gamma_table_test"
"$OUT/gamma_table_test"
# the maps' swapped copies (x360_map_swap_cache.c, over the few console
# calls it makes, in a folder of the test's own): a copy is read back whole,
# and never used for another map, part or swap version, nor when damaged
if [ -f "$G/port/console/include/map_swap_cache.h" ]; then
	$CC -std=gnu99 -Wall -Wextra -Werror $SAN -DX360_MAP_SWAP_CACHE_HOST -Iport/xbox360/tests \
		-I$G/port/console/include port/xbox360/tests/map_swap_cache_test.c port/xbox360/src/x360_map_swap_cache.c \
		-o "$OUT/map_swap_cache_test"
	"$OUT/map_swap_cache_test" > "$OUT/map_swap_cache_test.txt" || {
		cat "$OUT/map_swap_cache_test.txt"
		exit 1
	}
else
	echo "$0: the game has no map_swap_cache.h yet: the maps' swapped copies are not checked"
fi
# the shader cache that ships with the build: every shader in its list has
# its compiled file, named as the console names it (shader_cache_test.c).
# XDK_VER is the XDK the cache was made with (its runs' port.txt: "gl: shader
# cache version: ... xdk N")
XDK_VER=${XDK_VER:-21256}
$CC -std=c99 -Wall -Wextra -Werror $SAN -D_XDK_VER=$XDK_VER -Iport/xbox360/src \
	port/xbox360/tests/shader_cache_test.c port/xbox360/src/x360_glsl.c -o "$OUT/shader_cache_test"
# the translator's stamp (X360_GLSL_TRANSLATOR, x360_shader_key.h) is
# x360_glsl.c's hash: a change to the translator changes the stamp, so a
# shader pack whose GLSL index another translator made is never used by
# its GLSL (the console would take shaders translated another way)
stamp=$(python3 tools/xbox360_shader_pack.py stamp port/xbox360/src/x360_glsl.c)
grep -q "^#define X360_GLSL_TRANSLATOR \"$stamp\"\$" port/xbox360/src/x360_shader_key.h || {
	echo "$0: x360_glsl.c changed: set X360_GLSL_TRANSLATOR in port/xbox360/src/x360_shader_key.h to" \
		"\"$stamp\", then make the GLSL index again ($OUT/shader_cache_test --index port/xbox360/shaders >" \
		"port/xbox360/shaders/glsl_index.txt)" >&2
	exit 1
}
# the pack was made from this game's shader text. The game's translators
# write the GLSL the pack is keyed by, so a game whose translators changed
# since the pack was made may write other text, and the console then finds
# no shader in the pack and compiles each one at its first draw (a freeze of
# about a quarter of a second each). port/xbox360/shaders/game_translators.txt
# has each translator's stamp from when the pack was made
# (tools/xbox360_shader_cache.sh writes it)
while read -r recorded file; do
	case $recorded in ''|'#'*) continue ;; esac
	now=$(python3 tools/xbox360_shader_pack.py stamp "$G/$file")
	[ "$now" = "$recorded" ] || {
		echo "$0: the game's $file changed since the shader pack was made ($recorded then, $now now)." \
			"Run a map in Xenia with the pack (tools/xenia_smoke.sh) and count \"(not in the shader pack)\"" \
			"in its port.txt: if there is none, the text is the same, and" \
			"tools/xbox360_shader_cache.sh --stamp-only writes the new stamps; otherwise make the pack again" >&2
		exit 1
	}
done < port/xbox360/shaders/game_translators.txt
"$OUT/shader_cache_test" port/xbox360/shaders
# the GLSL index the pack carries is this translator's (shader_cache_test
# --index makes it)
"$OUT/shader_cache_test" --index port/xbox360/shaders > "$OUT/glsl_index.txt"
cmp -s "$OUT/glsl_index.txt" port/xbox360/shaders/glsl_index.txt || {
	diff port/xbox360/shaders/glsl_index.txt "$OUT/glsl_index.txt" | head -10 >&2 || true
	echo "$0: port/xbox360/shaders/glsl_index.txt is not this translator's: make it again" \
		"($OUT/shader_cache_test --index port/xbox360/shaders > port/xbox360/shaders/glsl_index.txt)" >&2
	exit 1
}
# and in the shader pack the build ships (tools/xbox360_shader_pack.py, as
# tools/xbox360_package.py makes it), found as the console finds it, by its
# HLSL and by its GLSL
python3 tools/xbox360_shader_pack.py pack port/xbox360/shaders "$OUT/shader_pack.bin"
"$OUT/shader_cache_test" port/xbox360/shaders "$OUT/shader_pack.bin"
# Link Profile asks the site over HTTPS, on a thread whose stack has room
# for the TLS session (x360_console_link.c)
grep -q '^	link_https_request,$' port/xbox360/src/x360_console_link.c &&
	grep -q '^#define LINK_STACK (64 \* 1024 + CONSOLE_HTTPS_STACK_SIZE)$' port/xbox360/src/x360_console_link.c || {
	echo "$0: Link Profile does not ask over HTTPS, or its thread has no room for it" >&2
	exit 1
}
# a list server whose key or name is refused over HTTPS ends the fetch: the
# plain list is not asked (x360_online.c, game_list_parse.c)
$CC -Wall -Wextra -Werror $SAN -Iport/xbox360/include port/xbox360/tests/list_check_test.c \
	port/xbox360/src/game_list_parse.c -o "$OUT/list_check_test"
"$OUT/list_check_test"
grep -q 'game_list_after_https(1)' port/xbox360/src/x360_online.c && ! grep -q 'plain HTTP for the rest' port/xbox360/src/x360_online.c || {
	echo "$0: a list server refused over HTTPS must end the fetch" >&2
	exit 1
}
# a socket bound for 127.0.0.1 takes only the game's own datagrams: the
# console's address and one of the game's ports (x360_local_source.c, asked
# by x360_net.c's posix_socket_recvfrom)
$CC -std=c89 -pedantic -Wall -Wextra -Werror $SAN port/xbox360/tests/local_source_test.c \
	port/xbox360/src/x360_local_source.c -o "$OUT/local_source_test"
"$OUT/local_source_test"
grep -q 'own_datagram(&from)' port/xbox360/src/x360_net.c || {
	echo "$0: x360_net.c does not check where a datagram for 127.0.0.1 came from" >&2
	exit 1
}
echo "$0: ok"
