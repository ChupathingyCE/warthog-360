#!/bin/bash
# A smoke test of an Xbox 360 build in Xenia Canary (Linux): boot to the
# main menu, then boot again straight into a map, run it for a while, and
# keep the logs.
#
#   tools/xenia_smoke.sh --xenia /path/to/xenia_canary --xex build/xbox360/default.xex --out smoke
#
# --xenia     xenia_canary from https://github.com/xenia-canary/xenia-canary-releases
#             (the Linux build). Its settings, content and cache go under
#             --out, never to the Xenia you play with.
# --xex       the build's default.xex
# --out       where the logs go (one folder a phase), and the scratch data
# --maps-root the script that makes a data root of links to your own maps
#             (default $HALO_DATA_ROOT_SCRIPT); the maps are linked,
#             never copied, and never written
# --map       the map the second boot loads (default
#             levels\test\bloodgulch\bloodgulch)
# --seconds   how long the map runs once it is loaded (default 60)
# --menu-seconds how long the menu runs once its music starts (default 10)
# --xenia-arg an option for Xenia, given more than once for more
#             (--readback_resolve=full lets the game read back the pictures
#             its GPU resolves, for console.picture_frame's pictures)
# --timeout   the longest a phase may take to reach its mark (default 1800)
# --display   an X display to run on; without one, the test starts its own
#             Xvfb (Xenia needs a window, and Vulkan: a GPU's, or Mesa's
#             llvmpipe on the CPU, which is slow but enough)
# --put       a file or folder put in the game's folder before each boot
#             (config.toml for settings, gl.txt for a developer-tools
#             build's switches, a shaders folder); may be given more than
#             once. Pictures the game writes there
#             (*.raw) are kept with the phase's logs
# --init-line a line for init.txt before the map's map_name (a script
#             command: "set player_spawn_count 4" for split screen, or
#             "later debug_camera_load" in a developer-tools build); may
#             be given more than once
# --map-again boot into the map a second time, in the same game folder
#             (a phase of its own, map-again): what the first boot left on
#             the drive (game:\cache: console.map_swap_cache's copies) is
#             still there
# --second-menu the second boot goes to the menus again instead of a map,
#             in the same game folder (a phase of its own, menu2, held for
#             --seconds): what the first boot saved is there to be loaded.
#             A config2.toml among the --put files is its config.toml, so
#             the two boots can press different buttons
#             (debug.test_input's "menu:" list). Each phase's files.txt
#             lists what the game folder held when it ended
# --shots-every a screenshot of the display every N seconds while a phase
#             runs, and one more at its end, in the phase's shots folder
#             (default 15; 0 for none). Needs ImageMagick's import
#
# The first boot passes when the game starts the main menu's music; the
# second when the map has loaded and the game has run it for --seconds
# without a halt. Either fails on a halt (the game's EXCEPTION halt, or
# the port's "x360: halted"), on Xenia
# leaving, or on the time running out. A phase that got there still fails
# when a shader did not compile ("gl: a ... shader did not compile", or
# the native renderer's), or when the game reported no frames drawn (its
# "x360: frame (...): N fps" lines, every 10 s; the map's must come after
# its scripts are read). Each phase's result.txt has the reasons, and
# summary.txt in --out has both phases on a line each.
#
# The second boot loads its map with the game's own d:\init.txt in the
# test's game folder. The XEX runs as it was built: ninja xbox360 gives it
# the DOS header Microsoft's linker writes (OXDK's cxex), which Xenia
# checks, and the test stops early on one without it.
# Xenia writes in the game's folder only with --allow_game_relative_writes,
# which the test gives it (the game keeps its settings and logs there).
#
# A pass here is a pass in Xenia, not on an Xbox 360.
set -euo pipefail

xenia=
xex=
out=
maps_root=${HALO_DATA_ROOT_SCRIPT:-}
map='levels\test\bloodgulch\bloodgulch'
seconds=60
menu_seconds=10
timeout=1800
display=${DISPLAY:-}
shots_every=15
puts=()
init_lines=
xenia_args=()
map_again=0
second_menu=0

