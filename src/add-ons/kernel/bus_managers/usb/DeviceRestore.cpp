/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Bringing devices back after a suspend to RAM, for the host controllers
	that can (see BusManager::RestoreDevice()). It is not in libusb.a: the
	host controller drivers that use it build it in, so that the others,
	which the boot floppy archive holds with little room left, don't grow.
*/


#include "usb_private.h"


/*!	Waits until an explore pass that is running has ended. A host
	controller calls this before a suspend to RAM, so that no pass is in the
	middle of talking to its devices. New passes don't start meanwhile: they
	wait for the device manager lock, which the sleep holds.
*/
status_t
Stack::WaitForExplore(bigtime_t timeout)
{
	status_t status = mutex_lock_with_timeout(&fExploreLock,
		B_RELATIVE_TIMEOUT, timeout);
	if (status != B_OK)
		return status;

	mutex_unlock(&fExploreLock);
	return B_OK;
}


/*!	After a suspend to RAM, the host controller has reset the device and
	given it an address again (see BusManager::RestoreDevice()). Checks that
	it is still the same device, and sets its configuration and alternate
	interfaces again as they were. The pipes and interfaces stay as they
	are, so that the drivers can go on using them.
*/
status_t
Device::RestoreConfiguration()
{
	usb_device_descriptor descriptor;
	size_t actualLength = 0;
	// Not GetDescriptor(): a hub sends class requests there.
	status_t status = Device::GetDescriptor(USB_DESCRIPTOR_DEVICE, 0, 0,
		(void*)&descriptor, sizeof(descriptor), &actualLength);
	if (status != B_OK || actualLength != sizeof(descriptor)) {
		TRACE_ERROR("restore: can't get the device descriptor: %s\n",
			strerror(status));
		return status != B_OK ? status : B_IO_ERROR;
	}

	if (memcmp(&descriptor, &fDeviceDescriptor, sizeof(descriptor)) != 0
		|| _SerialNumberHash() != fSerialNumberHash) {
		TRACE_ALWAYS("restore: a different device is attached now\n");
		return B_MISMATCHED_VALUES;
	}

	if (fCurrentConfiguration == NULL)
		return B_OK;

	status = fDefaultPipe->SendRequest(
		USB_REQTYPE_DEVICE_OUT | USB_REQTYPE_STANDARD,
		USB_REQUEST_SET_CONFIGURATION,
		fCurrentConfiguration->descr->configuration_value, 0, 0, NULL, 0,
		NULL);
	if (status != B_OK) {
		TRACE_ERROR("restore: can't set the configuration: %s\n",
			strerror(status));
		return status;
	}
	snooze(USB_DELAY_SET_CONFIGURATION);

	for (size_t i = 0; i < fCurrentConfiguration->interface_count; i++) {
		usb_interface_info* interface
			= fCurrentConfiguration->interface[i].active;
		if (interface == NULL || interface->descr->alternate_setting == 0)
			continue;

		status = fDefaultPipe->SendRequest(
			USB_REQTYPE_INTERFACE_OUT | USB_REQTYPE_STANDARD,
			USB_REQUEST_SET_INTERFACE, interface->descr->alternate_setting,
			interface->descr->interface_number, 0, NULL, 0, NULL);
		if (status != B_OK) {
			TRACE_ERROR("restore: can't set interface %u to alternate %u: "
				"%s\n", interface->descr->interface_number,
				interface->descr->alternate_setting, strerror(status));
			return status;
		}
	}

	if ((Type() & USB_OBJECT_HUB) != 0 && fSpeed >= USB_SPEED_SUPERSPEED) {
		// As in the Hub constructor: the number of hubs above, without the
		// root hub.
		uint16 hubDepth = 0;
		for (Object* ancestor = Parent(); ancestor != NULL;
				ancestor = ancestor->Parent()) {
			if ((ancestor->Type() & USB_OBJECT_HUB) != 0)
				hubDepth++;
		}
		if (hubDepth > 0)
			hubDepth--;

		status = fDefaultPipe->SendRequest(
			USB_REQTYPE_DEVICE_OUT | USB_REQTYPE_CLASS,
			USB_REQUEST_SET_HUB_DEPTH, hubDepth, 0, 0, NULL, 0, NULL);
		if (status != B_OK) {
			TRACE_ERROR("restore: can't set the hub depth: %s\n",
				strerror(status));
			return status;
		}
	}

	return B_OK;
}


