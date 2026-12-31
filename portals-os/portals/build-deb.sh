#!/bin/sh
# Build the Portals package: portals_<version>_all.deb
#
#   sh portals/build-deb.sh OUT_DIR [VERSION]     (default version 0.2.0)
#
# One package holds the `portals` program (with the old portals-run and
# portals-install names as links), the Portals look (colours, wallpaper,
# layout, login screen) and the timers for updates and light/dark switching.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-deb.sh OUT_DIR [VERSION]}
version=${2:-0.2.0}
share=$here/share
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
chmod 755 "$root"

# The program
install -D -m 755 "$here/bin/portals" "$root/usr/bin/portals"
ln -s portals "$root/usr/bin/portals-run"
ln -s portals "$root/usr/bin/portals-install"
lib=$root/usr/lib/portals/portals
install -d "$lib"
for f in "$here"/lib/portals/*.py; do
	[ "$(basename "$f")" = _version.py ] && continue
	install -m 644 "$f" "$lib/"
done
# Sub-packages (files = the Files window, osinstall = Install Portals)
for sub in "$here"/lib/portals/*/; do
	name=$(basename "$sub")
	[ "$name" = __pycache__ ] && continue
	install -d "$lib/$name"
	for f in "$sub"*.py; do
		install -m 644 "$f" "$lib/$name/"
	done
done
printf 'VERSION = "%s"\n' "$version" > "$lib/_version.py"
chmod 644 "$lib/_version.py"

# Session autostart (the automatic VirtualBox install; it does nothing outside a live session)
for f in "$share"/autostart/*.desktop; do
	[ -e "$f" ] && install -D -m 644 "$f" "$root/etc/xdg/autostart/$(basename "$f")"
done

# Menu entries and the double-click handler for .exe and .msi files
for f in "$share"/applications/*.desktop; do
	[ -e "$f" ] && install -D -m 644 "$f" "$root/usr/share/applications/$(basename "$f")"
done
install -D -m 644 "$share/applications/mimeapps.list" "$root/usr/share/applications/mimeapps.list"

# The look
for f in "$share"/color-schemes/*.colors; do
	install -D -m 644 "$f" "$root/usr/share/color-schemes/$(basename "$f")"
done
install -d "$root/usr/share/portals/theme"
cp -R "$share/theme/." "$root/usr/share/portals/theme/"
install -d "$root/usr/share/plasma/look-and-feel"
cp -R "$share/plasma/look-and-feel/." "$root/usr/share/plasma/look-and-feel/"
if [ -d "$share/plasma/plasmoids" ]; then
	install -d "$root/usr/share/plasma/plasmoids"
	cp -R "$share/plasma/plasmoids/." "$root/usr/share/plasma/plasmoids/"
fi
# Title bars (KWin Aurorae themes) and the default that selects them
if [ -d "$share/aurorae/themes" ]; then
	install -d "$root/usr/share/aurorae/themes"
	cp -R "$share/aurorae/themes/." "$root/usr/share/aurorae/themes/"
fi
install -d "$root/etc/xdg"
# Plasma session environment (startplasma sources these): software pointer on nouveau/simpledrm
install -D -m 644 "$share/plasma-env/portals-gpu.sh" "$root/etc/xdg/plasma-workspace/env/portals-gpu.sh"
printf '[org.kde.kdecoration2]\nlibrary=org.kde.kwin.aurorae\ntheme=__aurorae__svg__Portals\nButtonsOnLeft=M\nButtonsOnRight=IAX\n' > "$root/etc/xdg/kwinrc"

# Task Manager on Ctrl+Shift+Esc: Plasma reads X-KDE-Shortcuts from desktop files here
install -d "$root/usr/share/kglobalaccel"
ln -s ../applications/portals-taskmgr.desktop "$root/usr/share/kglobalaccel/portals-taskmgr.desktop"

# Terminal: a plain command name for x-terminal-emulator and KDE
printf '#!/bin/sh\nexec portals terminal "$@"\n' > "$root/usr/bin/portals-terminal"
chmod 755 "$root/usr/bin/portals-terminal"

# Dimensions, the web browser: its command (also x-www-browser), icon and the
# bundled extensions (users add their own in ~/.local/share/dimensions/extensions)
printf '#!/bin/sh\nexec portals dimensions "$@"\n' > "$root/usr/bin/dimensions"
chmod 755 "$root/usr/bin/dimensions"
install -D -m 644 "$share/dimensions/portals-dimensions.svg" \
	"$root/usr/share/icons/hicolor/scalable/apps/portals-dimensions.svg"
for icon in "$share"/icons/*.svg; do
	install -D -m 644 "$icon" "$root/usr/share/icons/hicolor/scalable/apps/${icon##*/}"
