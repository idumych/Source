#!/bin/sh

# Power Renku 8 starts in its own theme: Power Theme's Renku (dark) with the
# image's wallpaper, scaled (in ~/config/non-packaged/data/themes), or Renku
# itself without it. Power Theme leaves PowerDesk where it is, along the
# bottom (its settings file in the image). The theme's window borders and controls are built once, as a
# decorator style and a control look on create_default_control_look(), so
# they keep working across updates. Power Theme can go back to Haiku's own
# look with --revert.
# The BeOS R5 world (BeOS 5 Personal Edition's files) for r5world's
# "BeOS R5", unpacked to /boot/r5 in the background.
if [ ! -e /boot/r5 ] && [ -f /boot/home/r5world-tree.zip ]; then
	(cd /boot && unzip -q /boot/home/r5world-tree.zip \
		&& rm /boot/home/r5world-tree.zip) > /dev/dprintf 2>&1 &
fi

powertheme=/boot/system/bin/powertheme
[ -x "$powertheme" ] || exit 0

for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
	ps | grep -q "^/boot/system/Tracker " && break
	sleep 1
done

# all but PowerDesk's place
parts=decorator,controls,colors,fonts,icons,wallpaper
"$powertheme" --apply="Power Renku 8" --parts=$parts > /dev/dprintf 2>&1 \
	|| "$powertheme" --apply="Renku" --parts=$parts > /dev/dprintf 2>&1

# Desktop icons in rows across the top, left to right. Tracker keeps each
# icon's place in its _trk/pinfo_le attribute (hidden flag, the Desktop's
# inode, x, y), written while Tracker is down so that it doesn't save its
# own places over them on quit. The disk takes the first slot, left free,
# and the Trash the first free one after the icons.
launch_roster disable x-vnd.Be-TRAK > /dev/dprintf 2>&1
hey Tracker quit > /dev/dprintf 2>&1
for i in 1 2 3 4 5 6 7 8 9 10; do
	ps | grep -q "^/boot/system/Tracker " || break
	sleep 1
done
if ! ps | grep -q "^/boot/system/Tracker "; then
	python3 - > /dev/dprintf 2>&1 <<'EOF'
import os, struct, subprocess
desktop = os.path.expanduser("~/Desktop")
inode = os.stat(desktop).st_ino
names = ["Welcome to Power Renku 8", "BeOS R5", "Neo98", "PowerAgent",
	"PowerDAW", "PowerDepot", "Powergram", "PowerMesh", "PowerMix", "PowerNet",
	"PowerPage", "PowerPaint", "PowerPlatter", "PowerPlay", "PowerSnip",
	"PowerSnitch", "PowerTheme", "PowerTorrent", "PowerTube", "PowerVM", "Home"]
slots = [(c, r) for r in range(3) for c in range(10)
	if (c, r) != (0, 0)]
value = "/tmp/power_renku_pinfo"
for name, (c, r) in zip(names, slots):
	path = os.path.join(desktop, name)
	if not os.path.lexists(path):
		continue
	with open(value, "wb") as f:
		f.write(struct.pack("<?7xqff", False, inode, 29 + 100 * c, 20 + 88 * r))
	subprocess.run(["addattr", "-P", "-f", value, "-t", "raw",
		"_trk/pinfo_le", path])
os.remove(value)
EOF
fi
launch_roster enable x-vnd.Be-TRAK > /dev/dprintf 2>&1
launch_roster start x-vnd.Be-TRAK > /dev/dprintf 2>&1

# PowerNet opens web pages and links. This comes after the theme: set
# from a first login script before it, it didn't stick. WebPositive stays
# installed; pick it again in FileTypes to go back.
if [ -x /boot/system/apps/PowerNet/powernet ]; then
	for type in text/html application/xhtml+xml \
			application/x-vnd.Be.URL.http application/x-vnd.Be.URL.https; do
		setmime -set $type -preferredAppSig application/x-vnd.PowerNet \
			> /dev/dprintf 2>&1
	done
fi
