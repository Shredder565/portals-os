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
printf '[org.kde.kdecoration2]\nlibrary=org.kde.kwin.aurorae\ntheme=__aurorae__svg__Portals\nButtonsOnLeft=M\nButtonsOnRight=IAX\n' > "$root/etc/xdg/kwinrc"

# Task Manager on Ctrl+Shift+Esc: Plasma reads X-KDE-Shortcuts from desktop files here
install -d "$root/usr/share/kglobalaccel"
ln -s ../applications/portals-taskmgr.desktop "$root/usr/share/kglobalaccel/portals-taskmgr.desktop"

# Terminal: a plain command name for x-terminal-emulator and KDE
printf '#!/bin/sh\nexec portals terminal "$@"\n' > "$root/usr/bin/portals-terminal"
chmod 755 "$root/usr/bin/portals-terminal"

if [ -d "$share/sddm/themes" ]; then
	install -d "$root/usr/share/sddm/themes"
	cp -R "$share/sddm/themes/." "$root/usr/share/sddm/themes/"
fi

# Timers
for kind in system user; do
	for f in "$share/systemd/$kind"/*; do
		install -D -m 644 "$f" "$root/usr/lib/systemd/$kind/$(basename "$f")"
	done
done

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
cat > "$root/DEBIAN/control" <<EOF
Package: portals
Version: $version
Architecture: all
Maintainer: Portals project <portals@example.invalid>
Depends: python3 (>= 3.11), icoutils, python3-pil, libnotify-bin, desktop-file-utils, xdg-utils, policykit-1 | pkexec, python3-pyside6.qtwidgets, python3-pyside6.qtgui, python3-pyside6.qtcore, python3-pyside6.qtsvg, libglib2.0-bin, xdg-user-dirs, python3-pyte, python3-psutil, btrfs-progs, snapper, plymouth
Recommends: vulkan-tools, plymouth-label, portals-term-core, portals-launch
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
fi

# Timers. Works in a chroot too (only creates links); never fails the install.
rm -f /etc/systemd/system/timers.target.wants/portals-runtime-update.timer \
	/etc/systemd/user/graphical-session.target.wants/portals-theme-auto.timer
if command -v systemctl >/dev/null 2>&1; then
	systemctl --global enable portals-theme.timer portals-prewarm.timer >/dev/null 2>&1 || true
	systemctl enable portals-update.timer >/dev/null 2>&1 || true
	# Windows-style updates: install at restart, check the next start, roll back if needed
	systemctl enable portals-offline-update.service portals-update-bootcheck.service \
		portals-update-confirm.service portals-update-health.timer >/dev/null 2>&1 || true
	systemctl --global enable portals-update-notify.path portals-update-notify.timer >/dev/null 2>&1 || true
	if [ -d /run/systemd/system ]; then
		systemctl daemon-reload >/dev/null 2>&1 || true
	fi
fi

# Part of the portals postinst ("configure"): start-up look.
# Pictures and fonts for the splash and the boot menu, drawn from the
# Portals logo (Pillow; grub-mkfont for the menu fonts when present).
if ! portals boot assets plymouth /usr/share/plymouth/themes/portals; then
	echo "portals: could not draw the start-up screen" >&2
fi
if ! portals boot assets grub /usr/share/portals/grub/theme; then
	echo "portals: could not draw the boot menu" >&2
fi

# Plymouth: our theme as the default (the initramfs is rebuilt by the
# update-initramfs trigger in DEBIAN/triggers).
if [ -f /usr/share/plymouth/themes/portals/logo-128.png ]; then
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
if [ "$1" = remove ] && command -v update-alternatives >/dev/null 2>&1; then
	update-alternatives --remove x-terminal-emulator /usr/bin/portals-terminal >/dev/null 2>&1 || true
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
fi
exit 0
EOF
chmod 755 "$root/DEBIAN/postinst" "$root/DEBIAN/prerm" "$root/DEBIAN/postrm"

mkdir -p "$out"
dpkg-deb --root-owner-group --build "$root" "$out/portals_${version}_all.deb"