while [ $# -gt 0 ]; do
	case "$1" in
		--xenia) xenia=$2; shift 2 ;;
		--xex) xex=$2; shift 2 ;;
		--out) out=$2; shift 2 ;;
		--maps-root) maps_root=$2; shift 2 ;;
		--map) map=$2; shift 2 ;;
		--init-line) init_lines+="$2"$'\r\n'; shift 2 ;;
		--seconds) seconds=$2; shift 2 ;;
		--menu-seconds) menu_seconds=$2; shift 2 ;;
		--timeout) timeout=$2; shift 2 ;;
		--display) display=$2; shift 2 ;;
		--put) puts+=("$2"); shift 2 ;;
		--xenia-arg) xenia_args+=("$2"); shift 2 ;;
		--shots-every) shots_every=$2; shift 2 ;;
		--map-again) map_again=1; shift ;;
		--second-menu) second_menu=1; shift ;;
		*) echo "$0: unknown argument $1" >&2; exit 2 ;;
	esac
done
if [ -z "$xenia" ] || [ -z "$xex" ] || [ -z "$out" ]; then
	echo "usage: $0 --xenia PATH --xex FILE --out DIR [--maps-root SCRIPT] [--map NAME] [--seconds N] [--timeout N] [--display :N]" >&2
	exit 2
fi
if [ ! -x "$xenia" ]; then
	echo "$0: no Xenia at $xenia" >&2
	exit 2
fi
if [ ! -f "$xex" ]; then
	echo "$0: no $xex" >&2
	exit 2
fi
if [ ! -x "$maps_root" ]; then
	echo "$0: no data root script at '$maps_root' (--maps-root or HALO_DATA_ROOT_SCRIPT)" >&2
	exit 2
fi
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
if [ "$shots_every" != 0 ] && ! command -v import > /dev/null; then
	echo "$0: no ImageMagick import for the screenshots; taking none" >&2
	shots_every=0
fi
if [ -e "$out/game" ] && [ ! -f "$out/.xenia-smoke" ]; then
	echo "$0: $out has a game folder that is not this test's (no .xenia-smoke)" >&2
	exit 2
fi
touch "$out/.xenia-smoke"

xvfb_pid=
xenia_pid=
# (Xenia keeps its guest memory and code in /dev/shm, and leaves them there
# when it is killed: hundreds of MB a run, until /dev/shm is full and the
# next Xenia stops while it starts. The ones that were not there before the
# test are removed.)
shm_before=$(ls /dev/shm 2> /dev/null | grep '^xenia_' || true)
stop_xenia() {
	local file
	if [ -n "$xenia_pid" ] && kill -0 "$xenia_pid" 2> /dev/null; then
		kill "$xenia_pid" 2> /dev/null || true
		for _ in 1 2 3 4 5 6 7 8 9 10; do
			kill -0 "$xenia_pid" 2> /dev/null || break
			sleep 1
		done
		kill -9 "$xenia_pid" 2> /dev/null || true
		wait "$xenia_pid" 2> /dev/null || true
	fi
	xenia_pid=
	for file in /dev/shm/xenia_*; do
		if [ -f "$file" ] && ! printf '%s\n' "$shm_before" | grep -q -x -F -- "${file##*/}"; then
			rm -f "$file"
		fi
	done
}
finish() {
	stop_xenia
	if [ -n "$xvfb_pid" ]; then
		kill "$xvfb_pid" 2> /dev/null || true
	fi
}
trap finish EXIT
if [ -z "$display" ]; then
	command -v Xvfb > /dev/null || { echo "$0: no DISPLAY and no Xvfb" >&2; exit 2; }
	number=190
	while [ -e "/tmp/.X$number-lock" ]; do number=$((number + 1)); done
	display=":$number"
	Xvfb "$display" -screen 0 1280x720x24 -nolisten tcp > /dev/null 2>&1 &
	xvfb_pid=$!
	sleep 2
fi

