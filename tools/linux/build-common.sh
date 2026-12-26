# Sourced by build-libraries.sh and build-runtime.sh with their own two arguments: where things are, and how one is fetched and built.
set -euo pipefail

work=$(realpath -m "${1:?work folder}")
prefix=$(realpath -m "${2:?prefix}")
root=$(realpath "$(dirname "$0")/../..")
jobs=$(nproc)
mkdir -p "$work" "$prefix"

export PKG_CONFIG_PATH="$prefix/lib/pkgconfig"
export CFLAGS="-O2 -fPIC" CXXFLAGS="-O2 -fPIC"

# fetch <name> <url> <commit> [tag]: the tag is for a server that will not hand out a bare commit; the commit decides either way.
fetch() {
  local folder="$work/$1"
  [ "$(git -C "$folder" rev-parse HEAD 2>/dev/null)" = "$3" ] && return
  rm -rf "$folder"
  git init -q "$folder"
  git -C "$folder" fetch -q --depth 1 "$2" "$3" || git -C "$folder" fetch -q --depth 1 "$2" "refs/tags/${4:?no tag to try for $1}"
  git -C "$folder" -c advice.detachedHead=false checkout -q FETCH_HEAD
  [ "$(git -C "$folder" rev-parse HEAD)" = "$3" ] || { echo "$1 is not the pinned revision" >&2; exit 1; }
}

with_cmake() {
  local name=$1
  shift
  cmake -S "$work/$name" -B "$work/$name-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@"
  cmake --build "$work/$name-build" -j "$jobs"
  cmake --install "$work/$name-build"
}
