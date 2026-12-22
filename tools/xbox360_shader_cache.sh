#!/bin/bash
# The shader cache that ships with the Xbox 360 build (port/xbox360/shaders),
# made in Xenia: Xenia runs the console's own code, D3DX's shader compiler
# with it, so a shader compiled there is the file the console would have
# written. This runs the shader cache's generator through every map on a
# Linux box (tools/xenia_smoke_remote.sh, one run a map and a setting) and
# keeps what the console compiled: the GL layer's compiled shaders
# (game:\shaders, one file each, x360_shader_cache.c) and the game's own
# list of the shaders it drew with (shader_cache.bin, which the game makes
# at start-up), and writes the pack's GLSL index for them (glsl_index.txt,
# port/xbox360/tests/shader_cache_test --index). The build ships them as the shader pack
# (tools/xbox360_shader_pack.py, shader_pack.bin) and the list: the console
# reads the pack once as it starts and makes every listed shader before the
# first frame, instead of a compile in the middle of a draw (about 230 ms
# each on the console).
#
#   configure.py ... --x360-shader-cache-build && ninja xbox360
#   tools/xbox360_shader_cache.sh --host linux-box --xenia PATH --maps-root SCRIPT
#
# The generator is the build with the game's shader prep kept in
# (--x360-shader-cache-build; never a build to ship). Each run boots to the
# menu (the menus' shaders), then loads its map, where
# debug.draw_every_shader draws the map's first frame through every shader
# its tags hold, in every fog (the game's render_enumerate.c), and
# display.prepare_shaders makes the shader keys the desktop builds recorded
# for the stock maps (the game's port/assets/shaders/stock.keys); then
# debug.test_input's bot plays for --seconds (walks, turns, shoots, throws
# grenades) for the HUD and the effects of play. A setting that changes the
# shaders themselves runs as a variant (--variants): per-pixel lighting on,
# as a player can set it. Split screen needs no runs of its own: a view's
# size and place are shader constants, not shader text.
#
# --host, --xenia, --maps-root as xenia_smoke_remote.sh (or $XENIA_SMOKE_HOST,
#             $XENIA_SMOKE_XENIA, $XENIA_SMOKE_MAPS_ROOT)
# --xex       the generator's XEX (default build/xbox360/default.xex)
# --out       where the cache goes (default port/xbox360/shaders): the
#             compiled shaders and shader_cache.bin, replaced whole
# --logs      where each run's logs go (default build/xbox360/shader-cache-runs),
#             with coverage.txt: each run's new shaders, and each pass's
# --maps      the maps to run, space-separated (default: every multiplayer
#             and campaign map)
# --variants  the settings to run each map with (default "default per_pixel")
# --seconds   how long the bot plays a map once it is loaded (default 60)
# --jobs      runs side by side on the host (default 2); each chain of runs
#             keeps its own cache, and the chains are joined after each pass
# --passes    the most passes over the maps (default 2): another pass runs
#             only while the last one found new shaders
# --plain     runs without the bot, "map:seconds" space-separated (default
#             "a10:2700"): the cutscenes the bot walks past or skips, played
#             through for their shaders (a10's cryo bay: two shaders no other
#             run drew, warthog-360 #133). Each goes in the first pass, before
#             the maps
#
# --add       keep the cache that is in --out and add to it (a run that was
#             left out before, or stopped): without it --out is made anew
#
# --stamp-only  write --out's game_translators.txt alone and stop: each of
#             the game's shader translators with its stamp (tools/
#             xbox360_shader_pack.py stamp), the text the pack was made
#             from. port/xbox360/tests/run.sh fails when the game's differ.
#             Use it when a game change touched a translator but a map run
#             in Xenia with the pack compiles nothing (the text is the same)
#
# Every shader the runs ask for must compile: one the console's compiler
# refuses ("gl: a ... shader did not compile", its HLSL kept in the run's
# glsl folder) is a shader the console never draws, so the script fails
# (after the pack is made, for the logs). x360_glsl.c is where such a shader
# is fixed, and tests/shader_cache_test.c checks the list for the integer
# operations the compiler has no instructions for.
#
# A run is Xenia on a software GPU: a few minutes a map. Run it in the
# background and check --logs/coverage.txt. The cache is keyed by the HLSL
# text and x360_shader_cache.c's CACHE_VERSION (the XDK in it): a file the
# build's shaders no longer match is never read, so a cache made for one
# build is safe with another, only less complete. Make it again when the
# shader translators (the game's nv2a_*.c, x360_glsl.c) or the XDK change.
# A console compiles whatever is missing, as before, and its port.txt names
# each one ("gl: compiled ... (not in the shader pack)"). Each run is given
# the chain's shaders so far as a pack, as the console gets them, and its
# new ones are collected from the game:\shaders folder the console keeps
# them in.
set -euo pipefail

