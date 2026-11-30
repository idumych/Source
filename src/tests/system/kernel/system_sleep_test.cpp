/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the light sleep syscall, _kern_system_sleep(). Run as root. The
	whole system sleeps for three seconds while it runs.

	Without arguments it checks the error cases, then sleeps with a three
	second timeout while a forked child counts in shared memory, and checks
	that the sleep woke on the timer, that the child did not count during the
	sleep (also not after a SIGCONT) and counts again after it. Exits 0 when
	every check passes.

	With --wait it sleeps without a timeout until a wake event (power button,
	lid, keyboard) and prints the wake reason. With --suspend it suspends the
	system to RAM (ACPI S3) instead, and prints the time, before and after,
	both from system_time() and from the real time clock. --suspend N wakes
	by itself after N seconds, through the RTC alarm.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>

#include <syscalls.h>
#include <system_sleep.h>


static int sFailures;


#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			printf("FAILED: %s (line %d)\n", #condition, __LINE__); \
			sFailures++; \
		} \
	} while (false)


struct shared_data {
	int64	counter;
};

static shared_data* sShared;
static pid_t sChild;

// filled in by the helper thread during the sleep
static int64 sCounterEarly;
static int64 sCounterLate;
static status_t sSecondSleep;


static const char*
reason_name(uint32 reason)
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


static status_t
helper_thread(void*)
{
	// The caller's team is not frozen, so this runs during the sleep.
	snooze(500000);
	sCounterEarly = atomic_get64(&sShared->counter);

	uint32 reason;
	sSecondSleep = _kern_system_sleep(B_SYSTEM_SLEEP_IDLE, 1000, &reason);

	// SIGCONT must not thaw the frozen child.
	kill(sChild, SIGCONT);

	snooze(2000000);
	sCounterLate = atomic_get64(&sShared->counter);
	return B_OK;
}


static int
wait_for_wake(uint32 state, bigtime_t timeout = 0)
{
	const char* what = state == B_SYSTEM_SLEEP_SUSPEND
		? "suspending" : "sleeping";
	if (timeout > 0)
		printf("%s for %" B_PRId64 " s...\n", what, timeout / 1000000);
	else
		printf("%s until a wake event...\n", what);
	fflush(stdout);

	bigtime_t start = system_time();
	time_t realStart = time(NULL);
	uint32 reason = B_SYSTEM_WAKE_UNKNOWN;
	status_t status = _kern_system_sleep(state, timeout, &reason);
	printf("system_sleep_test: woke: %s, reason %s, after %" B_PRId64 " ms "
		"(real time clock: %ld s)\n", strerror(status), reason_name(reason),
		(system_time() - start) / 1000, (long)(time(NULL) - realStart));
	return status == B_OK ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "--wait") == 0)
		return wait_for_wake(B_SYSTEM_SLEEP_IDLE);
	if (argc > 1 && strcmp(argv[1], "--suspend") == 0) {
		bigtime_t timeout = argc > 2 ? atoll(argv[2]) * 1000000LL : 0;
		return wait_for_wake(B_SYSTEM_SLEEP_SUSPEND, timeout);
	}

	uint32 reason;

	// error cases
	CHECK(_kern_system_sleep(99, 1000, &reason) == B_BAD_VALUE);
	CHECK(_kern_system_sleep(B_SYSTEM_SLEEP_IDLE, -1, &reason) == B_BAD_VALUE);

	pid_t child = fork();
	if (child == 0) {
		setuid(1000);
		_exit(_kern_system_sleep(B_SYSTEM_SLEEP_IDLE, 1000, NULL)
			== B_NOT_ALLOWED ? 0 : 1);
	}
	int childStatus;
	CHECK(child > 0 && waitpid(child, &childStatus, 0) == child
		&& WIFEXITED(childStatus) && WEXITSTATUS(childStatus) == 0);

	// a counting child in shared memory
	// a shared mapping stays shared across fork()
	sShared = (shared_data*)mmap(NULL, B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sShared == MAP_FAILED) {
		printf("FAILED: mmap: %s\n", strerror(errno));
		return 1;
	}
	sShared->counter = 0;

	fflush(stdout);
	sChild = fork();
	if (sChild == 0) {
		while (true)
			atomic_add64(&sShared->counter, 1);
	}
	if (sChild < 0) {
		printf("FAILED: fork\n");
		return 1;
	}

	for (int i = 0; atomic_get64(&sShared->counter) == 0; i++) {
		if (i == 1000 || waitpid(sChild, NULL, WNOHANG) == sChild) {
			printf("FAILED: the child does not count\n");
			kill(sChild, SIGKILL);
			return 1;
		}
		snooze(1000);
	}

	thread_id helper = spawn_thread(helper_thread, "helper",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(helper);

	printf("sleeping for 3 s...\n");
	fflush(stdout);

	bigtime_t start = system_time();
	reason = B_SYSTEM_WAKE_UNKNOWN;
	status_t status = _kern_system_sleep(B_SYSTEM_SLEEP_IDLE, 3000000,
		&reason);
	bigtime_t duration = system_time() - start;

	int64 afterSleep = atomic_get64(&sShared->counter);
	snooze(200000);
	int64 later = atomic_get64(&sShared->counter);

	status_t helperStatus;
	wait_for_thread(helper, &helperStatus);

	kill(sChild, SIGKILL);
	waitpid(sChild, NULL, 0);
	munmap(sShared, B_PAGE_SIZE);

	printf("status %s, reason %s, slept %" B_PRId64 " ms\n", strerror(status),
		reason_name(reason), duration / 1000);
	printf("counter: during sleep %" B_PRId64 " -> %" B_PRId64 ", after %"
		B_PRId64 " -> %" B_PRId64 "\n", sCounterEarly, sCounterLate,
		afterSleep, later);
	printf("second sleep during the sleep: %s\n", strerror(sSecondSleep));

	CHECK(status == B_OK);
	CHECK(reason == B_SYSTEM_WAKE_TIMER);
	CHECK(duration >= 2900000 && duration < 4000000);
	CHECK(sSecondSleep == B_BUSY);
	CHECK(sCounterEarly > 0 && sCounterLate == sCounterEarly);
	CHECK(later > afterSleep);

	printf("system_sleep_test: %s\n", sFailures == 0 ? "PASSED" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
