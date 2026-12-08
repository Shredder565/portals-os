#!/bin/sh
# Bring an existing Portals install up to date without reinstalling: installs
# the newest `portals` program (Windows app tools, Portals Apps, Portals
# Settings, updates, Start menu, login screen and look) and applies the look to
# the account that ran sudo.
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

echo "1/3 Downloading the newest portals program"
dir=$(mktemp -d)
python3 - "$dir" <<'PY'
import json, re, sys, urllib.request
req = urllib.request.Request("https://api.github.com/repos/Shredder565/portals-os/releases?per_page=50",
                             headers={"User-Agent": "portals-apply-look"})
rels = [r for r in json.load(urllib.request.urlopen(req, timeout=60))
        if re.fullmatch(r"portals-\d+", r["tag_name"])]
if not rels:
    sys.exit("no portals release found")
rel = max(rels, key=lambda r: int(r["tag_name"].split("-")[1]))
asset = next(a for a in rel["assets"] if a["name"].endswith("_all.deb"))
print(f"   {rel['tag_name']}: {asset['name']}")
urllib.request.urlretrieve(asset["browser_download_url"], f"{sys.argv[1]}/{asset['name']}")
PY

echo "2/3 Installing it (this also adds Firefox and the Qt libraries it needs)"
apt-get update
apt-get install -y firefox-esr "$dir"/portals_*_all.deb
rm -rf "$dir"

echo "3/3 Applying the look to $user"
uid=$(id -u "$user")
run_as_user() {
	sudo -u "$user" env XDG_RUNTIME_DIR="/run/user/$uid" \
		DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$uid/bus" "$@"
}
run_as_user kwriteconfig6 --file kdeglobals --group General --key ColorScheme PortalsAutumnLight || true
run_as_user lookandfeeltool --apply org.portals.autumn.desktop --resetLayout ||
	echo "Could not apply the layout now; log out and back in."
run_as_user systemctl --user daemon-reload || true
run_as_user portals theme || true

echo
echo "Done. Log out and back in to see the new Start menu, login screen and look."
echo "New: Portals Apps and Portals Settings are in the Start menu."
