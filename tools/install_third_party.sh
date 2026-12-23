#!/usr/bin/env bash
# installs every development tool and build dependency into third_party/ (git-ignored), nothing system-wide:
#   third_party/venv/          the Python tools pinned in tools/requirements.txt
#   third_party/deps/<name>/   dependency sources, used by CMake instead of fetching (cmake/deps.cmake)
# needs only python3 (with venv) and curl, safe to re-run
# usage: tools/install_third_party.sh
set -euo pipefail

# the tools must match the build, which runs on Linux or macOS (WSL on Windows)
case "$(uname -s)" in
	Linux | Darwin) ;;
	*)
		echo "error: run this from Linux, macOS or WSL, where the project is built" >&2
		exit 1
		;;
esac

root=$(cd "$(dirname "$0")/.." && pwd)
tp=$root/third_party

python3 -m venv --clear "$tp/venv"
"$tp/venv/bin/python" -m pip install --quiet --disable-pip-version-check -r "$root/tools/requirements.txt"

# fetch DEST SHA256 URL...: the first URL that yields the pinned hash wins
fetch(){
	local dest=$1 sha=$2
	shift 2
	mkdir -p "$(dirname "$dest")"
	for url in "$@"; do
		if curl -fsSL --max-time 300 -o "$dest.part" "$url" &&
			echo "$sha  $dest.part" | sha256sum --check --status; then
			mv "$dest.part" "$dest"
			return 0
		fi
	done
	rm -f "$dest.part"
	echo "error: no source for $dest matched sha256 $sha" >&2
	return 1
}

# doctest v2.4.12 is a single header; jsDelivr mirrors GitHub where GitHub is unreachable
fetch "$tp/deps/doctest/doctest/doctest.h" \
	94029a7d32da24a56249658147dbd2b33ff0b9ed665295cbbaf19aafff5b0ced \
	https://raw.githubusercontent.com/doctest/doctest/v2.4.12/doctest/doctest.h \
	https://cdn.jsdelivr.net/gh/doctest/doctest@v2.4.12/doctest/doctest.h

# libsodium 1.0.20: the release tarball, from GitHub or libsodium's own mirror, unpacked in place
fetch "$tp/deps/libsodium-1.0.20.tar.gz" \
	ebb65ef6ca439333c2bb41a0c1990587288da07f6c7fd07cb3a18cc18d30ce19 \
	https://github.com/jedisct1/libsodium/releases/download/1.0.20-RELEASE/libsodium-1.0.20.tar.gz \
	https://download.libsodium.org/libsodium/releases/libsodium-1.0.20.tar.gz
rm -rf "$tp/deps/libsodium"
mkdir -p "$tp/deps/libsodium"
tar xzf "$tp/deps/libsodium-1.0.20.tar.gz" --strip-components=1 -C "$tp/deps/libsodium"

# lz4 1.10.0: the release tarball, unpacked in place; the build compiles lib/lz4.c
fetch "$tp/deps/lz4-1.10.0.tar.gz" \
	537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b \
	https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz
rm -rf "$tp/deps/lz4"
mkdir -p "$tp/deps/lz4"
tar xzf "$tp/deps/lz4-1.10.0.tar.gz" --strip-components=1 -C "$tp/deps/lz4"

echo "third_party/ ready: $(tr '\n' ' ' < "$root/tools/requirements.txt")doctest==2.4.12 libsodium==1.0.20 lz4==1.10.0"
