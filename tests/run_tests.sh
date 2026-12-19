#!/usr/bin/env bash
#
# End-to-end tests for minifs.  Mounts the filesystem for real, drives it
# with ordinary shell tools and checks the results.
#
# Usage:  ./tests/run_tests.sh          (from the project root, after `make`)
# Needs:  Linux, fuse3 (fusermount3), coreutils.  No root required.

export LC_ALL=C
cd "$(dirname "$0")/.." || exit 1

BIN=$PWD/minifs
[ -x "$BIN" ] || { echo "build first: make"; exit 1; }

WORK=$(mktemp -d)
MNT=$WORK/mnt
mkdir -p "$MNT"
PID=""
pass=0
fail=0

ok()  { echo "  [PASS] $1"; pass=$((pass + 1)); }
bad() { echo "  [FAIL] $1"; fail=$((fail + 1)); }

# check NAME CMD...   -> passes when CMD exits 0
check() { local n=$1; shift; if "$@" >/dev/null 2>&1; then ok "$n"; else bad "$n"; fi; }
# fails CMD...        -> succeeds when CMD fails (use as: check NAME fails CMD)
fails() { ! "$@"; }
# same NAME A B       -> passes when the two strings are equal
same() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', want '$3')"; fi; }

do_mount() {            # do_mount [minifs options]
	"$BIN" -f "$@" "$MNT" &
	PID=$!
	for _ in $(seq 50); do
		mountpoint -q "$MNT" && return 0
		sleep 0.1
	done
	echo "mount failed"; exit 1
}

do_umount() {
	fusermount3 -u "$MNT" 2>/dev/null || fusermount -u "$MNT"
	wait "$PID" 2>/dev/null
}

cleanup() {
	cd /
	mountpoint -q "$MNT" 2>/dev/null && do_umount
	rm -rf "$WORK"
}
trap cleanup EXIT

echo "== basic files and directories =="
do_mount -o maxsize=4
cd "$MNT" || exit 1

echo hello > f1
same "T01 create + read file"          "$(cat f1)" "hello"
echo more >> f1
same "T02 append"                      "$(cat f1 | tr '\n' ,)" "hello,more,"
echo new > f1
same "T03 overwrite (O_TRUNC)"         "$(cat f1)" "new"

mkdir -p a/b/c
echo deep > a/b/c/file
same "T04 nested dirs"                 "$(cat a/b/c/file)" "deep"
same "T05 ls shows entries"            "$(ls a)" "b"
mkdir d; mkdir d/s1 d/s2
same "T06 link count of a directory"   "$(stat -c %h d)" "4"

check "T07 rmdir on non-empty dir fails" fails rmdir a
check "T08 rm on a directory fails"      fails rm a 2>/dev/null
check "T09 mkdir on existing name fails" fails mkdir a
check "T10 read of missing file fails"   fails cat nope
check "T11 rm -r removes a tree"         rm -r a
check "T12 removed tree is gone"         fails test -e a

echo "== rename =="
mkdir -p r/x; echo data > r/x/f
mv r r2
same "T13 rename directory with content" "$(cat r2/x/f)" "data"
echo A > fa; echo B > fb
mv -f fa fb
same "T14 rename over existing file"   "$(cat fb)" "A"
check "T15 old name disappeared"       fails test -e fa
check "T16 dir cannot move into itself" fails mv r2 r2/x/inner

echo "== size, holes, truncate =="
truncate -s 10 t
same "T17 truncate grows"              "$(stat -c %s t)" "10"
same "T18 new bytes are zero"          "$(head -c 10 t | od -An -tx1 | tr -d ' \n')" "00000000000000000000"
printf 'abcdefghij' > t2
truncate -s 4 t2
same "T19 truncate shrinks"            "$(cat t2)" "abcd"
truncate -s 8 t2
same "T20 regrow after shrink is zero" "$(head -c 8 t2 | od -An -tx1 | tr -d ' \n')" "6162636400000000"
printf 'x' | dd of=sparse bs=1 seek=100000 conv=notrunc 2>/dev/null
same "T21 write past EOF extends file" "$(stat -c %s sparse)" "100001"
check "T22 the hole reads as zeros"    cmp -n 100000 sparse /dev/zero

echo "== metadata =="
touch m
chmod 640 m
same "T23 chmod"                       "$(stat -c %a m)" "640"
touch -d "2020-01-02 03:04:05" m
same "T24 utimens sets mtime"          "$(stat -c %Y m)" "$(date -d '2020-01-02 03:04:05' +%s)"
ln -s /some/target lnk
same "T25 symlink + readlink"          "$(readlink lnk)" "/some/target"
check "T26 symlink has type l"         test -L lnk
check "T27 over-long name rejected"    fails touch "$(printf 'a%.0s' $(seq 300))"
check "T28 file used as directory"     fails touch m/inside

