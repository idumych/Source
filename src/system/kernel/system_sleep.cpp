/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Light sleep (suspend-to-idle).

	_user_system_sleep() freezes every userland team but the caller's, waits
	for system_sleep_wake() or a timeout, and thaws them again. While nothing
	in userland is runnable the CPUs idle.

	Freezing does not use SIGSTOP: that would change the teams' job control
	state, send SIGCHLD to their parents (a shell would report its job as
	stopped) and could be undone by anyone sending SIGCONT. Instead every
	thread of a frozen team gets THREAD_FLAGS_FROZEN, like a core dump traps
	a team's threads with THREAD_FLAGS_TRAP_FOR_CORE_DUMP. The flag sends the
	thread through handle_signals() on its way back to userland, which parks
	it in system_sleep_freeze_current_thread() until the sleep ends. So a
	thread only freezes at the kernel exit, where it holds no locks; threads
	blocked inside the kernel stay blocked and freeze once their wait ends.
	Threads running in userland get there through an interrupt: an ICI to
	every CPU makes them enter and leave the kernel once.

	The frozen wait cannot be interrupted by SIGCONT or other signals, only
	by SIGKILL/SIGKILLTHR, so a team can still be killed during the sleep.
	The flag is independent of the stop state, so a team that was stopped
	before the sleep stays stopped after it. Threads created while the sleep
	is in progress get the flag in create_thread(), which covers new teams.
*/


#include <ksystem_sleep.h>

#include <arch/real_time_clock.h>
#include <condition_variable.h>
#include <debug.h>
#include <kdevice_manager.h>
#include <smp.h>
#include <team.h>
#include <thread.h>
#include <util/AutoLock.h>
#include <util/ThreadAutoLock.h>


// Set while the teams are frozen; sSleeperTeam is the team that asked for
// the sleep and is not frozen.
static int32 sFreezeActive = 0;
static team_id sSleeperTeam = -1;

// Frozen threads wait on sThawCondition. sFreezeLock orders their check of
// THREAD_FLAGS_FROZEN against the thaw's notification.
static spinlock sFreezeLock = B_SPINLOCK_INITIALIZER;
static ConditionVariable sThawCondition;

// Only one sleep at a time.
static int32 sSleepBusy = 0;
static bool sInitialized = false;

// Wake state, protected by sWakeLock; system_sleep_wake() may be called from
// interrupt handlers.
static spinlock sWakeLock = B_SPINLOCK_INITIALIZER;
static ConditionVariable sWakeCondition;
static int32 sSleeping = 0;
static bool sWoken = false;
static uint32 sWakeReason = B_SYSTEM_WAKE_UNKNOWN;


static const char*
wake_reason_name(uint32 reason)
{
	switch (reason) {
		case B_SYSTEM_WAKE_POWER_BUTTON:
			return "power button";
		case B_SYSTEM_WAKE_LID:
			return "lid";
		case B_SYSTEM_WAKE_KEYBOARD:
			return "keyboard";
		case B_SYSTEM_WAKE_TIMER:
			return "timer";
		case B_SYSTEM_WAKE_OTHER:
			return "other";
		default:
			return "unknown";
	}
}


/*!	Sets or clears THREAD_FLAGS_FROZEN on every thread of every userland team
	but the sleeper's. Returns the number of teams changed.
*/
static int32
set_teams_frozen(bool freeze)
{
	int32 count = 0;

	TeamListIterator iterator;
	while (Team* team = iterator.Next()) {
		BReference<Team> teamReference(team, true);
		if (team == team_get_kernel_team() || team->id == sSleeperTeam)
			continue;

		TeamLocker teamLocker(team);
		if (team->state >= TEAM_STATE_SHUTDOWN)
			continue;

		bool changed = false;
		for (Thread* thread = team->thread_list.First(); thread != NULL;
				thread = team->thread_list.GetNext(thread)) {
			int32 oldFlags;
			if (freeze)
				oldFlags = atomic_or(&thread->flags, THREAD_FLAGS_FROZEN);
			else
				oldFlags = atomic_and(&thread->flags, ~THREAD_FLAGS_FROZEN);
			if (((oldFlags & THREAD_FLAGS_FROZEN) != 0) != freeze)
				changed = true;
		}

		if (changed)
			count++;
	}

	return count;
}


static int32
freeze_teams(team_id sleeper)
{
	sSleeperTeam = sleeper;
	atomic_set(&sFreezeActive, 1);
		// From here on create_thread() freezes new threads.

	int32 count = set_teams_frozen(true);

	// Threads running in userland on another CPU take the frozen path when
	// they return from this interrupt.
	smp_broadcast_ici(SMP_MSG_RESCHEDULE, 0, 0, 0, NULL, SMP_MSG_FLAG_ASYNC);

	return count;
}


static int32
thaw_teams()
{
	atomic_set(&sFreezeActive, 0);
		// From here on no new thread is frozen.

	int32 count = set_teams_frozen(false);

	InterruptsSpinLocker locker(sFreezeLock);
	sThawCondition.NotifyAll();

	return count;
}


// #pragma mark - kernel private


bool
system_sleep_freezes_team(Team* team)
{
	return atomic_get(&sFreezeActive) != 0 && team->id != sSleeperTeam
		&& team != team_get_kernel_team();
}


void
system_sleep_freeze_current_thread()
{
	Thread* thread = thread_get_current_thread();

	while (true) {
		ConditionVariableEntry entry;

		InterruptsSpinLocker locker(sFreezeLock);
		if ((atomic_get(&thread->flags) & THREAD_FLAGS_FROZEN) == 0)
			return;
		if (!system_sleep_freezes_team(thread->team)) {
			// left over from a sleep that has ended
			atomic_and(&thread->flags, ~THREAD_FLAGS_FROZEN);
			return;
		}
		sThawCondition.Add(&entry);
		locker.Unlock();

		if (entry.Wait(B_KILL_CAN_INTERRUPT) == B_INTERRUPTED) {
			// The team is being killed; let handle_signals() do that.
			return;
		}
	}
}