# Xenia's Linux build opens a file asked for with GENERIC_READ |
# GENERIC_WRITE as O_WRONLY (FileHandle::OpenExisting in
# base/filesystem_posix.cc, at least to 02d2cb5), so every read of a file
# the game opened to read and write fails, and Xenia reports it as the end
# of the file. The game's cache files are opened that way, as on the Xbox,
# so no map loaded ("the map 'ui' is in no cache file"). A small library the
# test preloads into Xenia opens such files under the test's folder for
# reading too, as Windows would. It needs a C compiler on the machine; the
# test says so when there is none.
#
# The same library puts right where the game's UDP datagrams go. Xenia's
# XSocket::SendTo (kernel/xsocket.cc, at least to 838850f) copies the
# guest's big-endian address and port into the host's sockaddr_in as numbers,
# so on a little-endian host every datagram goes to the address and port with
# their bytes reversed: a search for 127.77.0.2:5150 goes to 2.0.77.127:7700.
# The library swaps them back, and refuses any datagram for an address off
# this machine (outside 127.0.0.0/8), so a test never sends to the network.
# Two more of Xenia's socket calls are put right for a game that joins
# another: XSocket::Bind turns port 0 (any free port) into 10000, so the
# second socket bound that way fails (the library asks the host for any
# port again), and a non-blocking connect's EINPROGRESS reaches the game as
# error 115, where the console says WSAEWOULDBLOCK (Xenia passes EAGAIN on
# as that, so the library says EAGAIN). And NetDll_select hands the host
# the guest's first argument, which Winsock ignores (the game gives 1), so
# the host looked at its file 0 alone and a connection was never ready: the
# library has the host look at every file the sets can hold. Last, the
# other way: XSocket::RecvFrom hands the guest the sender's port in the
# host's byte order, so every datagram seemed to come from a port no game
# used ("datagram received from unknown address"): the library gives Xenia
# the port with its bytes swapped, which Xenia's copy swaps back.
shim="$out/shim/xenia_rdwr.so"
mkdir -p "$out/shim"
cat > "$out/shim/xenia_rdwr.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>

/* open(): a file under XENIA_RDWR_ROOT opened write-only is opened for
reading too */
static int adjust(const char *path, int flags)
{
	const char *root = getenv("XENIA_RDWR_ROOT");

	if (root && path && (flags & O_ACCMODE) == O_WRONLY && !strncmp(path, root, strlen(root)))
		flags = (flags & ~O_ACCMODE) | O_RDWR;
	return flags;
}

int open(const char *path, int flags, ...)
{
	static int (*real_open)(const char *, int, ...);
	mode_t mode = 0;

	if (flags & (O_CREAT | O_TMPFILE))
	{
		va_list arguments;

		va_start(arguments, flags);
		mode = va_arg(arguments, mode_t);
		va_end(arguments);
	}
	if (!real_open)
		real_open = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open");
	return real_open(path, adjust(path, flags), mode);
}

int open64(const char *path, int flags, ...)
{
	static int (*real_open64)(const char *, int, ...);
	mode_t mode = 0;

	if (flags & (O_CREAT | O_TMPFILE))
	{
		va_list arguments;

		va_start(arguments, flags);
		mode = va_arg(arguments, mode_t);
		va_end(arguments);
	}
	if (!real_open64)
		real_open64 = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open64");
	return real_open64(path, adjust(path, flags), mode);
}

/* sendto(): the address and port Xenia reversed put back; none off this
machine */
ssize_t sendto(int socket, const void *buffer, size_t length, int flags,
	const struct sockaddr *address, socklen_t address_length)
{
	static ssize_t (*real_sendto)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
	struct sockaddr_in to;

	if (!real_sendto)
		real_sendto = (ssize_t (*)(int, const void *, size_t, int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "sendto");
	if (address && address->sa_family == AF_INET && address_length >= sizeof(to))
	{
		memcpy(&to, address, sizeof(to));
		to.sin_addr.s_addr = __builtin_bswap32(to.sin_addr.s_addr);
		to.sin_port = __builtin_bswap16(to.sin_port);
		if ((ntohl(to.sin_addr.s_addr) >> 24) != 127)
		{
			errno = ENETUNREACH;
			return -1;
		}
		return real_sendto(socket, buffer, length, flags, (const struct sockaddr *)&to, sizeof(to));
	}
	return real_sendto(socket, buffer, length, flags, address, address_length);
}

/* bind(): Xenia's 10000 for port 0 back to 0 */
int bind(int socket, const struct sockaddr *address, socklen_t address_length)
{
	static int (*real_bind)(int, const struct sockaddr *, socklen_t);
	struct sockaddr_in at;

	if (!real_bind)
		real_bind = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "bind");
	if (address && address->sa_family == AF_INET && address_length >= sizeof(at) &&
		((const struct sockaddr_in *)address)->sin_port == htons(10000))
	{
		memcpy(&at, address, sizeof(at));
		at.sin_port = 0;
		return real_bind(socket, (const struct sockaddr *)&at, sizeof(at));
	}
	return real_bind(socket, address, address_length);
}