echo "== data integrity and concurrency =="
head -c 700000 /dev/urandom > "$WORK/src"
cp "$WORK/src" big
check "T29 700 KB file copy is identical" cmp "$WORK/src" big
mkdir par
writers=()
for i in 1 2 3 4 5 6 7 8; do
	head -c 100000 /dev/urandom > "$WORK/p$i"
	cp "$WORK/p$i" par/f$i &
	writers+=($!)
done
wait "${writers[@]}"
okc=0
for i in 1 2 3 4 5 6 7 8; do cmp -s "$WORK/p$i" par/f$i && okc=$((okc + 1)); done
same "T30 8 parallel writers all intact" "$okc" "8"

echo "== statfs =="
same "T31 df reports the 4 MB capacity" "$(df -B1 . | awk 'NR==2{print $2}')" "4194304"

cd "$WORK" || exit 1
do_umount

echo "== quota =="
do_mount -o maxsize=1
out=$(dd if=/dev/zero of="$MNT/fill" bs=1k count=2048 2>&1)
case "$out" in *"No space left"*) ok "T32 writing past quota gives ENOSPC";; *) bad "T32 writing past quota gives ENOSPC";; esac
used=$(stat -c %s "$MNT/fill")
[ "$used" -le 1048576 ] && ok "T33 file never exceeds quota" || bad "T33 file never exceeds quota"
rm "$MNT/fill"
check "T34 space is freed after rm"    dd if=/dev/zero of="$MNT/again" bs=1k count=512
do_umount

echo "== persistence =="
IMG=$WORK/fs.img
do_mount -o maxsize=4,image="$IMG"
mkdir "$MNT/keep"
echo "survives" > "$MNT/keep/note"
ln -s note "$MNT/keep/alias"
chmod 600 "$MNT/keep/note"
do_umount
check "T35 image file written on unmount" test -s "$IMG"
do_mount -o maxsize=4,image="$IMG"
same "T36 content restored"            "$(cat "$MNT/keep/note")" "survives"
same "T37 symlink restored"            "$(readlink "$MNT/keep/alias")" "note"
same "T38 permissions restored"        "$(stat -c %a "$MNT/keep/note")" "600"
do_umount
echo "garbage" > "$IMG"
if timeout 5 "$BIN" -f -o image="$IMG" "$MNT" >/dev/null 2>&1; then
	bad "T39 corrupt image is rejected"
	do_umount
else
	ok "T39 corrupt image is rejected"
fi

echo "== image path handling =="
# Background (daemon) mode changes the working directory to "/", so a
# relative image path must still be saved next to where we started.
( cd "$WORK" && "$BIN" -o image=rel.img "$MNT" )
echo rel > "$MNT/r"
fusermount3 -u "$MNT" 2>/dev/null || fusermount -u "$MNT"
for _ in $(seq 30); do [ -s "$WORK/rel.img" ] && break; sleep 0.1; done
check "T40 relative image path works in background mode" test -s "$WORK/rel.img"

( HOME=$WORK; "$BIN" -f -o 'image=~/home.img' "$MNT" >/dev/null 2>&1 ) &
PID=$!
for _ in $(seq 50); do mountpoint -q "$MNT" && break; sleep 0.1; done
do_umount
check "T41 image=~/file expands ~ to the home directory" test -s "$WORK/home.img"

out=$(timeout 5 "$BIN" -f -o image=/no/such/dir/x.img "$MNT" 2>&1)
case "$out" in *"directory missing"*) ok "T42 image in a missing directory refused at start";;
               *) bad "T42 image in a missing directory refused at start (got '$out')"
                  mountpoint -q "$MNT" && fusermount3 -uz "$MNT";; esac

echo "== permissions =="
if [ "$(id -u)" -eq 0 ]; then
	echo "  [SKIP] T43-T44 need a normal user (root bypasses permissions)"
else
	do_mount
	echo secret > "$MNT/priv"
	chmod 000 "$MNT/priv"
	check "T43 chmod 000: even the owner cannot read" fails cat "$MNT/priv"
	check "T44 normal user cannot chown a file to root" fails chown root "$MNT/priv"
	do_umount
fi

echo
echo "passed: $pass   failed: $fail"
[ "$fail" -eq 0 ]
