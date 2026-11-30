/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_SYSTEM_SLEEP_H
#define _KERNEL_SYSTEM_SLEEP_H


#include <OS.h>

#include <system_sleep.h>


#ifdef __cplusplus

namespace BKernel {
	struct Team;
}

using BKernel::Team;


/*!	Whether a light sleep in progress freezes the threads of \a team. The
	caller holds the team's lock. */
bool system_sleep_freezes_team(Team* team);

/*!	Called on the way back to userland by a thread that has
	THREAD_FLAGS_FROZEN set. Blocks until the light sleep ends, or until a
	kill signal arrives. Interrupts must be enabled and no locks held. */
void system_sleep_freeze_current_thread();

/*!	Suspends the system to RAM and returns after it woke up (B_OK), or
	fails without changing anything. Userland is frozen. Implemented by the
	architecture; B_NOT_SUPPORTED where there is no suspend to RAM. */
status_t arch_system_suspend();


extern "C" {
#endif

status_t _user_system_sleep(uint32 state, bigtime_t wakeTimeout,
	uint32* _wakeReason);

#ifdef __cplusplus
}
#endif


#endif	/* _KERNEL_SYSTEM_SLEEP_H */
