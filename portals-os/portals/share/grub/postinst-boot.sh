# shellcheck shell=sh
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
