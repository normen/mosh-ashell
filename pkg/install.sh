#! /bin/sh
#
# Install mosh without a-Shell's pkg command.
#
#   curl -fsSL https://raw.githubusercontent.com/normen/mosh-ashell/main/pkg/install.sh | sh
#
# This is the same installation as "pkg install mosh" (it runs the very same
# package script), for when pkg cannot find the package. pkg looks the name up
# in $PKG_SERVER/list; export PKG_SERVER rather than writing it in front of the
# command, because a-Shell does not pass such a prefix to a script.
#
# raw.githubusercontent.com caches the main branch for five minutes, so a fix
# that was just pushed may not be visible yet. To pin everything to one commit:
#
#   export MOSH_REF=COMMIT
#   curl -fsSL https://raw.githubusercontent.com/normen/mosh-ashell/COMMIT/pkg/install.sh | sh
#
# (a-Shell does not hand a "VAR=value command" prefix to a script, so the
# variable has to be exported rather than written in front of the command.)

set -eu

ref="${MOSH_REF:-main}"
script_url="https://raw.githubusercontent.com/normen/mosh-ashell/$ref/pkg/packages/mosh"
tmpdir="${TMPDIR:-$HOME/tmp}"
workdir="$tmpdir/mosh-install.$$"

mkdir -p "$workdir"
trap 'rm -rf "$workdir"' EXIT

curl -fsSL "$script_url" -o "$workdir/mosh" --create-dirs
sh "$workdir/mosh"