/* connect(): a connection under way is EAGAIN, which Xenia passes on as
WSAEWOULDBLOCK */
int connect(int socket, const struct sockaddr *address, socklen_t address_length)
{
	static int (*real_connect)(int, const struct sockaddr *, socklen_t);
	int result;

	if (!real_connect)
		real_connect = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "connect");
	result = real_connect(socket, address, address_length);
	if (result < 0 && errno == EINPROGRESS)
		errno = EAGAIN;
	return result;
}

/* recvfrom(): the sender's port as Xenia's copy to the guest wants it */
ssize_t recvfrom(int socket, void *buffer, size_t length, int flags, struct sockaddr *address,
	socklen_t *address_length)
{
	static ssize_t (*real_recvfrom)(int, void *, size_t, int, struct sockaddr *, socklen_t *);
	ssize_t result;

	if (!real_recvfrom)
		real_recvfrom = (ssize_t (*)(int, void *, size_t, int, struct sockaddr *, socklen_t *))dlsym(RTLD_NEXT, "recvfrom");
	result = real_recvfrom(socket, buffer, length, flags, address, address_length);
	if (result >= 0 && address && address_length && *address_length >= sizeof(struct sockaddr_in) &&
		address->sa_family == AF_INET)
	{
		struct sockaddr_in *from = (struct sockaddr_in *)address;

		from->sin_port = __builtin_bswap16(from->sin_port);
	}
	return result;
}

/* select(): every file the sets hold, whatever the count given */
int select(int count, fd_set *read, fd_set *write, fd_set *failed, struct timeval *timeout)
{
	static int (*real_select)(int, fd_set *, fd_set *, fd_set *, struct timeval *);

	if (!real_select)
		real_select = (int (*)(int, fd_set *, fd_set *, fd_set *, struct timeval *))dlsym(RTLD_NEXT, "select");
	(void)count;
	return real_select(FD_SETSIZE, read, write, failed, timeout);
}
EOF
if ! cc -shared -fPIC -O2 -o "$shim" "$out/shim/xenia_rdwr.c" -ldl 2> "$out/shim/cc.log"; then
	echo "$0: cannot build the preload library (a C compiler is needed: $out/shim/cc.log); no map will load" >&2
	shim=
fi

# the test's game folder: a copy of the build, and the maps as links, each
# file on its own
game="$out/game"
rm -rf "$game" "$out/xenia"
mkdir -p "$game/maps" "$out/xenia/storage" "$out/xenia/content" "$out/xenia/cache"
python3 -I - "$xex" <<'EOF'
import struct, sys
data = open(sys.argv[1], "rb").read()
if data[:4] != b"XEX2":
    sys.exit("not an XEX2 file")
image = struct.unpack(">I", data[8:12])[0]
if data[image:image + 4] != b"MZ\x90\x00":
    sys.exit("its DOS header is not the one Xenia loads (built with an OXDK older than its DOS stub?)")