done
install -d "$root/usr/share/portals/dimensions"
cp -R "$share/dimensions/extensions" "$root/usr/share/portals/dimensions/"

if [ -d "$share/sddm/themes" ]; then
	install -d "$root/usr/share/sddm/themes"
	cp -R "$share/sddm/themes/." "$root/usr/share/sddm/themes/"
fi
# Portals shell (taskbar, Start, Quick Settings) for the "Portals (preview)" session.
# portals-compositor starts it; the user unit is for systemd-managed sessions.
install -d "$root/usr/share/portals/shell"
cp -R "$share/shell/qml" "$root/usr/share/portals/shell/"
install -D -m 644 "$share/shell/systemd/portals-shell.service" "$root/usr/lib/systemd/user/portals-shell.service"
# Install Portals window (portals os-install): its Qt Quick screens
install -d "$root/usr/share/portals/osinstall"
cp -R "$share/osinstall/qml" "$root/usr/share/portals/osinstall/"
# Sign-in screen (portals-login) replaces SDDM; SDDM stays installed as a fallback
install -D -m 755 "$share/login/portals-login" "$root/usr/sbin/portals-login"
install -D -m 755 "$share/login/portals-login-greeter" "$root/usr/libexec/portals-login-greeter"
install -D -m 644 "$share/login/systemd/portals-login.service" "$root/usr/lib/systemd/system/portals-login.service"
for f in "$share"/login/pam.d/*; do
	install -D -m 644 "$f" "$root/etc/pam.d/$(basename "$f")"
done
install -d "$root/usr/share/portals/login"
cp -R "$share/login/greeter" "$root/usr/share/portals/login/"
install -m 644 "$share/login/login.conf" "$root/usr/share/portals/login/login.conf"

# Network service (portals-netd). Installed disabled while NetworkManager is the
# default: sudo portals net use portals  (back: sudo portals net use networkmanager)
install -D -m 755 "$share/net/portals-netd" "$root/usr/sbin/portals-netd"
install -D -m 644 "$share/net/portals-netd.service" "$root/usr/lib/systemd/system/portals-netd.service"
install -D -m 644 "$share/net/netd.conf" "$root/usr/share/portals/net/netd.conf"

# Bluetooth service (portals-bluetooth). Installed disabled while BlueZ is the
# default: sudo portals bt use portals  (back: sudo portals bt use bluez)
install -D -m 755 "$share/bt/portals-bluetooth" "$root/usr/sbin/portals-bluetooth"
install -D -m 644 "$share/bt/portals-bluetooth.service" "$root/usr/lib/systemd/system/portals-bluetooth.service"
install -D -m 644 "$share/bt/bt.conf" "$root/usr/share/portals/bt/bt.conf"

# Timers
for kind in system user; do
	for f in "$share/systemd/$kind"/*; do
		[ -f "$f" ] || continue
		install -D -m 644 "$f" "$root/usr/lib/systemd/$kind/$(basename "$f")"
	done
done
# Environment generator for user sessions: software mouse pointer where KWin's hardware one is invisible
install -D -m 755 "$share/systemd/user-environment-generators/60-portals-cursor" \
	"$root/usr/lib/systemd/user-environment-generators/60-portals-cursor"

install -d "$root/usr/share/portals/profiles"
install -d "$root/var/lib/portals/capsules"

# Normalise permissions of copied trees (files 644, folders 755, scripts 755).
find "$root/usr/share" -type d -exec chmod 755 {} +
find "$root/usr/share" -type f -exec chmod 644 {} +
chmod 755 "$root/usr/share/portals/theme/make-wallpaper.py"
find "$root" -name __pycache__ -prune -exec rm -rf {} +

# Start-up look: splash, boot menu, Advanced startup (sourced; needs $share and $root)
# shellcheck disable=SC1091
. "$share/grub/build-deb-boot.sh"

# Updates: the tested Debian base pin and its apt settings
install -D -m 644 "$share/apt/base-snapshot" "$root/usr/share/portals/base-snapshot"
for f in "$share"/apt/apt.conf.d/*; do
	install -D -m 644 "$f" "$root/etc/apt/apt.conf.d/$(basename "$f")"
done
# Portals packages (portals pkg): trusted repository keys, the apt guard, and
# the runner for actions recorded while an image was built.
base=$here/../base
install -d "$root/usr/share/portals/pkg/keys"
for f in "$base"/keys/*.pem; do
	if [ -f "$f" ] && grep -q 'BEGIN PUBLIC KEY' "$f"; then
		install -m 644 "$f" "$root/usr/share/portals/pkg/keys/"
	fi
done
if [ -d "$base/integration" ]; then
	install -D -m 644 "$base/integration/50portals-pkg-guard" "$root/etc/apt/apt.conf.d/50portals-pkg-guard"
	install -D -m 644 "$base/integration/portals-pkg-deferred.service" "$root/usr/lib/systemd/system/portals-pkg-deferred.service"
fi
# Let administrators run Portals updates without retyping the password each time
install -D -m 644 /dev/stdin "$root/usr/share/polkit-1/rules.d/50-portals-update.rules" <<'RULES'
polkit.addRule(function (action, subject) {
    if (action.id == "org.freedesktop.policykit.exec" &&
        action.lookup("program") == "/usr/bin/portals" && subject.isInGroup("sudo")) {
        return polkit.Result.AUTH_ADMIN_KEEP;
    }
});
RULES

mkdir -p "$root/DEBIAN"
printf '/etc/pam.d/portals-login\n/etc/pam.d/portals-login-autologin\n/etc/pam.d/portals-login-greeter\n' > "$root/DEBIAN/conffiles"
cat > "$root/DEBIAN/control" <<EOF
Package: portals
Version: $version
Architecture: all
Maintainer: Portals project <portals@example.invalid>
Depends: python3 (>= 3.11), icoutils, python3-pil, libnotify-bin, desktop-file-utils, xdg-utils, policykit-1 | pkexec, python3-pyside6.qtwidgets, python3-pyside6.qtgui, python3-pyside6.qtcore, python3-pyside6.qtsvg, libglib2.0-bin, xdg-user-dirs, python3-pyte, python3-psutil, btrfs-progs, snapper, python3-pyside6.qtqml, python3-pyside6.qtquick, python3-pyside6.qtnetwork, qml6-module-qtquick, qml6-module-qtquick-controls, qml6-module-qtquick-templates, qml6-module-qtqml-workerscript, libpam0g, libpam-systemd, util-linux, openssl, qt6-svg-plugins, python3-pyside6.qtwebenginecore, python3-pyside6.qtwebenginewidgets, python3-pyside6.qtwebchannel
Recommends: vulkan-tools, portals-splash, portals-term-core, portals-launch, wireplumber, network-manager, wpasupplicant, bluez, power-profiles-daemon, accountsservice, portals-bootmgr, kwin-wayland, python3-pyside6.qtdbus, qml6-module-qtquick-effects, liblayershellqtinterface6, qt6-wayland, qml6-module-qtquick-layouts, qml6-module-qtquick-window, qml6-module-qtqml-models, fonts-inter, pulseaudio-utils, rfkill, portals-compositor, portals-audio, libasound2-plugins, ca-certificates
Replaces: portals-run (<< 0.2)
Breaks: portals-run (<< 0.2)
Provides: portals-run (= $version)
Section: otherosfs
Priority: optional
Description: Portals: run Windows programs in capsules
 The portals command installs Windows programs (.exe and .msi installers)
 into their own Wine folders ("capsules"), adds them to the Start menu, runs
 them, and removes them again. It also keeps Portals and its Windows runtime
 up to date and switches the Portals Autumn look between light and dark.
 .
 The old portals-run and portals-install commands are kept as links.
 .
 Also contains Dimensions, the Portals web browser (QtWebEngine), with its
 own ad and tracker blocker.
EOF

# Re-apply the desktop change when Plasma updates its shell defaults.
cat > "$root/DEBIAN/triggers" <<'EOF'
interest-noawait /usr/share/plasma/shells/org.kde.plasma.desktop/contents/defaults
activate-noawait update-initramfs
EOF

cat > "$root/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
VERSION='$version'
EOF
cat >> "$root/DEBIAN/postinst" <<'EOF'
shell=/usr/share/plasma/shells/org.kde.plasma.desktop/contents/defaults
wallpaper=/usr/share/wallpapers/PortalsAutumn
stamp=/var/lib/portals/wallpaper-version

# The plain desktop (no icons, no files) instead of the folder view.
# Diverted so Plasma updates keep our copy.
desktop_without_icons() {
	[ -f "$shell" ] || [ -f "$shell.distrib" ] || return 0
	holder=$(dpkg-divert --listpackage "$shell" || true)
	if [ "$holder" = LOCAL ]; then
		# Made by the older ISO hook; take it over.
		dpkg-divert --quiet --local --rename --remove "$shell"
		holder=
	fi
	if [ -z "$holder" ]; then
		dpkg-divert --quiet --package portals --rename \
			--divert "$shell.distrib" --add "$shell"
	fi
	if [ -f "$shell.distrib" ]; then
		sed 's/^Containment=org\.kde\.plasma\.folder$/Containment=org.kde.desktopcontainment/' \
			"$shell.distrib" > "$shell.portals-new"
		mv "$shell.portals-new" "$shell"
	fi
}

if [ "$1" = triggered ]; then
	desktop_without_icons
	exit 0
fi

[ "$1" = configure ] || exit 0

chmod 1777 /var/lib/portals/capsules
if command -v update-desktop-database >/dev/null 2>&1; then
	update-desktop-database -q /usr/share/applications || true
fi

# Wallpaper: drawn once per package version (takes a few seconds).
if [ "$(cat "$stamp" 2>/dev/null || true)" != "$VERSION" ] || [ ! -d "$wallpaper" ]; then
	if python3 /usr/share/portals/theme/make-wallpaper.py "$wallpaper"; then
		mkdir -p /var/lib/portals
		echo "$VERSION" > "$stamp"
	else
		echo "portals: could not draw the wallpaper" >&2
	fi
fi

desktop_without_icons

# Login screen
if [ -d /usr/share/sddm/themes/portals ]; then
	mkdir -p /etc/sddm.conf.d
	printf '[Theme]\nCurrent=portals\n' > /etc/sddm.conf.d/20-portals-theme.conf
elif [ -d /usr/share/sddm/themes/breeze ]; then
	printf '[General]\nbackground=%s\n' "$wallpaper/contents/images_dark/3840x2160.png" \
		> /usr/share/sddm/themes/breeze/theme.conf.user
fi

# Lock screen: KDE's screen locker loads it from the Plasma desktop shell package,
# not the look-and-feel package. Link ours in, diverting KDE's files of the same
# name so upgrades of plasma-desktop leave them alone. postrm puts them back.
lock_src=/usr/share/plasma/look-and-feel/org.portals.autumn.desktop/contents/lockscreen
lock_dst=/usr/share/plasma/shells/org.kde.plasma.desktop/contents/lockscreen
if [ -f "$lock_src/LockScreen.qml" ] && [ -d "$lock_dst" ]; then
	mkdir -p /var/lib/portals
	: > /var/lib/portals/lockscreen-files
	for f in "$lock_src"/*; do
		name=$(basename "$f")
		target="$lock_dst/$name"
		if [ -d "$target" ] && [ ! -L "$target" ]; then
			continue   # never replace a real KDE folder
		fi
		if [ -e "$target" ] && [ ! -L "$target" ] && \
			[ "$(dpkg-divert --listpackage "$target" || true)" != portals ]; then
			dpkg-divert --quiet --package portals --rename --divert "$target.distrib" --add "$target"
		fi
		ln -sfn "$f" "$target"
		echo "$name" >> /var/lib/portals/lockscreen-files
	done
fi

# Terminal as the system's terminal
if command -v update-alternatives >/dev/null 2>&1; then
	update-alternatives --install /usr/bin/x-terminal-emulator x-terminal-emulator \
		/usr/bin/portals-terminal 45 >/dev/null 2>&1 || true
	# Dimensions as the system's web browser (firefox-esr registers 70)
	update-alternatives --install /usr/bin/x-www-browser x-www-browser \
		/usr/bin/dimensions 80 >/dev/null 2>&1 || true
fi

# Timers. Works in a chroot too (only creates links); never fails the install.
rm -f /etc/systemd/system/timers.target.wants/portals-runtime-update.timer \
	/etc/systemd/user/graphical-session.target.wants/portals-theme-auto.timer
if command -v systemctl >/dev/null 2>&1; then
	systemctl --global enable portals-theme.timer portals-prewarm.timer >/dev/null 2>&1 || true
	systemctl enable portals-update.timer >/dev/null 2>&1 || true
	# Windows-style updates: install at restart, check the next start, roll back if needed
	systemctl enable portals-offline-update.service portals-update-bootcheck.service portals-pkg-deferred.service \
		portals-update-confirm.service portals-update-health.timer >/dev/null 2>&1 || true
	systemctl --global enable portals-update-notify.path portals-update-notify.timer >/dev/null 2>&1 || true
	if [ -d /run/systemd/system ]; then
		systemctl daemon-reload >/dev/null 2>&1 || true
	fi
fi

# Sign-in screen: portals-login instead of SDDM (SDDM stays installed).
#   sudo portals-login use sddm      back to SDDM
#   sudo portals-login use portals   portals-login again
if ! getent passwd portals-login >/dev/null; then
	useradd --system --user-group --home-dir /var/lib/portals-login --shell /usr/sbin/nologin \
		--comment "Portals sign-in screen" portals-login
fi
for g in video render input; do
	if getent group "$g" >/dev/null; then usermod -a -G "$g" portals-login || true; fi
done
install -d -o portals-login -g portals-login -m 750 /var/lib/portals-login
mkdir -p /etc/portals /var/lib/portals
[ -e /etc/portals/login.conf ] || cp /usr/share/portals/login/login.conf /etc/portals/login.conf
# Switch only once (first install); a later choice of the administrator is kept.
if [ ! -e /var/lib/portals/login-switched ] && command -v systemctl >/dev/null 2>&1; then
	/usr/sbin/portals-login use portals >/dev/null 2>&1 || true
	touch /var/lib/portals/login-switched
fi

# Network service: its settings and the root-only folder of saved Wi-Fi
# networks. The service stays disabled until: sudo portals net use portals
mkdir -p /etc/portals/net /var/lib/portals/net
install -d -m 700 /etc/portals/net/connections
[ -e /etc/portals/net/netd.conf ] || cp /usr/share/portals/net/netd.conf /etc/portals/net/netd.conf

# Bluetooth service: its settings and the root-only folder of paired devices
# (with their keys). Stays disabled until: sudo portals bt use portals
mkdir -p /etc/portals/bt
install -d -m 700 /var/lib/portals/bt
[ -e /etc/portals/bt/bt.conf ] || cp /usr/share/portals/bt/bt.conf /etc/portals/bt/bt.conf

# Part of the portals postinst ("configure"): start-up look.
# Pictures and fonts for the splash and the boot menu, drawn from the
# Portals logo (Pillow; grub-mkfont for the menu fonts when present).
if ! portals boot assets plymouth /usr/share/plymouth/themes/portals; then
	echo "portals: could not draw the start-up screen" >&2
fi
if ! portals boot assets grub /usr/share/portals/grub/theme; then
	echo "portals: could not draw the boot menu" >&2
fi

# Plymouth (only if installed; Portals normally uses portals-splash, which
# stays off while Plymouth is installed): our theme as the default (the
# initramfs is rebuilt by the update-initramfs trigger in DEBIAN/triggers).
if [ -f /usr/share/plymouth/themes/portals/logo-128.png ] && [ -x /usr/sbin/plymouthd ]; then
	if command -v plymouth-set-default-theme >/dev/null 2>&1; then
		plymouth-set-default-theme portals || true
	else
		mkdir -p /etc/plymouth
		if [ -f /etc/plymouth/plymouthd.conf ] && grep -q '^Theme=' /etc/plymouth/plymouthd.conf; then
			sed -i 's/^Theme=.*/Theme=portals/' /etc/plymouth/plymouthd.conf
		else
			printf '[Daemon]\nTheme=portals\n' >> /etc/plymouth/plymouthd.conf
		fi
	fi
