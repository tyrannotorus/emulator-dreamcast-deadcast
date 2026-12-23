#!/bin/sh
# Deadcast for NextUI on the TrimUI Brick (tg5040) and the Anbernic H700 handhelds (h700). NextUI passes the
# game picked in Roms: a disc (.chd, .gdi, .cdi) or an .m3u naming one.
PAK_DIR="$(cd "$(dirname "$0")" && pwd)"
PAK_NAME="$(basename "$PAK_DIR")"
PAK_NAME="${PAK_NAME%.*}"

rm -f "$LOGS_PATH/$PAK_NAME.txt"
exec >>"$LOGS_PATH/$PAK_NAME.txt" 2>&1
echo "$0" "$@"
cd "$PAK_DIR" || exit 1

ROM="$1"
case "$ROM" in
*.m3u | *.M3U)
	# the first disc listed, relative to the playlist's folder unless absolute
	DISC="$(tr -d '\r' <"$ROM" | grep -v '^[[:space:]]*$' | grep -v '^#' | head -n 1)"
	case "$DISC" in
	/*) ;;
	*) DISC="$(dirname "$ROM")/$DISC" ;;
	esac
	;;
*)
	DISC="$ROM"
	;;
esac
if [ ! -f "$DISC" ]; then
	echo "Deadcast: no disc at $DISC"
	exit 1
fi

# Settings, mappings, VMUs and save states are kept in DEADCAST_HOME. The BIOS is read from the pak's
# own bios/ first, then from the firmware's Bios/DC; a missing one is shown on the screen.
export DEADCAST_HOME="$USERDATA_PATH/DC-DEADCAST"
export HOME="$DEADCAST_HOME"
mkdir -p "$DEADCAST_HOME/mappings" "$PAK_DIR/bios"
export DEADCAST_BIOS_PATH="$PAK_DIR/bios:$BIOS_PATH/DC"

# The default settings, on the first run. The default controls are read from the pak's mappings/ (Flycast names a
# mapping after the pad: the Brick's controls appear as an Xbox 360 pad, the H700's as ANBERNIC-keys) while
# DEADCAST_HOME/mappings has none saved.
if [ ! -f "$DEADCAST_HOME/emu.cfg" ]; then
	cp "$PAK_DIR/config/emu.cfg" "$DEADCAST_HOME/emu.cfg"
fi
# Up to 1.3.3 they were copied to DEADCAST_HOME/mappings, where a copy hides the pak's: deleted if its controls are
# still the ones copied (by their checksum). Controls saved as the default since have another mapping_name.
for COPY in "$DEADCAST_HOME/mappings/SDL_Xbox 360 Controller.cfg" "$DEADCAST_HOME/mappings/SDL_ANBERNIC-keys.cfg"; do
	[ -f "$COPY" ] && grep -qE '^mapping_name = Deadcast (Brick|H700)' "$COPY" || continue
	case "$(sed -n 's/^bind[0-9]* = //p' "$COPY" | tr -d '\r' | LC_ALL=C sort | sha256sum)" in
	e9982b39ec5b61f578d599748012d2ca35d972496033808ed4133a7361c730e7* | \
	c16a9ba5b3bf973b0e0a39d84819fd4acf81f9e2ab702476ffa0097fe6b2058e*)
		rm "$COPY" && echo "Deadcast: $COPY deleted: the pak's default controls are used"
		;;
	esac
done
# For the menu: the game's name
export DEADCAST_ROM="$ROM"

cleanup() {
	rm -f /tmp/stay_awake
	[ -n "$CONSOLE_LEVEL" ] && echo "$CONSOLE_LEVEL" >/proc/sys/kernel/printk
	sync
}
trap cleanup EXIT INT TERM HUP QUIT

# no auto sleep while playing
echo 1 >/tmp/stay_awake
# The kernel's messages off the serial console while playing (dmesg still has them): they hold up the display's flip,
# and a weak Wi-Fi link's reconnects stalled frames up to 200 ms
CONSOLE_LEVEL="$(cut -f1 /proc/sys/kernel/printk)"
echo 1 >/proc/sys/kernel/printk || echo "Deadcast: the kernel's console is still on: frames can stall on its messages"
# NextUI starts paks at its performance clock; run at its Auto, as its own emulators do
sh "$SYSTEM_PATH/bin/governor.sh" auto
# the H700: NextUI's display mode, to put back should deadcast be killed before restoring it
[ "$PLATFORM" = h700 ] && FB_GEOMETRY="$(fbset | sed -n 's/^[[:space:]]*geometry //p')"

echo "Deadcast: $DISC"
# exit 86: the game's other core chosen in Options (Emulator or its recomp module): started again, deadcast hosting the
# module when that is the core (ui/src/host.h), as often as the player switches (each exit 86 is a press in a menu)
while :; do
	"$PAK_DIR/deadcast" "$DISC"
	code=$?
	echo "Deadcast: deadcast exited with $code"
	[ "$code" = 86 ] || break
done
# NextUI's display mode again, should deadcast have been killed before restoring it
if [ "$PLATFORM" = h700 ]; then
	[ -n "$FB_GEOMETRY" ] && fbset -g $FB_GEOMETRY
	exit 0
fi
command -v fbset > /dev/null && fbset -g 1024 768 1024 16384 32
# the Brick: the USB ports as they were, should it have been killed with its USB link up (core/deadcast/link.cpp):
# ADB alone on the bottom port, and the port a device again if deadcast made it a host
G=/sys/kernel/config/usb_gadget/g1
if [ -e "$G/configs/c.1/ffs.deadcast" ]; then
	echo >"$G/UDC"
	rm -f "$G/configs/c.1/ffs.deadcast"
	umount /dev/usb-ffs/deadcast
	rmdir /dev/usb-ffs/deadcast "$G/functions/ffs.deadcast"
	sleep 0.3
	[ -n "$(cat "$G/UDC")" ] || ls /sys/class/udc >"$G/UDC"
fi
if [ -f /tmp/deadcast-link-host ]; then
	# reading this file is what switches the port (Allwinner's driver)
	cat /sys/devices/platform/soc/usbc0/usb_device >/dev/null
	rm -f /tmp/deadcast-link-host
fi
# and the top port's 5 V, off while a Brick there ran on its own battery
if [ -f /tmp/deadcast-link-top-off ]; then
	D=/sys/kernel/debug/sunxi_pinctrl
	echo r_pio >$D/dev_name
	echo PL8 >$D/sunxi_pin
	echo 'PL8 1' >$D/data
	rm -f /tmp/deadcast-link-top-off
fi