EOF
cp "$xex" "$game/default.xex"
data="$out/data"
"$maps_root" "$data" > /dev/null
linked=0
for file in "$data"/maps/*.map; do
	if [ -f "$file" ]; then
		ln -s "$(cd "$(dirname "$file")" && pwd -P)/$(basename "$file")" "$game/maps/$(basename "$file")"
		linked=$((linked + 1))
	fi
done
if [ ! -f "$game/maps/ui.map" ]; then
	echo "$0: no ui.map in $data/maps" >&2
	exit 2
fi
echo "maps: $linked linked from $data/maps"

# the mark in the logs, after the line that must come first when there is one
marked_in() {
	local after=$1 mark=$2
	shift 2
	if [ -z "$after" ]; then
		grep -q -h -F -- "$mark" "$@"
	else
		awk -v after="$after" -v mark="$mark" \
			'index($0, after) { seen = 1 } seen && index($0, mark) { found = 1 } END { exit !found }' "$@"
	fi
}

# the frame rates in the port's frame reports ("x360: frame (GL layer): 9.1
# fps, ..."), one a line: those after the mark's line, or all for no mark
frame_rates_after() {
	local mark=$1 file=$2
	[ -f "$file" ] || return 0
	awk -v mark="$mark" 'mark == "" || index($0, mark) { seen = 1 }
		seen && /x360: frame \(/ && match($0, /: [0-9.]+ fps/) { print substr($0, RSTART + 2, RLENGTH - 6) }' "$file"
}

# a screenshot of the display (a phase's shots folder, the picture's name)
screenshot() {
	[ "$shots_every" != 0 ] || return 0
	mkdir -p "$1"
	import -display "$display" -window root "$1/$2.png" 2> /dev/null || true
}

# a phase: boot, wait for its mark in the game's log, then hold, and keep the
# logs (name, init.txt's text or empty, the line that must come first or
# empty, the mark, the seconds to hold after it)
phase() {
	local name=$1 init=$2 after=$3 mark=$4 hold=$5
	local logs="$out/$name" started now result=fail reason="" marked=0 shot=0 last_shot=0
	# (the game's lines go to game:\logs\debug.txt, the port's to
	# game:\port.txt and game:\debug.txt: the marks are looked for in all)
	local logs_found
	mkdir -p "$logs"
	rm -rf "$game/logs" "$game/z"
	rm -f "$game/port.txt" "$game/debug.txt" "$game/init.txt"
	if [ -n "$init" ]; then
		printf '%s\r\n' "$init" > "$game/init.txt"
	fi
	rm -rf "$game"/*.raw "$game/glsl"
	for put in "${puts[@]+"${puts[@]}"}"; do
		cp -R "$put" "$game/"
	done
	if [ "$name" != menu ] && [ -f "$game/config2.toml" ]; then cp "$game/config2.toml" "$game/config.toml"; fi
	echo "$name: starting Xenia"
	DISPLAY=$display XENIA_RDWR_ROOT="$out/" LD_PRELOAD="$shim" "$xenia" --gpu=vulkan --apu=nop --allow_game_relative_writes=true \
		--storage_root="$out/xenia/storage" --content_root="$out/xenia/content" --cache_root="$out/xenia/cache" \
		--log_file="$logs/xenia.log" "${xenia_args[@]+"${xenia_args[@]}"}" "$game/default.xex" > "$logs/xenia.out" 2>&1 &
	xenia_pid=$!
	started=$(date +%s)
	last_shot=$started
	rm -rf "$logs/shots"
	while :; do
		sleep 5
		now=$(date +%s)
		if ! kill -0 "$xenia_pid" 2> /dev/null; then
			reason="Xenia left"
			break
		fi
		if [ "$shots_every" != 0 ] && [ $((now - last_shot)) -ge "$shots_every" ]; then
			shot=$((shot + 1))
			screenshot "$logs/shots" "$(printf '%03d' "$shot")-$((now - started))s"
			last_shot=$now
		fi
		logs_found=$(ls "$game/logs/debug.txt" "$game/port.txt" "$game/debug.txt" 2> /dev/null || true)
		if [ -n "$logs_found" ] && grep -q -h -e "EXCEPTION halt" -e "x360: halted" $logs_found; then
			reason="the game halted: $(grep -h -m1 -e "EXCEPTION halt" -e "x360: halted" $logs_found | head -1 | cut -c1-300)"
			break
		fi
		if [ "$marked" = 0 ]; then
			if [ -n "$logs_found" ] && marked_in "$after" "$mark" $logs_found; then
				marked=$now
				echo "$name: reached \"$mark\" after $((now - started)) s; running $hold s more"
			elif [ $((now - started)) -ge "$timeout" ]; then
				reason="no \"$mark\" in $timeout s"
				break
			fi
		elif [ $((now - marked)) -ge "$hold" ]; then
			result=pass
			break
		fi
	done
	if kill -0 "$xenia_pid" 2> /dev/null; then
		screenshot "$logs/shots" last
	fi
	stop_xenia
	(cd "$game" && find . -type f -not -name '*.map' -exec ls -l {} + > "$logs/files.txt" 2> /dev/null) || true
	cp "$game/logs/debug.txt" "$logs/" 2> /dev/null || true
	cp "$game/port.txt" "$game/config.toml" "$logs/" 2> /dev/null || true
	cp "$game/debug.txt" "$logs/port-debug.txt" 2> /dev/null || true
	mv "$game"/*.raw "$logs/" 2> /dev/null || true
	# (the shaders the console compiled, game:\shaders, and the game's own
	# list of the shaders it drew with, shader_cache.bin: the cache that
	# ships with the build, tools/xbox360_shader_cache.sh)
	if [ -d "$game/shaders" ]; then
		rm -rf "$logs/shaders"
		cp -r "$game/shaders" "$logs/shaders"
	fi
	cp "$game/shader_cache.bin" "$logs/" 2> /dev/null || true
	# (shaders the console could not compile: x360_gl.c's game:\glsl)
	if [ -d "$game/glsl" ]; then
		mv "$game/glsl" "$logs/glsl"
	fi
	# (shaders that did not compile, in either renderer)
	local shader_failures frame_rates
	shader_failures=$(grep -c -E "(gl|native): a [a-z]+ shader did not compile" "$logs/port.txt" 2> /dev/null || true)
	shader_failures=${shader_failures:-0}
	if [ "$result" = pass ] && [ "$shader_failures" -gt 0 ]; then
		result=fail
		reason="shader failure: $shader_failures shaders did not compile (the first: $(grep -m1 -E \
			"(gl|native): a [a-z]+ shader did not compile" "$logs/port.txt" | cut -c1-200); their HLSL in $logs/glsl)"
	fi
	# (frames: the menu's from the start, the map's after its mark)
	if [ "$init" = "" ]; then
		frame_rates=$(frame_rates_after "" "$logs/port.txt")
	else
		frame_rates=$(frame_rates_after "$mark" "$logs/port.txt")
	fi
	if [ "$result" = pass ]; then
		if [ -z "$frame_rates" ]; then
			result=fail
			reason="no frames: the game reported no frame drawn$([ -n "$init" ] && echo " after \"$mark\"") (no \"x360: frame (\" line in port.txt)"
		elif ! printf '%s\n' "$frame_rates" | awk '$1 > 0 { found = 1 } END { exit !found }'; then
			result=fail
			reason="no frames: the game's frame reports say 0 fps"
		fi
	fi
	grep -h "x360: frame (" "$logs/port.txt" 2> /dev/null | tail -2 | sed 's/.*x360: /  last frame report: /' |
		cut -c1-240 > "$logs/frames.txt" || true
	if [ "$result" = pass ]; then
		echo "$name: PASS ($(( $(date +%s) - started )) s; $(printf '%s\n' "$frame_rates" |
			awk 'NR == 1 || $1 < low { low = $1 } $1 > high { high = $1 } END { printf "%d frame reports, %.1f to %.1f fps", NR, low, high }'))" |
			tee "$logs/result.txt"
		tee -a "$logs/result.txt" < "$logs/frames.txt"
	else
		echo "$name: FAIL: $reason" | tee "$logs/result.txt"
	fi
	[ "$result" = pass ]
}

status=0
rm -f "$out/summary.txt"
phase menu "" "" "starting main menu music" "$menu_seconds" || status=1
head -1 "$out/menu/result.txt" >> "$out/summary.txt"
# (the map: the game's init.txt; it is in once its scripts are read, which
# follows its tags and its structure bsp)
if [ "$second_menu" = 1 ]; then
	phase menu2 "" "" "starting main menu music" "$seconds" || status=1
	head -1 "$out/menu2/result.txt" >> "$out/summary.txt"
else
phase map "${init_lines}map_name $map" "starting precaching of map '${map##*\\}'" "scenario scripts:" "$seconds" || status=1
head -1 "$out/map/result.txt" >> "$out/summary.txt"
fi
if [ "$map_again" = 1 ]; then
	phase map-again "${init_lines}map_name $map" "starting precaching of map '${map##*\\}'" "scenario scripts:" \
		"$seconds" || status=1
	head -1 "$out/map-again/result.txt" >> "$out/summary.txt"
fi
rm -rf "$data" "$game" "$out/shim"
if [ "$status" = 0 ]; then
	echo "xenia smoke: PASS (Xenia only; not an Xbox 360)"
else
	echo "xenia smoke: FAIL (logs in $out)"
fi
exit $status
