# shellcheck shell=sh disable=SC2154
# Sourced by build-deb.sh (needs $share and $root): the start-up files.
# Source it AFTER build-deb.sh normalises /usr/share permissions, because the
# initramfs-tools scripts below must stay executable.
#
#   Plymouth theme     /usr/share/plymouth/themes/portals/
#   GRUB settings      /etc/default/grub.d/portals.cfg
#   GRUB scripts       /etc/grub.d/01_portals_menu, /etc/grub.d/42_portals_snapshots,
#                      /etc/grub.d/43_portals_windows
#   GRUB theme         /usr/share/portals/grub/theme/theme.txt
#   systemd units      portals-boot-ok.service, portals-grub-snapshots.{path,service}
#   initramfs-tools    hooks/ and scripts/local-bottom/portals-snapshot
# The pictures and fonts are made by postinst (postinst-boot.sh).

install -D -m 644 "$share/plymouth/portals/portals.plymouth" \
	"$root/usr/share/plymouth/themes/portals/portals.plymouth"
install -D -m 644 "$share/plymouth/portals/portals.script" \
	"$root/usr/share/plymouth/themes/portals/portals.script"
install -D -m 644 "$share/grub/default/portals.cfg" "$root/etc/default/grub.d/portals.cfg"
install -D -m 755 "$share/grub/grub.d/01_portals_menu" "$root/etc/grub.d/01_portals_menu"
install -D -m 755 "$share/grub/grub.d/42_portals_snapshots" "$root/etc/grub.d/42_portals_snapshots"
install -D -m 755 "$share/grub/grub.d/43_portals_windows" "$root/etc/grub.d/43_portals_windows"
install -D -m 644 "$share/grub/theme/theme.txt" "$root/usr/share/portals/grub/theme/theme.txt"
for f in "$share"/grub/systemd/*; do
	install -D -m 644 "$f" "$root/usr/lib/systemd/system/$(basename "$f")"
done
install -D -m 755 "$share/grub/initramfs-tools/hooks/portals-snapshot" \
	"$root/usr/share/initramfs-tools/hooks/portals-snapshot"
install -D -m 755 "$share/grub/initramfs-tools/scripts/local-bottom/portals-snapshot" \
	"$root/usr/share/initramfs-tools/scripts/local-bottom/portals-snapshot"
