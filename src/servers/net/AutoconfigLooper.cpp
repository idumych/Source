/*
 * Copyright 2006-2012, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Alexander von Gluck, kallisti5@unixzen.com
 */


#include "AutoconfigLooper.h"

#include <errno.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <new>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <syslog.h>

#include <NetworkDevice.h>
#include <NetworkInterface.h>
#include <NetworkNotifications.h>

#include <PowerDaemonDefs.h>

#include "DHCPClient.h"
#include "NetServer.h"


static const uint32 kMsgReadyToRun = 'rdyr';
static const uint32 kMsgCheckLinkAfterWake = 'cklw';
static const bigtime_t kWakeLinkTimeout = 10000000LL;
	// 10 seconds
static const bigtime_t kAutoJoinTimeout = 30000000LL;
	// 30 seconds


AutoconfigLooper::AutoconfigLooper(BMessenger target, const char* device)
	: BLooper(device),
	fTarget(target),
	fDevice(device),
	fCurrentClient(NULL),
	fLastMediaStatus(0),
	fJoiningNetwork(false),
	fJoinStarted(0),
	fWakeCheckRunner(NULL)
{
	BMessage ready(kMsgReadyToRun);
	PostMessage(&ready);
}


AutoconfigLooper::~AutoconfigLooper()
{
	delete fWakeCheckRunner;
	_RemoveClient();
}


void
AutoconfigLooper::_RemoveClient()
{
	if (fCurrentClient == NULL)
		return;

	delete fCurrentClient;
	fCurrentClient = NULL;
}


void
AutoconfigLooper::_ConfigureIPv4()
{
	// start with DHCP

	if (fCurrentClient == NULL) {
		fCurrentClient = new DHCPClient(fTarget, fDevice.String());
		AddHandler(fCurrentClient);
	}

	// set IFF_CONFIGURING flag on interface

	BNetworkInterface interface(fDevice.String());
	int32 flags = interface.Flags() & ~IFF_AUTO_CONFIGURED;
	interface.SetFlags(flags | IFF_CONFIGURING);

	if (fCurrentClient->Start() == B_OK)
		return;

	_ConfigureIPv4Failed();
}


void
AutoconfigLooper::_ConfigureIPv4Failed()
{
	_RemoveClient();

	puts("DHCP failed miserably!");

	// DHCP obviously didn't work out, take some default values for now
	// TODO: have a look at zeroconf
	// TODO: this could also be done add-on based

	BNetworkInterface interface(fDevice.String());
	if ((interface.Flags() & IFF_CONFIGURING) == 0) {
		// Someone else configured the interface in the mean time
		return;
	}

	BMessage message(kMsgConfigureInterface);
	message.AddString("device", fDevice.String());
	message.AddBool("auto_configured", true);

	BNetworkAddress link;
	uint8 last = 56;
	if (interface.GetHardwareAddress(link) == B_OK) {
		// choose IP address depending on the MAC address, if available
		uint8* mac = link.LinkLevelAddress();
		last = mac[0] ^ mac[1] ^ mac[2] ^ mac[3] ^ mac[4] ^ mac[5];
		if (last > 253)
			last = 253;
		else if (last == 0)
			last = 1;
	}

	// IANA defined the default autoconfig network (for when a DHCP request
	// fails for some reason) as being 169.254.0.0/255.255.0.0. We are only
	// generating the last octet but we could also use the 2 last octets if
	// wanted.
	char string[64];
	snprintf(string, sizeof(string), "169.254.0.%u", last);

	BMessage address;
	address.AddInt32("family", AF_INET);
	address.AddString("address", string);
	message.AddMessage("address", &address);

	fTarget.SendMessage(&message);
}


void
AutoconfigLooper::_ReadyToRun()
{
	start_watching_network(
		B_WATCH_NETWORK_LINK_CHANGES | B_WATCH_NETWORK_WLAN_CHANGES, this);

	BNetworkInterface interface(fDevice.String());
	if (interface.HasLink()) {
		_ConfigureIPv4();
		//_ConfigureIPv6();	// TODO: router advertisement and dhcpv6

		// Also make sure we don't spuriously try to configure again from
		// a link changed notification that might race us.
		fLastMediaStatus |= IFM_ACTIVE;
	}
}