/*!	Remembers the serial number, which tells the device apart from another
	one of the same kind after a suspend to RAM (see RestoreConfiguration()).
*/
void
Device::NoteSerialNumber()
{
	fSerialNumberHash = _SerialNumberHash();
}


/*!	Returns a hash of the device's serial number string, or 0 if it has
	none or doesn't give it.
*/
uint32
Device::_SerialNumberHash()
{
	if (fDeviceDescriptor.serial_number == 0)
		return 0;

	uint8 buffer[128];
	size_t actualLength = 0;
	if (Device::GetDescriptor(USB_DESCRIPTOR_STRING,
			fDeviceDescriptor.serial_number, 0x0409, buffer, sizeof(buffer),
			&actualLength) != B_OK || actualLength < 2) {
		return 0;
	}

	// Only what the descriptor says is its length: the rest of the buffer
	// is not written to.
	size_t length = min_c(actualLength, (size_t)buffer[0]);

	// FNV-1a
	uint32 hash = 2166136261u;
	for (size_t i = 0; i < length; i++)
		hash = (hash ^ buffer[i]) * 16777619u;
	return hash;
}


/*!	After a suspend to RAM, gets the devices that were attached back: powers
	the ports, then resets the port of each device that is still connected
	and has the host controller set it up again with its Device object (see
	BusManager::RestoreDevice()), then does the same for the ports of a hub.
	The hub's own setup is restored already. A device that is gone or can't
	be restored is left to Explore(), which removes it and enumerates what is
	attached now.
*/
void
Hub::RestorePorts()
{
	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
			USB_REQUEST_SET_FEATURE, PORT_POWER, i + 1, 0, NULL, 0, NULL);
	}
	snooze(fHubDescriptor.power_on_to_power_good * 2000);

	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		Device *child = fChildren[i];
		if (child == NULL)
			continue;

		fNotRestored[i] = true;

		// Give the device time to connect again.
		bool connected = false;
		for (int32 wait = 0; wait < 10; wait++) {
			if (UpdatePortStatus(i) != B_OK)
				break;
			connected
				= (fPortStatus[i].status & PORT_STATUS_CONNECTION) != 0;
			if (connected)
				break;
			snooze(USB_DEBOUNCE_CHECK_INTERVAL * 2);
		}
		if (!connected) {
			TRACE_ALWAYS("port %" B_PRId32 ": device gone after the "
				"suspend\n", i);
			continue;
		}

		status_t status = ResetPort(i);
		if (status == B_OK)
			status = UpdatePortStatus(i);
		if (status == B_OK
			&& (fPortStatus[i].status & PORT_STATUS_ENABLE) == 0) {
			status = B_DEV_NOT_READY;
		}
		if (status == B_OK)
			status = GetBusManager()->RestoreDevice(child);
		if (status != B_OK) {
			TRACE_ALWAYS("port %" B_PRId32 ": couldn't restore the device: "
				"%s\n", i, strerror(status));
			continue;
		}

		fNotRestored[i] = false;
		DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
			USB_REQUEST_CLEAR_FEATURE, C_PORT_CONNECTION, i + 1, 0, NULL, 0,
			NULL);
		if ((fPortStatus[i].change & PORT_STATUS_ENABLE) != 0) {
			DefaultPipe()->SendRequest(
				USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_ENABLE, i + 1, 0, NULL, 0,
				NULL);
		}
		TRACE_ALWAYS("port %" B_PRId32 ": restored the device after the "
			"suspend\n", i);

		if ((child->Type() & USB_OBJECT_HUB) != 0)
			((Hub *)child)->RestorePorts();
	}
}