// #pragma mark - drivers


void
system_sleep_wake(uint32 reason)
{
	if (atomic_get(&sSleeping) == 0)
		return;

	InterruptsSpinLocker locker(sWakeLock);
	if (sSleeping == 0 || sWoken)
		return;

	sWoken = true;
	sWakeReason = reason;
	sWakeCondition.NotifyAll();
}


bool
system_sleep_in_progress(void)
{
	return atomic_get(&sSleeping) != 0;
}


#ifndef __x86_64__
status_t
arch_system_suspend()
{
	return B_NOT_SUPPORTED;
}
#endif


#if !defined(__i386__) && !defined(__x86_64__)
status_t
arch_rtc_set_wake_alarm(uint32 seconds)
{
	return B_NOT_SUPPORTED;
}


bool
arch_rtc_clear_wake_alarm(void)
{
	return false;
}
#endif


// #pragma mark - syscall


status_t
_user_system_sleep(uint32 state, bigtime_t wakeTimeout, uint32* _wakeReason)
{
	if (geteuid() != 0)
		return B_NOT_ALLOWED;
	if ((state != B_SYSTEM_SLEEP_IDLE && state != B_SYSTEM_SLEEP_SUSPEND)
		|| wakeTimeout < 0) {
		return B_BAD_VALUE;
	}

	// Suspend to RAM wakes after the timeout through the RTC alarm, which
	// counts whole seconds. Give it some leeway: an alarm that goes off
	// before the system is asleep is lost.
	uint32 alarmSeconds = 0;
	if (state == B_SYSTEM_SLEEP_SUSPEND && wakeTimeout != 0
		&& wakeTimeout != B_INFINITE_TIMEOUT) {
		if (wakeTimeout >= 24LL * 60 * 60 * 1000000)
			return B_BAD_VALUE;
		alarmSeconds = max_c((wakeTimeout + 999999) / 1000000, 3);
	}
	if (_wakeReason != NULL && !IS_USER_ADDRESS(_wakeReason))
		return B_BAD_ADDRESS;

	if (atomic_test_and_set(&sSleepBusy, 1, 0) != 0)
		return B_BUSY;

	if (!sInitialized) {
		sThawCondition.Init(&sThawCondition, "system sleep thaw");
		sWakeCondition.Init(&sWakeCondition, "system sleep wake");
		sInitialized = true;
	}

	bigtime_t startTime = system_time();

	// Arm the wake before freezing, so that a wake event during the freeze
	// is not lost.
	InterruptsSpinLocker wakeLocker(sWakeLock);
	sWoken = false;
	sWakeReason = B_SYSTEM_WAKE_UNKNOWN;
	atomic_set(&sSleeping, 1);
	wakeLocker.Unlock();

	int32 frozenTeams = freeze_teams(team_get_current_team_id());
	dprintf("system_sleep: entering %s, %" B_PRId32 " teams frozen\n",
		state == B_SYSTEM_SLEEP_SUSPEND ? "suspend to RAM" : "light sleep",
		frozenTeams);

	status_t suspendStatus = B_OK;
	if (state == B_SYSTEM_SLEEP_SUSPEND) {
		if (alarmSeconds != 0)
			suspendStatus = arch_rtc_set_wake_alarm(alarmSeconds);
		if (suspendStatus == B_OK)
			suspendStatus = device_manager_suspend(state);
		if (suspendStatus == B_OK) {
			suspendStatus = arch_system_suspend();
			device_manager_resume();
		}
		if (alarmSeconds != 0 && arch_rtc_clear_wake_alarm())
			system_sleep_wake(B_SYSTEM_WAKE_TIMER);
		system_sleep_wake(B_SYSTEM_WAKE_OTHER);
			// so that the wait below ends at once
	}

	uint32 flags = B_KILL_CAN_INTERRUPT;
	bigtime_t timeout = 0;
	if (wakeTimeout > 0 && wakeTimeout != B_INFINITE_TIMEOUT) {
		flags |= B_RELATIVE_TIMEOUT;
		timeout = wakeTimeout;
	}

	status_t status = B_OK;
	wakeLocker.Lock();
	if (!sWoken) {
		ConditionVariableEntry entry;
		sWakeCondition.Add(&entry);
		wakeLocker.Unlock();
		status = entry.Wait(flags, timeout);
		wakeLocker.Lock();
	}

	uint32 reason;
	if (sWoken)
		reason = sWakeReason;
	else if (status == B_TIMED_OUT)
		reason = B_SYSTEM_WAKE_TIMER;
	else
		reason = B_SYSTEM_WAKE_OTHER;
			// interrupted, the caller is being killed
	atomic_set(&sSleeping, 0);
	sWoken = false;
	wakeLocker.Unlock();

	int32 thawedTeams = thaw_teams();
	dprintf("system_sleep: woke after %" B_PRId64 " ms (%s), %" B_PRId32
		" teams thawed\n", (system_time() - startTime) / 1000,
		wake_reason_name(reason), thawedTeams);

	atomic_set(&sSleepBusy, 0);

	if (suspendStatus != B_OK)
		return suspendStatus;

	if (_wakeReason != NULL
		&& user_memcpy(_wakeReason, &reason, sizeof(reason)) != B_OK) {
		return B_BAD_ADDRESS;
	}

	return B_OK;
}