void
AutoconfigLooper::_NetworkMonitorNotification(BMessage* message)
{
	int32 opcode;
	BString device;
	if (message->FindString("device", &device) != B_OK) {
		if (message->FindString("interface", &device) != B_OK)
			return;

		// TODO: Clean this mess up. Wireless devices currently use their
		// "device_name" in the interface field. First of all the
		// joins/leaves/scans should be device, not interface specific, so
		// the field should be changed. Then the device_name as seen by the
		// driver is missing the "/dev" part, as it is a relative path within
		// "/dev". On the other hand the net stack uses names that include
		// "/dev" as it uses them to open the fds, hence a full absolute path.
		// Note that the wpa_supplicant does the same workaround as we do here
		// to build an interface name, so that has to be changed as well when
		// this is fixed.
		device.Prepend("/dev/");
	}

	if (device != fDevice || message->FindInt32("opcode", &opcode) != B_OK)
		return;

	switch (opcode) {
		case B_NETWORK_DEVICE_LINK_CHANGED:
		{
			int32 media;
			if (message->FindInt32("media", &media) != B_OK)
				break;

			if ((fLastMediaStatus & IFM_ACTIVE) == 0 && (media & IFM_ACTIVE) != 0) {
				// Reconfigure the interface when we have a link again; a
				// client that has a lease only checks that it still holds.
				if (fCurrentClient == NULL
					|| fCurrentClient->Reconfirm() != B_OK) {
					_ConfigureIPv4();
				}
				//_ConfigureIPv6();	// TODO: router advertisement and dhcpv6
			} else if ((media & IFM_ACTIVE) == 0) {
				// Keep the client and its lease: the link usually comes back
				// on the same network, after a wake from a suspend to RAM for
				// instance. Deleting the client would release the lease
				// while the interface keeps the address.
				// A lost link may be re-joined on the next scan.
				if ((fLastMediaStatus & IFM_ACTIVE) != 0)
					fJoiningNetwork = false;
			}

			fLastMediaStatus = media;
			break;
		}

		case B_NETWORK_WLAN_SCANNED:
		{
			if ((fLastMediaStatus & IFM_ACTIVE) != 0
				|| (fJoiningNetwork
					&& system_time() - fJoinStarted < kAutoJoinTimeout)) {
				// We already have a link or are already joining.
				break;
			}

			// One attempt in flight; if it has not produced a link within
			// kAutoJoinTimeout (wrong network, supplicant gave up, ...),
			// the next scan notification retries.
			fJoiningNetwork = true;
			fJoinStarted = system_time();

			BMessage message(kMsgAutoJoinNetwork);
			message.AddString("device", fDevice);
			fTarget.SendMessage(&message);
			break;
		}
	}
}


/*!	The system woke up from a sleep. A wireless device usually lost its
	network, the driver having restarted the chip; wpa_supplicant should
	join it again. Checks a while later that it did.
*/
void
AutoconfigLooper::_SystemWoke()
{
	BNetworkDevice device(fDevice.String());
	if (!device.IsWireless())
		return;

	delete fWakeCheckRunner;
	BMessage check(kMsgCheckLinkAfterWake);
	fWakeCheckRunner = new(std::nothrow) BMessageRunner(BMessenger(this),
		&check, kWakeLinkTimeout, 1);
}


/*!	A wireless device has no link a while after a wake, and nothing is
	joining a network: asks it for a scan, which joins a remembered network
	(see B_NETWORK_WLAN_SCANNED below).
*/
void
AutoconfigLooper::_CheckLinkAfterWake()
{
	delete fWakeCheckRunner;
	fWakeCheckRunner = NULL;

	BNetworkDevice device(fDevice.String());
	if (device.HasLink() || (fJoiningNetwork
			&& system_time() - fJoinStarted < kAutoJoinTimeout)) {
		return;
	}

	status_t status = device.Scan(false, true);
	syslog(LOG_INFO, "%s: no link %" B_PRIdBIGTIME " s after the wake, "
		"scanning to join a network again: %s\n", fDevice.String(),
		kWakeLinkTimeout / 1000000, strerror(status));
}


void
AutoconfigLooper::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgReadyToRun:
			_ReadyToRun();
			break;

		case BPrivate::B_SYSTEM_DID_WAKE:
			_SystemWoke();
			break;

		case kMsgCheckLinkAfterWake:
			_CheckLinkAfterWake();
			break;

		case kMsgAutoConfigureFailed:
			_ConfigureIPv4Failed();
			break;

		case B_NETWORK_MONITOR:
			_NetworkMonitorNotification(message);
			break;

		default:
			BLooper::MessageReceived(message);
			break;
	}
}