fi

# Boot-menu helpers. Works in a chroot too (only creates links).
if command -v systemctl >/dev/null 2>&1; then
	systemctl enable portals-boot-ok.service portals-grub-snapshots.path \
		portals-grub-snapshots.service >/dev/null 2>&1 || true
fi

# Installed systems only: the live image has no grub.cfg (the installer runs
# update-grub itself).
if [ -f /boot/grub/grub.cfg ] && command -v update-grub >/dev/null 2>&1; then
	update-grub >/dev/null 2>&1 || echo "portals: update-grub failed" >&2
fi
exit 0
EOF

cat > "$root/DEBIAN/prerm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = remove ] && [ -x /usr/sbin/portals-login ] && [ -e /usr/lib/systemd/system/sddm.service ]; then
	/usr/sbin/portals-login use sddm >/dev/null 2>&1 || true
fi
# Network: hand the network back to NetworkManager before portals-netd goes away.
if [ "$1" = remove ] && command -v systemctl >/dev/null 2>&1 && \
	systemctl -q is-enabled portals-netd.service 2>/dev/null; then
	if [ -e /usr/lib/systemd/system/NetworkManager.service ]; then
		portals net use networkmanager >/dev/null 2>&1 || true
	else
		systemctl disable portals-netd.service >/dev/null 2>&1 || true
	fi
