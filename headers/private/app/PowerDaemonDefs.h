/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef POWER_DAEMON_DEFS_H
#define POWER_DAEMON_DEFS_H


//!	power_daemon interface: light sleep (suspend-to-idle)


#include <SupportDefs.h>


namespace BPrivate {


#define kPowerDaemonSignature "application/x-vnd.Haiku-powermanagement"


enum {
	/*!	Sent to power_daemon: asks for a sleep, suspend to RAM or a light
		sleep as its settings say. Optional field:
		- int64 "timeout": also wake after that many microseconds (tests).
		power_daemon tells the running applications (B_SYSTEM_WILL_SLEEP),
		turns the display off, syncs the file systems and sleeps. The reply,
		B_SYSTEM_SLEEP_REPLY, comes after the wake, or at once on failure.
	*/
	B_REQUEST_SYSTEM_SLEEP		= 'Slep',

	/*!	The reply to B_REQUEST_SYSTEM_SLEEP. Fields:
		- int32 "status": B_OK after a sleep and wake, else why it failed;
		  B_BUSY if a sleep is already in progress.
		- int32 "wake reason": a B_SYSTEM_WAKE_* value (<system_sleep.h>),
		  only with B_OK.
		- bool "suspended to RAM": true after a suspend to RAM, false after
		  a light sleep; only with B_OK.
	*/
	B_SYSTEM_SLEEP_REPLY		= 'Slpr',

	/*!	Sent to power_daemon: is a sleep available? The reply has the
		same code, with bool "available".
	*/
	B_GET_SYSTEM_SLEEP_INFO		= 'Slpi',

	/*!	Sent by power_daemon to every running application right before the
		system sleeps. power_daemon waits a short while for each to handle
		it (or not); the applications are frozen after that.
	*/
	B_SYSTEM_WILL_SLEEP			= 'Slpw',

	/*!	Sent by power_daemon to every running application after the system
		woke up. Field: int32 "wake reason", a B_SYSTEM_WAKE_* value.
	*/
	B_SYSTEM_DID_WAKE			= 'Slpd',
};


}	// namespace BPrivate


#endif	// POWER_DAEMON_DEFS_H
