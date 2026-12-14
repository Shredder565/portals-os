# Sourced by startplasma (from /etc/xdg/plasma-workspace/env/) before KWin starts.
#
# Some graphics drivers show no mouse pointer, or a frozen one, when KWin uses
# the hardware cursor plane: nouveau (the free NVIDIA driver) and the plain
# firmware framebuffer drivers (simpledrm/efifb) used before or instead of a
# real driver. On those, KWin draws the pointer itself.
# Turn this off with PORTALS_HW_CURSOR=1 in ~/.config/environment.d/.
if [ "${PORTALS_HW_CURSOR:-0}" != 1 ] && [ -z "${KWIN_FORCE_SW_CURSOR:-}" ]; then
	for drv in /sys/class/drm/card*/device/driver; do
		[ -e "$drv" ] || continue
		case "$(basename "$(readlink -f "$drv")")" in
			nouveau|simple-framebuffer|simpledrm|efi-framebuffer|vesa-framebuffer)
				KWIN_FORCE_SW_CURSOR=1
				export KWIN_FORCE_SW_CURSOR
				break ;;
		esac
	done
fi
