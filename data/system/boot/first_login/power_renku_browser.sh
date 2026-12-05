#!/bin/sh

# Power Renku opens web pages and links in PowerNet. WebPositive stays
# installed; pick it again in FileTypes (text/html, and the URL types under
# application) to go back.
sig=application/x-vnd.PowerNet
[ -x /boot/system/apps/PowerNet/powernet ] || exit 0

for type in text/html application/xhtml+xml \
		application/x-vnd.Be.URL.http application/x-vnd.Be.URL.https; do
	setmime -set $type -preferredAppSig $sig > /dev/dprintf 2>&1
done