cd "$(dirname "$0")/.."
host=${XENIA_SMOKE_HOST:-}
xenia=${XENIA_SMOKE_XENIA:-}
maps_root=${XENIA_SMOKE_MAPS_ROOT:-}
xex=build/xbox360/default.xex
out=port/xbox360/shaders
logs=build/xbox360/shader-cache-runs
seconds=60
jobs=2
passes=2
variants="default per_pixel"
plain="a10:2700"
add=0
stamp_only=0
campaign="a10 a30 a50 b30 b40 c10 c20 c40 d20 d40"
multiplayer="beavercreek bloodgulch boardingaction carousel chillout damnation hangemhigh longest prisoner putput ratrace sidewinder wizard"
maps="$multiplayer $campaign"

while [ $# -gt 0 ]; do
	case "$1" in
		--host) host=$2; shift 2 ;;
		--xenia) xenia=$2; shift 2 ;;
		--maps-root) maps_root=$2; shift 2 ;;
		--xex) xex=$2; shift 2 ;;
		--out) out=$2; shift 2 ;;
		--logs) logs=$2; shift 2 ;;
		--maps) maps=$2; shift 2 ;;
		--variants) variants=$2; shift 2 ;;
		--seconds) seconds=$2; shift 2 ;;
		--jobs) jobs=$2; shift 2 ;;
		--passes) passes=$2; shift 2 ;;
		--plain) plain=$2; shift 2 ;;
		--add) add=1; shift ;;
		--stamp-only) stamp_only=1; shift ;;
		*) echo "$0: unknown argument $1" >&2; exit 2 ;;
	esac
done
# the game's shader translators, whose GLSL the pack is keyed by, with
# their stamps now (tools/xbox360_shader_pack.py stamp): the pack is this
# text's (port/xbox360/tests/run.sh checks it)
write_stamps() {
	mkdir -p "$out"
	{
		echo "# the game's shader translators the pack was made from: stamp, path in the game"
		for file in port/linux/src/nv2a_vsh.c port/linux/src/nv2a_psh.c port/linux/src/nv2a_pixel_key.h \
			port/linux/src/plasma_model_shader.c; do
			echo "$(python3 tools/xbox360_shader_pack.py stamp "chupathingyce/$file") $file"
		done
	} > "$out/game_translators.txt"
}
if [ "$stamp_only" = 1 ]; then
	write_stamps
	exit 0
fi
if [ -z "$host" ] || [ -z "$xenia" ] || [ -z "$maps_root" ]; then
	echo "usage: $0 --host HOST --xenia PATH --maps-root SCRIPT [--xex FILE] [--out DIR] [--logs DIR]" \
		"[--maps 'a10 bloodgulch'] [--variants 'default per_pixel'] [--seconds N] [--jobs N] [--passes N]" \
		"[--plain 'a10:2700']" >&2
	exit 2
fi
if [ ! -f "$xex" ]; then
	echo "$0: no $xex (configure.py ... --x360-shader-cache-build, then ninja xbox360)" >&2
	exit 2
fi

# a variant's [display] settings, after the generator's own
variant_settings() {
	case "$1" in
		default|plain) ;;
		per_pixel) printf 'per_pixel_lighting = true\n' ;;
		*) echo "$0: unknown variant $1" >&2; return 2 ;;
	esac
}
for variant in $variants; do
	variant_settings "$variant" > /dev/null
done
map_path() {
	case " $campaign " in
		*" $1 "*) echo "levels\\$1\\$1" ;;
		*) echo "levels\\test\\$1\\$1" ;;
	esac
}
shader_count() {
	if [ -d "$1" ]; then
		find "$1" -maxdepth 1 \( -name '*.vsh' -o -name '*.psh' \) | wc -l | tr -d ' '
	else
		echo 0
	fi
}
# lines of a log that match (0 for none, or no log)
lines() {
	local count
	count=$(grep -h -c -e "$1" "$2" 2> /dev/null) || true
	echo "${count:-0}"
}

rm -rf "$logs"
mkdir -p "$logs"
coverage="$logs/coverage.txt"
: > "$coverage"

