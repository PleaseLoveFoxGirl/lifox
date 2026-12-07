#!/usr/bin/env bash
# Lifox unified desktop builder.
# Levels come from the manifest, so the order is explicit and auditable:
#   level 0 = base vertices (no in-graph dependency), level n depends on level < n.
# Each level builds in parallel; a level must fully succeed before the next one starts.
set -uo pipefail

SRC=${SRC:-/tmp/1}
PREFIX=${PREFIX:-/opt/lifox-desktop}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
LEVEL_JOBS=${LEVEL_JOBS:-2}
HERE=$(cd "$(dirname "$0")" && pwd)
MANIFEST=${MANIFEST:-$HERE/manifest.txt}
STATE=$SRC/.lifox-build
STAMPS=$STATE/stamps
LOGS=$STATE/logs
ONLY=${ONLY:-}
FROM=${FROM:-}

mkdir -p "$STAMPS" "$LOGS"

[ -r "$MANIFEST" ] || { echo "error: manifest not found: $MANIFEST" >&2; exit 1; }

NAMES=() LEVELS=()
declare -A DEPS BUILDER OPTS URLS PRE

while IFS= read -r line || [ -n "$line" ]; do
	line=${line//$'\r'/}
	case "$line" in ''|'#'*) continue;; esac
	IFS='|' read -r level name deps builder opts url pre <<<"$line"
	[ -n "$name" ] || continue
	NAMES+=("$name")
	LEVELS+=("$level")
	DEPS[$name]=${deps//,/ }
	BUILDER[$name]=$builder
	OPTS[$name]=${opts//,/ }
	URLS[$name]=$url
	PRE[$name]=$pre
done < "$MANIFEST"

# everything built here must be found before the distro copy.
# libdir differs by platform (lib vs lib/x86_64-linux-gnu), so collect both.
PCDIRS=""
for d in "$PREFIX/lib/pkgconfig" "$PREFIX"/lib/*/pkgconfig "$PREFIX/share/pkgconfig"; do
	[ -d "$d" ] && PCDIRS="$PCDIRS:$d"
done
LIBDIRS=""
for d in "$PREFIX/lib" "$PREFIX"/lib/*; do
	[ -d "$d" ] && LIBDIRS="$LIBDIRS:$d"
done
export PKG_CONFIG_PATH="${PCDIRS#:}:${PKG_CONFIG_PATH:-}"
export LD_LIBRARY_PATH="${LIBDIRS#:}:${LD_LIBRARY_PATH:-}"
export ACLOCAL_PATH="$PREFIX/share/aclocal:${ACLOCAL_PATH:-}"
export PATH="$PREFIX/bin:$PATH"

srcdir_of() {
	if [ -d "$SRC/$1" ]; then echo "$SRC/$1"; return; fi
	local d
	# fetched packages record where they were unpacked: name and dir can differ
	if [ -f "$SRC/_base/$1.dir" ]; then
		d=$(cat "$SRC/_base/$1.dir")
		[ -d "$d" ] && echo "$d"
		return
	fi
	d=$(ls -d "$SRC/_base/$1-"* 2>/dev/null | head -1)
	[ -n "$d" ] && echo "$d"
}

stamp_of() { echo "$STAMPS/$1"; }

is_done() {
	local s dir
	s=$(stamp_of "$1")
	[ -f "$s" ] || return 1
	dir=$(srcdir_of "$1") || return 1
	[ -n "$dir" ] || return 1
	[ -z "$(find "$dir" -newer "$s" -type f 2>/dev/null | head -1)" ]
}

# only keep options the package really declares
filter_opts() {
	local dir=$1 opts=$2 out="" o
	[ -n "$opts" ] || { echo ""; return; }
	for o in $opts; do
		if grep -qE "^[[:space:]]*option\([[:space:]]*'${o%%=*}'" "$dir/meson_options.txt" 2>/dev/null ||
		   grep -qE "^[[:space:]]*'${o%%=*}'[[:space:]]*," "$dir/meson_options.txt" 2>/dev/null ||
		   grep -qE "^[[:space:]]*option\([[:space:]]*'${o%%=*}'" "$dir/meson.build" 2>/dev/null; then
			out="$out -D$o"
		else
			echo "  note: no option ${o%%=*}, ignored" >&2
		fi
	done
	echo "$out"
}

build_meson() {
	local pkg=$1 opts dir
	dir=$(srcdir_of "$pkg") || return 1
	[ -n "${PRE[$pkg]:-}" ] && ( cd "$dir" && eval "${PRE[$pkg]}" )
	opts=$(filter_opts "$dir" "${OPTS[$pkg]}")
	if [ ! -f "$dir/meson.build" ] && { [ -f "$dir/configure" ] || [ -x "$dir/autogen.sh" ]; }; then
		( cd "$dir" &&
		  if [ -x ./autogen.sh ]; then ./autogen.sh --prefix="$PREFIX" --disable-gtk-doc --disable-static;
		  else ./configure --prefix="$PREFIX" --disable-gtk-doc --disable-static; fi &&
		  make -j"$JOBS" && make install )
		return $?
	fi
	( cd "$dir" && rm -rf build &&
	  meson setup build --prefix="$PREFIX" --buildtype=release -Dc_args=-D_GNU_SOURCE $opts &&
	  ninja -C build -j"$JOBS" && meson install -C build --no-rebuild )
}

build_auto() {
	local pkg=$1 dir
	dir=$(srcdir_of "$pkg") || return 1
	( cd "$dir" &&
	  # xfce trees ship generated headers only through autogen.sh
	  # (xdt-autogen); plain autoreconf leaves exo-alias.h missing.
	  if [ -x ./autogen.sh ]; then
		  ./autogen.sh --prefix="$PREFIX" --disable-gtk-doc --disable-static
	  else
		  autoreconf -fi &&
		  ./configure --prefix="$PREFIX" --disable-gtk-doc --disable-static
	  fi &&
	  make -j"$JOBS" && make install )
}

# a base vertex that is not in the tree: fetch, unpack, build once.
build_fetch() {
	local pkg=$1 url=$2 dir
	url=$(echo "$url" | tr -d ' \r')
	mkdir -p "$SRC/_base"
	dir=$(srcdir_of "$pkg")
	if [ -z "$dir" ]; then
		local ext
		case "$url" in *.tar.bz2) ext=bz2;; *.tar.gz) ext=gz;; *) ext=xz;; esac
		rm -f "$SRC/_base/$pkg.tar.$ext"
		( cd "$SRC/_base" && for try in 1 2 3 4 5 6; do
			curl -sSL --connect-timeout 25 --retry 2 --retry-all-errors --retry-delay 3 -o "$pkg.tar.$ext" "$url" && break
			sleep 4
		  done
		  test -s "$pkg.tar.$ext" && tar -xf "$pkg.tar.$ext" ) || { rm -f "$SRC/_base/$pkg.tar.$ext"; return 1; }
		# the archive decides the directory name, never a guess
		local top
		top=$(tar -tf "$SRC/_base/$pkg.tar.$ext" | head -1 | cut -d/ -f1)
		dir="$SRC/_base/$top"
		[ -d "$dir" ] && echo "$dir" >"$SRC/_base/$pkg.dir"
	fi
	[ -n "$dir" ] || return 1
	[ -n "${PRE[$pkg]:-}" ] && ( cd "$dir" && eval "${PRE[$pkg]}" )
	opts=$(filter_opts "$dir" "${OPTS[$pkg]}")
	if [ ! -f "$dir/meson.build" ] && { [ -f "$dir/configure" ] || [ -x "$dir/autogen.sh" ]; }; then
		( cd "$dir" &&
		  if [ -x ./autogen.sh ]; then ./autogen.sh --prefix="$PREFIX" --disable-gtk-doc --disable-static;
		  else ./configure --prefix="$PREFIX" --disable-gtk-doc --disable-static; fi &&
		  make -j"$JOBS" && make install )
		return $?
	fi
	( cd "$dir" && rm -rf build &&
	  meson setup build --prefix="$PREFIX" --buildtype=release -Dc_args=-D_GNU_SOURCE $opts &&
	  ninja -C build -j"$JOBS" && meson install -C build --no-rebuild )
}

build_pkg() {
	local pkg=$1
	local log=$LOGS/$pkg.log
	{
		echo "=== $pkg $(date -Is)"
		case "${BUILDER[$pkg]}" in
			meson) build_meson "$pkg" ;;
			auto)  build_auto "$pkg" ;;
			fetch) build_fetch "$pkg" "${URLS[$pkg]}" ;;
			*) echo "unknown builder for $pkg"; exit 1 ;;
		esac
	} >"$log" 2>&1
	local rc=$?
	if [ $rc -eq 0 ]; then
		touch "$(stamp_of "$pkg")"
		echo "ok   $pkg"
	else
		echo "FAIL $pkg (log: $log)"
	fi
	return $rc
}

# ---- build by level ---------------------------------------------------------
for lvl in $(printf '%s\n' "${LEVELS[@]}" | sort -nu); do
	echo "=== level $lvl"
	todo=()
	for i in "${!NAMES[@]}"; do
		[ "${LEVELS[$i]}" = "$lvl" ] || continue
		p=${NAMES[$i]}
		[ -n "$ONLY" ] && [ "$ONLY" != "$p" ] && continue
		[ -n "$FROM" ] && [ "$p" = "$FROM" ] && FROM=""
		[ -n "$FROM" ] && continue
		is_done "$p" && continue
		missing=""
		for d in ${DEPS[$p]}; do
			[ "$d" = "-" ] && continue
			is_done "$d" || missing="$missing $d"
		done
		[ -n "$missing" ] && { echo "FAIL $p: missing deps$missing" >&2; exit 1; }
		todo+=("$p")
	done
	[ ${#todo[@]} -eq 0 ] && { echo "  (up to date)"; continue; }

	running=0
	for p in "${todo[@]}"; do
		build_pkg "$p" &
		running=$((running + 1))
		if [ "$running" -ge "$LEVEL_JOBS" ]; then
			wait -n || true
			running=$((running - 1))
		fi
	done
	wait

	for p in "${todo[@]}"; do
		is_done "$p" || { echo "error: level $lvl incomplete at $p" >&2; exit 1; }
	done
done

if ! make -C "$HERE" PREFIX="$PREFIX" all install; then
	echo "error: native supervisor build/install failed" >&2
	exit 1
fi

echo "desktop built into $PREFIX"
