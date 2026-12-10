#! /bin/sh
#
# Install mosh without a-Shell's pkg command.
#
#   curl -fsSL https://raw.githubusercontent.com/normen/mosh-ashell/main/pkg/install.sh | sh
#
# This is the same installation as "pkg install mosh" (it runs the very same
# package script), for when pkg cannot find the package. pkg looks the name up
# in $PKG_SERVER/list, and $PKG_SERVER must not end with a slash: pkg appends
# "/list" to it, and a double slash makes GitHub answer with a redirect.
#
# raw.githubusercontent.com caches the main branch for five minutes, so a fix
# that was just pushed may not be visible yet. To pin everything to one commit:
#
#   curl -fsSL https://raw.githubusercontent.com/normen/mosh-ashell/COMMIT/pkg/install.sh \
#     | MOSH_REF=COMMIT sh

set -eu

ref="${MOSH_REF:-main}"
script_url="https://raw.githubusercontent.com/normen/mosh-ashell/$ref/pkg/packages/mosh"
tmpdir="${TMPDIR:-$HOME/tmp}"
workdir="$tmpdir/mosh-install.$$"

mkdir -p "$workdir"
trap 'rm -rf "$workdir"' EXIT

curl -fsSL "$script_url" -o "$workdir/mosh" --create-dirs
sh "$workdir/mosh"
