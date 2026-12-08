#!/bin/sh
# Bring an existing Portals install up to the current look (Portals Autumn)
# without reinstalling. Downloads the theme files from GitHub, installs them,
# and applies them to the account that ran sudo.
#
#   sudo sh apply-look.sh
#
# Then log out and back in. In early development: test VMs only.
set -eu

[ "$(id -u)" -eq 0 ] || { echo "Run it with sudo: sudo sh $0" >&2; exit 1; }
user=${SUDO_USER:-}
if [ -z "$user" ] || [ "$user" = root ]; then
	echo "Run it with sudo from your own account." >&2
	exit 1
fi

base=https://raw.githubusercontent.com/Shredder565/portals-os/main/portals-os/config/includes.chroot
files="
usr/share/color-schemes/PortalsAutumnLight.colors
usr/share/color-schemes/PortalsAutumnDark.colors
usr/share/portals/theme/make-wallpaper.py
usr/share/portals/theme/start.svg
usr/share/plasma/look-and-feel/org.portals.autumn.desktop/metadata.json
usr/share/plasma/look-and-feel/org.portals.autumn.desktop/contents/defaults
usr/share/plasma/look-and-feel/org.portals.autumn.desktop/contents/layouts/org.kde.plasma.desktop-layout.js
usr/bin/portals-theme-auto
usr/lib/systemd/user/portals-theme-auto.service
usr/lib/systemd/user/portals-theme-auto.timer
etc/xdg/kdeglobals
"

echo "1/5 Downloading the theme files"
for f in $files; do
	mkdir -p "/$(dirname "$f")"
	python3 -c 'import sys, urllib.request; urllib.request.urlretrieve(sys.argv[1], sys.argv[2])' "$base/$f" "/$f.new"
	mv "/$f.new" "/$f"
done
chmod 755 /usr/bin/portals-theme-auto

echo "2/5 Installing Firefox and the wallpaper tools"
apt-get install -y firefox-esr python3-pil

echo "3/5 Drawing the wallpaper"
python3 /usr/share/portals/theme/make-wallpaper.py /usr/share/wallpapers/PortalsAutumn

echo "4/5 Turning off desktop icons, light/dark switching, login screen"
shell=/usr/share/plasma/shells/org.kde.plasma.desktop/contents/defaults
if [ -f "$shell" ] && ! dpkg-divert --list "$shell" | grep -q local; then
	dpkg-divert --quiet --local --rename --add "$shell"
fi
if [ -f "$shell.distrib" ]; then
	sed 's/^Containment=org\.kde\.plasma\.folder$/Containment=org.kde.desktopcontainment/' "$shell.distrib" > "$shell"
fi
systemctl --global enable portals-theme-auto.timer
if [ -d /usr/share/sddm/themes/breeze ]; then
	printf '[General]\nbackground=/usr/share/wallpapers/PortalsAutumn/contents/images_dark/3840x2160.png\n' \
		> /usr/share/sddm/themes/breeze/theme.conf.user
fi

echo "5/5 Applying the look to $user"
uid=$(id -u "$user")
run_as_user() {
	sudo -u "$user" env XDG_RUNTIME_DIR="/run/user/$uid" \
		DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$uid/bus" "$@"
}
run_as_user kwriteconfig6 --file kdeglobals --group General --key ColorScheme PortalsAutumnLight || true
run_as_user lookandfeeltool --apply org.portals.autumn.desktop --resetLayout ||
	echo "Could not apply the layout now; it is applied for new accounts. Log out and back in."
run_as_user /usr/bin/portals-theme-auto || true

echo
echo "Done. Log out and back in to see the whole new look."
