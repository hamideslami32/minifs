#!/usr/bin/env bash
# Guided demo of minifs.  Press Enter to run each step.
#   bash demo.sh               interactive
#   DEMO_AUTO=1 bash demo.sh   no pauses (for a quick check)
# Needs Linux (or WSL2) with fuse3; build first with make.

cd "$(dirname "$0")" || exit 1
BIN=$PWD/minifs
[ -x "$BIN" ] || { echo "Build first: make"; exit 1; }
command -v pkill >/dev/null || { echo "Missing pkill: sudo apt install procps"; exit 1; }

MNT=/tmp/minifs-demo
IMG=/tmp/minifs-demo.img
fusermount3 -uz "$MNT" 2>/dev/null; rm -rf "$MNT" "$IMG"; mkdir -p "$MNT"

B=$'\e[1m'; C=$'\e[36m'; Y=$'\e[33m'; G=$'\e[32m'; R=$'\e[0m'

pause() { [ -n "$DEMO_AUTO" ] || read -r -p "${G}   [Enter] ${R}" _ || true; }
say()   { echo; echo "${B}${C}== $*${R}"; }
run()   { echo "${Y}\$ $*${R}"; eval "$@"; }          # show a command, then run it
step()  { pause; run "$@"; }

MOUNT="./minifs -o maxsize=4,image=$IMG $MNT"
cleanup() {
	pkill -f "minifs.*$MNT" 2>/dev/null
	fusermount3 -uz "$MNT" 2>/dev/null
	rmdir "$MNT" 2>/dev/null; rm -f "$IMG"
}
trap cleanup EXIT

say "1. An empty folder, then mount minifs on it"
echo "minifs is a normal program. FUSE lets the kernel send file requests to it."
run "ls -la $MNT"
step "$MOUNT"
mountpoint -q "$MNT" || { echo "mount failed (is /dev/fuse available?)"; exit 1; }
step "mount | grep minifs"
step "ls -la $MNT"

say "2. Ordinary commands, handled by our code"
echo "Each command below ends up in one of our functions: minifs_mkdir, minifs_write, ..."
step "mkdir $MNT/docs"
step "echo 'hello FUSE' > $MNT/docs/a.txt"
step "cat $MNT/docs/a.txt"
step "mv $MNT/docs/a.txt $MNT/docs/b.txt"
step "ln -s b.txt $MNT/docs/link && ls -l $MNT/docs"

say "3. Errors and the capacity limit (4 MB)"
echo "minifs returns error codes; the kernel passes them to the commands."
step "rmdir $MNT/docs"
step "cat $MNT/missing"
step "dd if=/dev/zero of=$MNT/big bs=1M count=10"
step "df -h $MNT"
run "rm $MNT/big"

say "4. Persistence: the data survives unmount"
echo "On unmount minifs saves its tree into an image file. On mount it loads it."
step "fusermount3 -u $MNT; sleep 0.5"
step "ls -la $MNT        # plain empty directory again"
step "ls -l $IMG         # the saved image"
step "$MOUNT"
step "ls -R $MNT; cat $MNT/docs/b.txt"

say "5. A filesystem is just a program"
echo "Kill minifs: the mount point stays, but nobody answers the kernel any more."
step "pkill -9 -f \"minifs.*$MNT\"; sleep 0.5"
step "ls $MNT"
run "fusermount3 -uz $MNT"

say "6. Automated tests (44 scenarios)"
pause
bash tests/run_tests.sh 2>&1 | grep -E 'FAIL|passed'
echo; echo "${B}Done.${R}"
