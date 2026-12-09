# shellcheck shell=sh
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
