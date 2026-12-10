#!/bin/sh
# Check the launcher's options and the remote command it builds.
#
#   tests/test_launcher.sh
#
# A stand-in for ssh records what it was asked to run, and the launcher is
# started with the option forms it has to accept. Nothing touches the network:
# the stand-in prints no greeting, so the launcher stops right after the login.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
launcher="$here/runtime/bin/mosh"

workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT

# The launcher refuses to start without the installed files and wasmkit.
home="$workdir/home"
appdir="$workdir/appdir"
mkdir -p "$home/Documents/bin" "$home/Documents/lib/mosh" "$appdir/bin" "$workdir/tmp"
: > "$home/Documents/bin/mosh-client.wasm3"
: > "$home/Documents/lib/mosh/mosh-bridge.py"
printf '#!/bin/sh\nexit 0\n' > "$appdir/bin/wasmkit"
chmod +x "$appdir/bin/wasmkit"

record="$workdir/ssh-args"
cat > "$workdir/fake-ssh" <<EOF
#!/bin/sh
printf '%s\n' "\$@" > "$record"
exit 0
EOF
chmod +x "$workdir/fake-ssh"

failures=0

run_launcher() {
    rm -f "$record"
    HOME="$home" APPDIR="$appdir" TMPDIR="$workdir/tmp" \
        sh "$launcher" --ssh="$workdir/fake-ssh" "$@" >/dev/null 2>&1 || true
}

# expect_remote <text that has to be in the remote command> <launcher arguments...>
expect_remote() {
    expected=$1
    shift
    run_launcher "$@"
    if [ ! -f "$record" ]; then
        echo "FAILED: ssh was never run for: $*"
        failures=$((failures + 1))
        return
    fi
    if ! grep -qF -- "$expected" "$record"; then
        echo "FAILED: '$expected' is not in the remote command for: $*"
        sed 's/^/    /' "$record"
        failures=$((failures + 1))
        return
    fi
    echo "ok: $expected"
}

# expect_refused <launcher arguments...>
expect_refused() {
    if HOME="$home" APPDIR="$appdir" TMPDIR="$workdir/tmp" \
        sh "$launcher" --ssh="$workdir/fake-ssh" "$@" >/dev/null 2>&1; then
        echo "FAILED: accepted: $*"
        failures=$((failures + 1))
        return
    fi
    echo "ok: refused: $*"
}

expect_remote "mosh-server new" host
expect_remote "/opt/mosh/bin/mosh-server new" --server=/opt/mosh/bin/mosh-server host
expect_remote "/opt/mosh/bin/mosh-server new" --server /opt/mosh/bin/mosh-server host
expect_remote "docker exec -i mosh mosh-server new" --server "docker exec -i mosh mosh-server" host
expect_remote "mosh-server new -c 16" --colors 16 host
expect_remote "mosh-server new -c 16" --colors=16 host
expect_remote "mosh-server new -c 256 -p 60000:60010" --port 60000:60010 host
expect_remote "mosh-server new" --predict always host
expect_remote "-- echo hi" host echo hi

# Options after the host, the way mosh itself accepts them.
expect_remote "/opt/mosh/bin/mosh-server new" host --server=/opt/mosh/bin/mosh-server
expect_remote "/opt/mosh/bin/mosh-server new" host --server /opt/mosh/bin/mosh-server
expect_remote "mosh-server new -c 16" host --colors=16
expect_remote "mosh-server new -c 256 -p 60000:60010" host --port 60000:60010
expect_remote "mosh-server new" --server=/opt/mosh/bin/mosh-server host

# A remote command with dashes keeps working, with and without --.
expect_remote "-- ls -l" host ls -l
expect_remote "-- ls -l" host -- ls -l

# An unknown option after the host stays part of the remote command.
expect_remote "-- --frobnicate" host --frobnicate

expect_refused --server
expect_refused --port
expect_refused --no-such-option host

# An option written after the host must not swallow it as its value.
expect_refused host --server

if [ "$failures" -ne 0 ]; then
    echo "$failures check(s) failed"
    exit 1
fi

echo "launcher options ok"
