/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Fence.h"

#include "RingInternal.h"


namespace gfx8 {


FenceTimeline::FenceTimeline(Gpu& gpu)
	:
	fGpu(gpu),
	fAddress(NULL),
	fInterrupts(0)
{
	fCondition.Init(this, "radeon_hd gfx fence");
}


void
FenceTimeline::SetInterrupts(bool enabled)
{
	atomic_set(&fInterrupts, enabled ? 1 : 0);
	if (!enabled) {
		// Waiters re-check and go on polling.
		fCondition.NotifyAll();
	}
}


bool
FenceTimeline::InterruptsEnabled() const
{
	return atomic_get((int32*)&fInterrupts) != 0;
}


/*static*/ void
FenceTimeline::EopHook(void* cookie)
{
	// The member NotifyAll() only takes the variable's spinlock with
	// interrupts disabled and unblocks threads (as nvme_disk's interrupt
	// handler does); nothing here may block.
	((FenceTimeline*)cookie)->fCondition.NotifyAll();
}


uint32
FenceTimeline::LastSignalled()
{
	invalidate_hdp(fGpu);
	return *fAddress;
}


status_t
FenceTimeline::Wait(uint32 sequence, bigtime_t timeout, bigtime_t* _waited)
{
	bigtime_t start = system_time();
	bigtime_t end = start + timeout;
	status_t status = B_OK;

	while (true) {
		// Join the waiters before checking, so that an interrupt between
		// the check and the sleep still wakes us.
		ConditionVariableEntry entry;
		bool interrupts = InterruptsEnabled();
		if (interrupts)
			fCondition.Add(&entry);

		if (IsSignalled(sequence))
			break;
		if (system_time() >= end) {
			status = B_TIMED_OUT;
			break;
		}

		// Wakes may be spurious (another fence's interrupt, SetInterrupts());
		// the loop checks again.
		if (interrupts) {
			if (entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT, end)
					== B_INTERRUPTED) {
				status = B_INTERRUPTED;
				break;
			}
		} else if (snooze_etc(10, B_SYSTEM_TIMEBASE, B_CAN_INTERRUPT)
				== B_INTERRUPTED) {
			status = B_INTERRUPTED;
			break;
		}
	}

	if (_waited != NULL)
		*_waited = system_time() - start;
	return status;
}


}	// namespace gfx8
