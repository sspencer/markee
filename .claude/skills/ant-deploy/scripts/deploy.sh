#!/usr/bin/env bash
# Deploy the markee working tree to a Linux display host over SSH.
# Usage: deploy.sh [--host HOST] [--dir REMOTE_DIR] [--no-restart] [--check]
set -euo pipefail

HOST="${ANT_HOST:-ant}"
DIR="${ANT_DIR:-src/markee}"
RESTART=1
CHECK_ONLY=0

while [ $# -gt 0 ]; do
    case "$1" in
        --host) HOST="$2"; shift 2 ;;
        --dir) DIR="$2"; shift 2 ;;
        --no-restart) RESTART=0; shift ;;
        --check) CHECK_ONLY=1; shift ;;
        -h|--help) sed -n 2,3p "$0"; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done

ROOT="$(git rev-parse --show-toplevel 2>/dev/null || pwd)"
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST")

step() { printf '\n==> %s\n' "$*"; }

step "Check SSH to $HOST"
"${SSH[@]}" true || { echo "Cannot ssh to $HOST without a password. Run: ssh-copy-id $HOST" >&2; exit 1; }

if [ "$CHECK_ONLY" -eq 0 ]; then
    step "Copy source to $HOST:~/$DIR"
    "${SSH[@]}" "mkdir -p \"\$HOME/$DIR\""
    rsync -az --delete \
        --exclude .git/ --exclude .idea/ --exclude .codegraph/ --exclude .claude/ \
        --exclude build/ --exclude /markee --exclude /test_api --exclude '/test_api_san*' \
        --exclude '*.o' --exclude '*.d' --exclude '*.dSYM/' --exclude __pycache__/ \
        --exclude .DS_Store --exclude snapshot.png --exclude recording.gif \
        "$ROOT/" "$HOST:$DIR/"

    step "Build and install on $HOST"
    # bash -s: the remote login shell may not be POSIX (e.g. fish)
    "${SSH[@]}" bash -s <<EOF
set -e; cd "\$HOME/$DIR"
if ! pkg-config --exists raylib 2>/dev/null && [ ! -e /usr/local/lib/libraylib.a ]; then
    echo 'raylib not found. Run .github/scripts/install-raylib.sh 6.2 on this host first.' >&2; exit 1
fi
make -j"\$(nproc)" markee
make install
EOF

    if [ "$RESTART" -eq 1 ]; then
        step "Restart markee service on $HOST"
        "${SSH[@]}" bash -s <<'EOF'
systemctl --user daemon-reload
if systemctl --user cat markee.service >/dev/null 2>&1; then
    systemctl --user stop markee.service
    # a markee started outside the service (e.g. from the desktop) keeps the port; the new one would just exit
    pkill -u "$USER" -x markee && sleep 1 || true
    systemctl --user start markee.service
    systemctl --user --no-pager --lines=0 status markee.service || true
else
    echo 'No markee user service. From a graphical login on this host run: systemctl --user enable --now markee' >&2
    exit 1
fi
EOF
        sleep 2
    fi
fi

step "Check the display on $HOST"
"${SSH[@]}" "cd \"\$HOME/$DIR\" && ./markee info && ./markee notify 'DEPLOYED' --ttl 4 --border green"
echo
echo "Done."
