/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYSTEM_SYSTEM_SLEEP_H
#define _SYSTEM_SYSTEM_SLEEP_H


#include <OS.h>


/*!	Light sleep (suspend-to-idle): the kernel freezes every userland team
	but the caller's, lets the CPUs idle, and waits for a wake event; then
	it thaws the teams and returns. The caller (power_daemon) turns the
	display off before and on after, and tells applications.

	_kern_system_sleep(state, wakeTimeout, &reason):
	- state: B_SYSTEM_SLEEP_IDLE, or B_SYSTEM_SLEEP_SUSPEND for suspend to
	  RAM (ACPI S3): the kernel freezes userland as for a light sleep, then
	  powers the CPUs down until the firmware wakes the system. That needs
	  firmware support (B_NOT_SUPPORTED otherwise) and so far a single CPU.
	- wakeTimeout: > 0 also wakes after that many microseconds (for tests);
	  0 or B_INFINITE_TIMEOUT waits for a wake event only. Suspend to RAM
	  wakes through the RTC alarm: the timeout is rounded up to whole
	  seconds, at least 3, and must be less than a day (B_BAD_VALUE).
	- reason: set to one of the B_SYSTEM_WAKE_* values below.
	Returns B_OK after a wake, B_NOT_ALLOWED unless the caller is root,
	B_BAD_VALUE for an unknown state, B_BUSY if a sleep is already running.
*/

enum {
	B_SYSTEM_SLEEP_IDLE			= 1,
	B_SYSTEM_SLEEP_SUSPEND		= 2,
};

enum {
	B_SYSTEM_WAKE_UNKNOWN		= 0,
	B_SYSTEM_WAKE_POWER_BUTTON	= 1,
	B_SYSTEM_WAKE_LID			= 2,
	B_SYSTEM_WAKE_KEYBOARD		= 3,
	B_SYSTEM_WAKE_TIMER			= 4,
	B_SYSTEM_WAKE_OTHER			= 5,
};


#ifdef _KERNEL_MODE
#ifdef __cplusplus
extern "C" {
#endif

/*!	Drivers whose interrupt should wake the system (acpi_button,
	acpi_lid, the PS/2 keyboard) call this from their interrupt handler or
	notify hook. It does nothing unless a light sleep is in progress, and is
	safe to call with interrupts disabled. */
void system_sleep_wake(uint32 reason);

/*!	True while a light sleep is in progress. */
bool system_sleep_in_progress(void);

#ifdef __cplusplus
}
#endif
#endif	// _KERNEL_MODE


#endif	// _SYSTEM_SYSTEM_SLEEP_H
