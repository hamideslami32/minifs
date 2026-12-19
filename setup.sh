#!/usr/bin/env bash
#
# One-step setup for minifs: installs what is needed and builds the project.
#
#   bash setup.sh
#
# Works on Debian / Ubuntu (apt) and Fedora (dnf), including WSL2 on Windows.
# Safe to run again; it skips what is already installed.

set -u
cd "$(dirname "$0")" || exit 1
B=$'\e[1m'; G=$'\e[32m'; Y=$'\e[33m'; R=$'\e[31m'; N=$'\e[0m'
step() { echo; echo "${B}== $*${N}"; }
ok()   { echo "${G}   OK${N} $*"; }
die()  { echo "${R}   ERROR:${N} $*"; exit 1; }

# ------------------------------------------------------------------ 1. Linux?
step "1/4  Checking the system"
[ "$(uname -s)" = "Linux" ] || die "minifs needs Linux (FUSE is part of the Linux kernel).
	Windows: use WSL2 (wsl --install -d Ubuntu).  macOS: use a Linux virtual machine."
ok "$(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-Linux}")"

if [ "$(id -u)" -eq 0 ]; then
	SUDO=""
elif command -v sudo >/dev/null && sudo -v; then
	SUDO="sudo"
else
	die "installing packages needs root. Either run:   su -c \"bash $PWD/setup.sh\"
	or give your user sudo rights once (su -; usermod -aG sudo $(id -un)) and log in again."
fi

# ----------------------------------------------------------------- 2. packages
step "2/4  Installing tools (gcc, make, libfuse3, fuse3)"
LOG=/tmp/minifs-setup.log
have_all() {
	command -v gcc >/dev/null && command -v make >/dev/null &&
	command -v pkg-config >/dev/null && pkg-config --exists fuse3 &&
	command -v fusermount3 >/dev/null && command -v pkill >/dev/null
}
if have_all; then
	ok "already installed"
elif command -v apt-get >/dev/null; then
	echo "   this can take a few minutes..."
	{ $SUDO apt-get update && $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y \
		build-essential pkg-config libfuse3-dev fuse3 procps; } >"$LOG" 2>&1 || {
		if grep -qiE "not valid yet|not live until" "$LOG"; then
			die "the system clock is wrong (common in VMs after the host sleeps). Fix it, then run again:
	sudo timedatectl set-ntp true      (or reboot the VM)"
		fi
		tail -15 "$LOG"; die "package installation failed (full log: $LOG)"
	}
elif command -v dnf >/dev/null; then
	echo "   this can take a few minutes..."
	$SUDO dnf install -y gcc make pkgconf-pkg-config fuse3-devel fuse3 procps-ng >"$LOG" 2>&1 \
		|| { tail -15 "$LOG"; die "package installation failed (full log: $LOG)"; }
else
	die "unknown package manager. Install by hand: gcc, make, pkg-config,
	libfuse3 development files, fuse3, procps."
fi
have_all || die "some tools are still missing after installation"
ok "gcc $(gcc -dumpversion), libfuse $(pkg-config --modversion fuse3)"

# --------------------------------------------------------------- 3. /dev/fuse
step "3/4  Checking FUSE"
[ -e /dev/fuse ] || $SUDO modprobe fuse 2>/dev/null
[ -e /dev/fuse ] || die "/dev/fuse does not exist; this kernel has no FUSE support."
ok "/dev/fuse is available"

# -------------------------------------------------------------------- 4. build
step "4/4  Building"
make -s || die "build failed (see the messages above)"
ok "built ./minifs"

echo
echo "${B}Ready.${N}  Next:"
echo "   bash demo.sh     guided demo (press Enter for each step)"
echo "   make test        run the 44 automated tests"