fi
# Bluetooth: hand it back to BlueZ (with the devices paired meanwhile) first.
if [ "$1" = remove ] && command -v systemctl >/dev/null 2>&1 && \
	systemctl -q is-enabled portals-bluetooth.service 2>/dev/null; then
	if [ -e /usr/lib/systemd/system/bluetooth.service ]; then
		portals bt use bluez >/dev/null 2>&1 || true
	else
		systemctl disable portals-bluetooth.service >/dev/null 2>&1 || true
	fi
fi
if [ "$1" = remove ] && command -v update-alternatives >/dev/null 2>&1; then
	update-alternatives --remove x-terminal-emulator /usr/bin/portals-terminal >/dev/null 2>&1 || true
	update-alternatives --remove x-www-browser /usr/bin/dimensions >/dev/null 2>&1 || true
fi
if [ "$1" = remove ] && command -v systemctl >/dev/null 2>&1; then
	if [ -d /run/systemd/system ]; then
		systemctl stop portals-update.timer >/dev/null 2>&1 || true
	fi
	systemctl disable portals-update.timer >/dev/null 2>&1 || true
	systemctl --global disable portals-theme.timer portals-prewarm.timer >/dev/null 2>&1 || true
fi
exit 0
EOF

cat > "$root/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
shell=/usr/share/plasma/shells/org.kde.plasma.desktop/contents/defaults
case "$1" in
remove | purge)
	# Part of the portals postrm (remove|purge): undo the start-up look.
	rm -f /usr/share/plymouth/themes/portals/*.png
	rmdir /usr/share/plymouth/themes/portals 2>/dev/null || true
	rm -f /usr/share/portals/grub/theme/*.png /usr/share/portals/grub/theme/*.pf2
	rm -f /boot/grub/portals-snapshots.cfg
	if [ -f /etc/plymouth/plymouthd.conf ] && grep -q '^Theme=portals$' /etc/plymouth/plymouthd.conf; then
		sed -i '/^Theme=portals$/d' /etc/plymouth/plymouthd.conf
	fi
	if [ -f /boot/grub/grub.cfg ] && command -v update-grub >/dev/null 2>&1; then
		update-grub >/dev/null 2>&1 || true
	fi
	if [ "$(dpkg-divert --listpackage "$shell" || true)" = portals ]; then
		rm -f "$shell"
		dpkg-divert --quiet --package portals --rename \
			--divert "$shell.distrib" --remove "$shell"
	fi
	lock_dst=/usr/share/plasma/shells/org.kde.plasma.desktop/contents/lockscreen
	if [ -f /var/lib/portals/lockscreen-files ]; then
		while read -r name; do
			target="$lock_dst/$name"
			[ -L "$target" ] && rm -f "$target"
			if [ "$(dpkg-divert --listpackage "$target" || true)" = portals ]; then
				dpkg-divert --quiet --package portals --rename --divert "$target.distrib" --remove "$target"
			fi
		done < /var/lib/portals/lockscreen-files
		rm -f /var/lib/portals/lockscreen-files
	fi
	rm -f /etc/sddm.conf.d/20-portals-theme.conf
	if grep -qs PortalsAutumn /usr/share/sddm/themes/breeze/theme.conf.user; then
		rm -f /usr/share/sddm/themes/breeze/theme.conf.user
	fi
	if command -v update-desktop-database >/dev/null 2>&1; then
		update-desktop-database -q /usr/share/applications || true
	fi
	;;
esac
if [ "$1" = purge ]; then
	rm -rf /usr/share/wallpapers/PortalsAutumn /var/cache/portals
	rm -f /var/lib/portals/wallpaper-version /var/lib/portals/update-state.json
	# portals-netd: leases, and the saved Wi-Fi networks (with their passwords)
	rm -rf /var/lib/portals/net /etc/portals/net
	# portals-bluetooth: paired devices (with their keys) and settings
	rm -rf /var/lib/portals/bt /etc/portals/bt
fi
exit 0
EOF
chmod 755 "$root/DEBIAN/postinst" "$root/DEBIAN/prerm" "$root/DEBIAN/postrm"

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals_${version}_all.deb"
