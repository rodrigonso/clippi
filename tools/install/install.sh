#!/bin/sh
set -eu

repo=rodrigonso/clippi
fail() { printf 'error: %s\n' "$1" >&2; exit 1; }

os="$(uname -s)"
case "$os" in Darwin|Linux) ;; *) fail "this installer supports macOS and Linux; use install.ps1 on Windows" ;; esac
arch="$(uname -m)"
if [ "$os" = Darwin ] && [ "$arch" = x86_64 ] && [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || echo 0)" = 1 ]; then
  arch=arm64
fi
platform="$os-$arch"
case "$platform" in
  Darwin-arm64|Linux-x86_64) ;;
  *) fail "unsupported platform: $platform (build from source instead)" ;;
esac

install_dir="${CLIPPI_INSTALL_DIR:-$HOME/.local/share/clippi}"
bin_dir="$HOME/.local/bin"
version="${CLIPPI_INSTALL_VERSION:-}"
version="${version#v}"
archive="${CLIPPI_INSTALL_ARCHIVE:-}"

if [ -n "$archive" ]; then
  [ -f "$archive" ] || fail "archive not found: $archive"
  name="$(basename "$archive")"
  version="$(printf '%s\n' "$name" | sed -n "s/^clippi-\([0-9]*\.[0-9]*\.[0-9]*\)-$platform\.tar\.gz\$/\1/p")"
  [ -n "$version" ] || fail "unexpected archive name: $name"
elif [ -z "$version" ]; then
  version="$(curl -fsSL -H 'Accept: application/vnd.github+json' \
    "https://api.github.com/repos/$repo/releases?per_page=1" |
    sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"v\{0,1\}\([^"]*\)".*/\1/p' | head -n 1)"
  [ -n "$version" ] || fail "no Clippi release has been published yet"
fi
printf '%s\n' "$version" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$' || fail "invalid version: $version"

if [ -e "$install_dir" ] && [ ! -f "$install_dir/share/clippi/DISTRIBUTION.txt" ]; then
  fail "refusing to replace $install_dir: it is not a Clippi install"
fi
if [ -x "$install_dir/bin/clippi" ] &&
   [ "$("$install_dir/bin/clippi" --version 2>/dev/null || true)" = "clippi $version" ]; then
  printf 'Clippi %s is already installed in %s.\n' "$version" "$install_dir"
  exit 0
fi

work="$(mktemp -d "${TMPDIR:-/tmp}/clippi-install.XXXXXX")"
trap 'rm -rf "$work"' EXIT
name="clippi-$version-$platform.tar.gz"
if [ -z "$archive" ]; then
  base="https://github.com/$repo/releases/download/v$version"
  archive="$work/$name"
  printf 'Downloading Clippi %s...\n' "$version"
  curl -fsSL -o "$archive" "$base/$name"
  curl -fsSL -o "$archive.sha256" "$base/$name.sha256"
fi

expected="$(awk -v name="$name" 'NF == 2 && $2 == name && $1 ~ /^[0-9a-f]+$/ && length($1) == 64 { print $1 }' "$archive.sha256")"
[ -n "$expected" ] || fail "invalid checksum file for $name"
if command -v sha256sum >/dev/null 2>&1; then
  actual="$(sha256sum "$archive" | awk '{ print $1 }')"
else
  actual="$(shasum -a 256 "$archive" | awk '{ print $1 }')"
fi
[ "$actual" = "$expected" ] || fail "checksum mismatch for $name"

tar -xzf "$archive" -C "$work"
staged="$work/clippi-$version-$platform"
[ -x "$staged/bin/clippi" ] || fail "$name does not contain bin/clippi"

mkdir -p "$(dirname "$install_dir")"
rm -rf "$install_dir.new" "$install_dir.old"
mv "$staged" "$install_dir.new"
if [ -e "$install_dir" ]; then mv "$install_dir" "$install_dir.old"; fi
mv "$install_dir.new" "$install_dir"
rm -rf "$install_dir.old"

mkdir -p "$bin_dir"
ln -sf "$install_dir/bin/clippi" "$bin_dir/clippi"
printf 'Installed Clippi %s to %s.\n' "$version" "$install_dir"
case ":$PATH:" in
  *":$bin_dir:"*) printf "Run 'clippi' from your project directory.\n" ;;
  *) printf '%s is not on your PATH. Add this line to your shell profile (e.g. ~/.zshrc):\n  export PATH="%s:$PATH"\n' "$bin_dir" "$bin_dir" ;;
esac