# one chain: its runs one after another, each boot given the chain's cache
# so far (its folder and its list), so a chain compiles each shader once
# (the chain's number, then its "map:variant" runs, "map:plain:seconds" for
# a run without the bot)
chain() {
	local number=$1 cache="$logs/chain$1" run map variant status made drawn note refused run_seconds
	local put=()
	shift
	for item in "$@"; do
		map=${item%%:*}
		variant=${item#*:}
		run_seconds=$seconds
		if [ "${variant%%:*}" = plain ]; then
			run_seconds=${variant#plain:}
			variant=plain
		fi
		run="$logs/pass$pass/$map-$variant"
		rm -rf "$run.put"
		mkdir -p "$run.put"
		{
			printf '[display]\nprepare_shaders = true\n'
			variant_settings "$variant"
			printf '[debug]\ndraw_every_shader = true\n'
			if [ "$variant" != plain ]; then
				printf 'test_input = "bot:%d"\n' "$((pass * 10 + number))"
			fi
		} > "$run.put/config.toml"
		python3 tools/xbox360_shader_pack.py pack "$cache/shaders" "$run.put/shader_pack.bin" > /dev/null
		put=(--put "$run.put/config.toml" --put "$run.put/shader_pack.bin")
		if [ -f "$cache/shader_cache.bin" ]; then
			cp "$cache/shader_cache.bin" "$run.put/shader_cache.bin"
			put+=(--put "$run.put/shader_cache.bin")
		fi
		status=0
		tools/xenia_smoke_remote.sh --host "$host" --xenia "$xenia" --maps-root "$maps_root" --xex "$xex" \
			--logs "$run" --map "$(map_path "$map")" --seconds "$run_seconds" --shots-every 0 --timeout 2400 \
			"${put[@]}" > "$run.out" 2>&1 || status=$?
		rm -rf "$run.put"
		made=0
		refused=0
		for phase in menu map; do
			if [ -d "$run/$phase/shaders" ]; then
				cp "$run/$phase/shaders"/*.vsh "$run/$phase/shaders"/*.psh "$cache/shaders/" 2> /dev/null || true
			fi
			if [ -f "$run/$phase/shader_cache.bin" ]; then
				cp "$run/$phase/shader_cache.bin" "$cache/shader_cache.bin"
			fi
			made=$((made + $(lines "(not in the shader pack)" "$run/$phase/port.txt")))
			refused=$((refused + $(lines "shader did not compile" "$run/$phase/port.txt")))
		done
		note=
		drawn=$(lines "drawn through every shader" "$run/map/port.txt")
		if [ "$drawn" = 0 ]; then
			note="$note; not drawn through every shader (not a --x360-shader-cache-build XEX, or the map never loaded)"
		fi
		# (a shader D3DX refuses is the translator's to fix, and is no file
		# to ship; the run's other shaders count, and the script fails at
		# the end)
		if [ "$refused" != 0 ]; then
			note="$note; $refused did not compile (their HLSL in $run/*/glsl)"
		fi
		if [ "$status" != 0 ]; then
			note="$note; $(grep -h "FAIL" "$run/summary.txt" 2> /dev/null | tr '\n' ' ' | cut -c1-200)"
		fi
		printf 'pass %d  %-15s %-10s %4d compiled, chain %d now %d%s\n' "$pass" "$map" "$variant" "$made" \
			"$number" "$(shader_count "$cache/shaders")" "$note" >> "$coverage"
	done
}

before_all=$(shader_count "$out")
if [ "$add" = 0 ]; then
	rm -rf "$out"
fi
mkdir -p "$out"
items=()
for map in $maps; do
	for variant in $variants; do
		items+=("$map:$variant")
	done
done
# (the long runs first, beside the others)
first_items=()
for run in $plain; do
	first_items+=("${run%%:*}:plain:${run#*:}")
done
first_items+=("${items[@]}")
pass=1
while [ "$pass" -le "$passes" ]; do
	before=$(shader_count "$out")
	mkdir -p "$logs/pass$pass"
	# (the runs dealt to the chains in turn; every chain starts from the
	# cache so far)
	pids=()
	pass_items=("${items[@]}")
	if [ "$pass" = 1 ]; then
		pass_items=("${first_items[@]}")
	fi
	for ((number = 1; number <= jobs; number++)); do
		chain_items=()
		for ((index = number - 1; index < ${#pass_items[@]}; index += jobs)); do
			chain_items+=("${pass_items[$index]}")
		done
		[ ${#chain_items[@]} -gt 0 ] || continue
		rm -rf "$logs/chain$number"
		mkdir -p "$logs/chain$number/shaders"
		cp "$out"/*.vsh "$out"/*.psh "$logs/chain$number/shaders/" 2> /dev/null || true
		if [ -f "$out/shader_cache.bin" ]; then
			cp "$out/shader_cache.bin" "$logs/chain$number/shader_cache.bin"
		fi
		chain "$number" "${chain_items[@]}" &
		pids+=($!)
		# (the boots apart, so the chains don't copy to the host at once)
		sleep 20
	done
	for pid in "${pids[@]}"; do
		wait "$pid"
	done
	lists=()
	for ((number = 1; number <= jobs; number++)); do
		cp "$logs/chain$number/shaders"/*.vsh "$logs/chain$number/shaders"/*.psh "$out/" 2> /dev/null || true
		if [ -f "$logs/chain$number/shader_cache.bin" ]; then
			lists+=("$logs/chain$number/shader_cache.bin")
		fi
	done
	if [ ${#lists[@]} -gt 0 ]; then
		python3 tools/xbox360_shader_list.py merge "$out/shader_cache.bin" "${lists[@]}" > /dev/null
	fi
	after=$(shader_count "$out")
	echo "pass $pass: $((after - before)) new shaders, $after in all" | tee -a "$coverage"
	if [ "$after" = "$before" ]; then
		break
	fi
	pass=$((pass + 1))
done

# the last boot: the list made whole at start-up (a shader the game listed
# as a run ended, made for a loading screen and not drawn yet, is compiled
# there), then the files no shader in the list names left out, and the
# host's check that every shader in the list has its file (port/xbox360/
# tests/shader_cache_test.c, with the XDK the runs give in their port.txt)
run="$logs/last"
rm -rf "$run.put"
mkdir -p "$run.put"
python3 tools/xbox360_shader_pack.py pack "$out" "$run.put/shader_pack.bin" > /dev/null
cp "$out/shader_cache.bin" "$run.put/shader_cache.bin"
printf '[display]\nprepare_shaders = false\n' > "$run.put/config.toml"
tools/xenia_smoke_remote.sh --host "$host" --xenia "$xenia" --maps-root "$maps_root" --xex "$xex" --logs "$run" \
	--map "$(map_path bloodgulch)" --seconds 10 --shots-every 0 --timeout 2400 --put "$run.put/config.toml" \
	--put "$run.put/shader_pack.bin" --put "$run.put/shader_cache.bin" > "$run.out" 2>&1 || true
rm -rf "$run.put"
for phase in menu map; do
	cp "$run/$phase/shaders"/*.vsh "$run/$phase/shaders"/*.psh "$out/" 2> /dev/null || true
done
echo "last boot: $(lines "(not in the shader pack)" "$run/menu/port.txt") compiled at start-up" | tee -a "$coverage"
xdk=$(grep -h -o "gl: shader cache version: .* xdk [0-9]*" "$run/menu/port.txt" | head -1 | sed 's/.* xdk //')
if [ -z "$xdk" ]; then
	echo "$0: no XDK in $run/menu/port.txt (\"gl: shader cache version\")" >&2
	exit 1
fi
mkdir -p build/xbox360-tests
${CC:-cc} -std=c99 -O1 -D_XDK_VER="$xdk" -Iport/xbox360/src port/xbox360/tests/shader_cache_test.c \
	port/xbox360/src/x360_glsl.c -o build/xbox360-tests/shader_cache_test
build/xbox360-tests/shader_cache_test --names "$out" | sort -u > "$logs/listed.txt"
left_out=0
for file in "$out"/*.vsh "$out"/*.psh; do
	[ -f "$file" ] || continue
	if ! grep -q -x -F "$(basename "$file")" "$logs/listed.txt"; then
		rm "$file"
		left_out=$((left_out + 1))
	fi
done
echo "left out $left_out files no shader in the list names (XDK $xdk)" | tee -a "$coverage"
write_stamps
# the GLSL index the pack carries: which compiled shader each text in the
# list translates to, for this translator and XDK, so the console finds its
# shaders at start-up without translating them
build/xbox360-tests/shader_cache_test --index "$out" > "$out/glsl_index.txt"
python3 tools/xbox360_shader_pack.py pack "$out" build/xbox360-tests/shader_pack.bin | tee -a "$coverage"
build/xbox360-tests/shader_cache_test "$out" build/xbox360-tests/shader_pack.bin 2>&1 | tail -3 | tee -a "$coverage"
echo "shader cache in $out: $(ls "$out" | grep -c '\.vsh$') vertex and $(ls "$out" | grep -c '\.psh$') pixel" \
	"shaders (was $before_all), $(du -sk "$out" | cut -f1) KB$(
	[ -f "$out/shader_cache.bin" ] && echo "; shader_cache.bin: $(python3 tools/xbox360_shader_list.py count "$out/shader_cache.bin")")" |
	tee -a "$coverage"
if grep -q "did not compile" "$coverage"; then
	echo "some shaders did not compile, and the console would never draw them: see $coverage" \
		"(their HLSL in each run's glsl folder; fix them in port/xbox360/src/x360_glsl.c)" >&2
	exit 1
fi
if grep -q "not drawn\|FAIL" "$coverage"; then
	echo "some runs did not finish: see $coverage" >&2
	exit 1
fi
