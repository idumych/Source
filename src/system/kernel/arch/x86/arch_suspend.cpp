/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Suspend to RAM (ACPI S3) on x86_64.

	The firmware powers the CPUs off and keeps only the memory refreshed.
	When the system wakes up, it starts the boot CPU in real mode at the
	ACPI waking vector, with the CPU's registers, the interrupt controllers
	and the devices reset. arch_system_suspend() saves what the kernel needs
	back, puts a trampoline below 1 MB that gets the CPU into long mode
	(64/suspend.S), and has the ACPI module enter S3. On wake up it restores
	the CPU and interrupt controllers and sets the TSC forward by the time
	slept, so that system_time() goes on where it was.

	The suspend runs on the boot CPU, the only one the firmware starts.
	Each of the other CPUs runs a thread that saves the CPU's state the
	same way and parks the CPU with interrupts disabled. On wake up the boot
	CPU starts them again with INIT and STARTUP IPIs at the same trampoline,
	one at a time, and each restores its own state and moves its TSC by the
	same amount as the boot CPU's.

	Devices are not suspended or resumed.
*/


#include <ksystem_sleep.h>

#include <ACPI.h>

#include <arch/real_time_clock.h>
#include <arch/x86/apic.h>
#include <arch/x86/arch_cpu.h>
#include <arch/x86/arch_kernel.h>
#include <arch/x86/arch_smp.h>
#include <arch/x86/ioapic.h>
#include <cpu.h>
#include <debug.h>
#include <smp.h>
#include <thread.h>
#include <timer.h>
#include <util/ThreadAutoLock.h>
#include <vm/vm.h>

#include <stddef.h>
#include <stdio.h>
#include <string.h>


//#define TRACE_SUSPEND
#ifdef TRACE_SUSPEND
#	define TRACE(x...) dprintf("suspend: " x)
#else
#	define TRACE(x...) do { } while (false)
#endif


// What 64/suspend.S saves and restores; the offsets are hard-coded there.
struct x86_64_suspend_context {
	uint64	rbx, rbp, r12, r13, r14, r15;
	uint64	rsp;
	uint64	rip;
	uint64	rflags;
	uint64	cr0, cr3, cr4;
	uint64	efer;
	uint64	fs_base, gs_base, kernel_gs_base;
	uint8	gdtr[16];
	uint8	idtr[16];
	uint16	tr;
} _PACKED;

static_assert(offsetof(x86_64_suspend_context, efer) == 96, "context layout");
static_assert(offsetof(x86_64_suspend_context, gdtr) == 128,
	"context layout");
static_assert(offsetof(x86_64_suspend_context, tr) == 160, "context layout");


extern "C" int x86_64_suspend_save(x86_64_suspend_context* context)
	__attribute__((returns_twice));
extern "C" void x86_64_suspend_resume();
extern "C" void x86_64_wakeup_trampoline();
extern "C" void x86_64_wakeup_trampoline_end();
extern "C" uint32 x86_64_wakeup_cr3;
extern "C" uint32 x86_64_wakeup_cr4;
extern "C" uint64 x86_64_wakeup_efer;
extern "C" uint64 x86_64_wakeup_context;
extern "C" uint64 x86_64_wakeup_entry;

extern uint32 gSystemTimeConversionFactor;
extern uint64 gXsaveMask;
extern bool gHasXsave;


// The pages below 1 MB the wake up uses. The kernel never uses memory
// below 1 MB (the boot loaders leave it out), and the boot loader's SMP
// trampoline uses 0x8000 and 0x9000 the same way.
static const phys_addr_t kWakeupPhysicalBase = 0x5000;
enum {
	kPML5Page = 0,
	kPML4Page,
	kPDPTPage,
	kPDPage,
	kTrampolinePage,
	kWakeupPageCount
};

static const uint64 kPagePresent = 1 << 0;
static const uint64 kPageWritable = 1 << 1;
static const uint64 kPageLarge = 1 << 7;

static const uint32 kMSRTimeStampCounter = IA32_MSR_TSC;
static const uint32 kMSRTimeStampCounterAdjust = 0x3b;
static const uint32 kFixedMTRRs[] = {
	0x250, 0x258, 0x259, 0x268, 0x269, 0x26a, 0x26b, 0x26c, 0x26d, 0x26e,
	0x26f
};
static const uint32 kMaxVariableMTRRs = 32;


static x86_64_suspend_context sContexts[SMP_MAX_CPUS];
static uint64 sTSCAux[SMP_MAX_CPUS];
static uint8* sWakeupPages;

// State outside the context that the CPUs lose. The kernel sets it up the
// same on every CPU, so the boot CPU saves it for all of them.
static struct {
	uint64	star, lstar, cstar, fmask;
	uint64	pat;
	uint64	de_cfg;
	uint64	mtrr_default;
	uint64	mtrr_fixed[B_COUNT_OF(kFixedMTRRs)];
	uint64	mtrr_variable[kMaxVariableMTRRs * 2];
	uint32	variable_mtrr_count;
	bool	has_pat, has_tsc_aux, has_de_cfg, has_mtrrs, has_fixed_mtrrs;
} sCPUState;

// How far the other CPUs are: they all wait in a state until the boot CPU
// moves them on to the next.
enum {
	kGather,	// waiting with interrupts enabled
	kPark,		// saving their state and parking with interrupts disabled
	kStarted,	// started again after the wake up, waiting to go on
	kRun,		// going on (also after a failed or given up suspend)
};

static int32 sCPUsState;
static int32 sCPUsGathered;
static int32 sCPUsParked;
static int32 sCPUsStarted;
static int64 sTSCDelta;


static status_t
map_wakeup_pages()
{
	if (sWakeupPages != NULL)
		return B_OK;

	void* address;
	area_id area = vm_map_physical_memory(B_SYSTEM_TEAM, "acpi wakeup",
		&address, B_ANY_KERNEL_ADDRESS, kWakeupPageCount * B_PAGE_SIZE,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, kWakeupPhysicalBase, false);
	if (area < 0)
		return area;

	sWakeupPages = (uint8*)address;
	return B_OK;
}


static inline uint64*
wakeup_page(int index)
{
	return (uint64*)(sWakeupPages + index * B_PAGE_SIZE);
}


static inline phys_addr_t
wakeup_page_address(int index)
{
	return kWakeupPhysicalBase + index * B_PAGE_SIZE;
}


/*!	Puts the trampoline and its page tables into the wake up pages. The
	page tables map the lowest 2 MB, where the trampoline is, to itself, and
	share the kernel's half of the address space with the kernel's.
*/
static void
prepare_wakeup_pages()
{
	memset(sWakeupPages, 0, kWakeupPageCount * B_PAGE_SIZE);

	wakeup_page(kPDPage)[0] = 0 | kPageLarge | kPageWritable | kPagePresent;
	wakeup_page(kPDPTPage)[0] = wakeup_page_address(kPDPage) | kPageWritable
		| kPagePresent;
	wakeup_page(kPML4Page)[0] = wakeup_page_address(kPDPTPage)
		| kPageWritable | kPagePresent;

	bool la57 = (x86_read_cr4() & IA32_CR4_LA57) != 0;
	int topPage = kPML4Page;
	if (la57) {
		topPage = kPML5Page;
		wakeup_page(kPML5Page)[0] = wakeup_page_address(kPML4Page)
			| kPageWritable | kPagePresent;
	}

	// The kernel's top level table, through the physical memory map.
	phys_addr_t kernelTop = x86_read_cr3() & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	const uint64* kernelEntries = (const uint64*)(KERNEL_PMAP_BASE + kernelTop);
	memcpy(wakeup_page(topPage) + 256, kernelEntries + 256,
		256 * sizeof(uint64));

	size_t size = (addr_t)x86_64_wakeup_trampoline_end
		- (addr_t)x86_64_wakeup_trampoline;
	uint8* trampoline = (uint8*)wakeup_page(kTrampolinePage);
	memcpy(trampoline, (const void*)x86_64_wakeup_trampoline, size);

	#define TRAMPOLINE_DATA(type, symbol) \
		(*(type*)(trampoline + ((addr_t)&symbol \
			- (addr_t)x86_64_wakeup_trampoline)))
	TRAMPOLINE_DATA(uint32, x86_64_wakeup_cr3) = wakeup_page_address(topPage);
	TRAMPOLINE_DATA(uint32, x86_64_wakeup_cr4) = IA32_CR4_PAE
		| (la57 ? IA32_CR4_LA57 : 0);
	TRAMPOLINE_DATA(uint64, x86_64_wakeup_efer) = (1 << 8)
			// LME
		| (x86_read_msr(IA32_MSR_EFER) & IA32_MSR_EFER_NX);
	TRAMPOLINE_DATA(uint64, x86_64_wakeup_context) = (addr_t)&sContexts[0];
	TRAMPOLINE_DATA(uint64, x86_64_wakeup_entry)
		= (addr_t)x86_64_suspend_resume;
	#undef TRAMPOLINE_DATA
}


/*!	Points the trampoline at the context of the CPU that is started next. */
static void
set_wakeup_context(int32 cpu)
{
	uint8* trampoline = (uint8*)wakeup_page(kTrampolinePage);
	*(uint64*)(trampoline + ((addr_t)&x86_64_wakeup_context
		- (addr_t)x86_64_wakeup_trampoline)) = (addr_t)&sContexts[cpu];
}


static void
save_cpu_state()
{
	sCPUState.star = x86_read_msr(IA32_MSR_STAR);
	sCPUState.lstar = x86_read_msr(IA32_MSR_LSTAR);
	sCPUState.cstar = x86_read_msr(IA32_MSR_CSTAR);
	sCPUState.fmask = x86_read_msr(IA32_MSR_FMASK);

	sCPUState.has_pat = x86_check_feature(IA32_FEATURE_PAT, FEATURE_COMMON);
	if (sCPUState.has_pat)
		sCPUState.pat = x86_read_msr(IA32_MSR_PAT);

	sCPUState.has_tsc_aux
		= x86_check_feature(IA32_FEATURE_AMD_EXT_RDTSCP, FEATURE_EXT_AMD)
			|| x86_check_feature(IA32_FEATURE_RDPID, FEATURE_7_ECX);

	cpu_ent* cpu = get_cpu_struct();
	uint32 family = cpu->arch.family + cpu->arch.extended_family;
	sCPUState.has_de_cfg = cpu->arch.vendor == VENDOR_AMD && family >= 0x10
		&& family != 0x11;
	if (sCPUState.has_de_cfg)
		sCPUState.de_cfg = x86_read_msr(MSR_F10H_DE_CFG);

	sCPUState.has_mtrrs = x86_check_feature(IA32_FEATURE_MTRR, FEATURE_COMMON);
	if (sCPUState.has_mtrrs) {
		uint64 capabilities = x86_read_msr(IA32_MSR_MTRR_CAPABILITIES);
		sCPUState.variable_mtrr_count = min_c(capabilities & 0xff,
			kMaxVariableMTRRs);
		sCPUState.has_fixed_mtrrs = (capabilities & (1 << 8)) != 0;

		sCPUState.mtrr_default = x86_read_msr(IA32_MSR_MTRR_DEFAULT_TYPE);
		if (sCPUState.has_fixed_mtrrs) {
			for (size_t i = 0; i < B_COUNT_OF(kFixedMTRRs); i++)
				sCPUState.mtrr_fixed[i] = x86_read_msr(kFixedMTRRs[i]);
		}
		for (uint32 i = 0; i < sCPUState.variable_mtrr_count * 2; i++) {
			sCPUState.mtrr_variable[i]
				= x86_read_msr(IA32_MSR_MTRR_PHYSICAL_BASE_0 + i);
		}
	}
}


static bool
mtrrs_changed()
{
	if (x86_read_msr(IA32_MSR_MTRR_DEFAULT_TYPE) != sCPUState.mtrr_default)
		return true;
	if (sCPUState.has_fixed_mtrrs) {
		for (size_t i = 0; i < B_COUNT_OF(kFixedMTRRs); i++) {
			if (x86_read_msr(kFixedMTRRs[i]) != sCPUState.mtrr_fixed[i])
				return true;
		}
	}
	for (uint32 i = 0; i < sCPUState.variable_mtrr_count * 2; i++) {
		if (x86_read_msr(IA32_MSR_MTRR_PHYSICAL_BASE_0 + i)
				!= sCPUState.mtrr_variable[i]) {
			return true;
		}
	}
	return false;
}


/*!	Firmware usually sets the MTRRs up as before; if not, writes them back
	the way the SDM describes (Vol. 3A, 12.11.7.2, "MemTypeSet Function"). */
static void
restore_mtrrs()
{
	if (!sCPUState.has_mtrrs || !mtrrs_changed())
		return;

	dprintf("suspend: firmware changed the MTRRs, restoring them\n");

	uint64 cr0 = x86_read_cr0();
	x86_write_cr0((cr0 | (1 << 30)) & ~(1UL << 29));
		// CD on, NW off
	wbinvd();
	uint64 cr4 = x86_read_cr4();
	x86_write_cr4(cr4 & ~IA32_CR4_GLOBAL_PAGES);
	x86_write_cr3(x86_read_cr3());

	x86_write_msr(IA32_MSR_MTRR_DEFAULT_TYPE,
		sCPUState.mtrr_default & ~(uint64)(1 << 11));
	if (sCPUState.has_fixed_mtrrs) {
		for (size_t i = 0; i < B_COUNT_OF(kFixedMTRRs); i++)
			x86_write_msr(kFixedMTRRs[i], sCPUState.mtrr_fixed[i]);
	}
	for (uint32 i = 0; i < sCPUState.variable_mtrr_count * 2; i++) {
		x86_write_msr(IA32_MSR_MTRR_PHYSICAL_BASE_0 + i,
			sCPUState.mtrr_variable[i]);
	}
	x86_write_msr(IA32_MSR_MTRR_DEFAULT_TYPE, sCPUState.mtrr_default);

	wbinvd();
	x86_write_cr3(x86_read_cr3());
	x86_write_cr0(cr0);
	x86_write_cr4(cr4);
}


/*!	Saves what differs between the CPUs and is not in the context. */
static void
save_per_cpu_state(int32 cpu)
{
	if (sCPUState.has_tsc_aux)
		sTSCAux[cpu] = x86_read_msr(IA32_MSR_TSC_AUX);
	apic_suspend();
}


static void
restore_cpu_state(int32 cpu)
{
	restore_mtrrs();

	x86_write_msr(IA32_MSR_STAR, sCPUState.star);
	x86_write_msr(IA32_MSR_LSTAR, sCPUState.lstar);
	x86_write_msr(IA32_MSR_CSTAR, sCPUState.cstar);
	x86_write_msr(IA32_MSR_FMASK, sCPUState.fmask);
	if (sCPUState.has_pat)
		x86_write_msr(IA32_MSR_PAT, sCPUState.pat);
	if (sCPUState.has_tsc_aux)
		x86_write_msr(IA32_MSR_TSC_AUX, sTSCAux[cpu]);
	if (sCPUState.has_de_cfg)
		x86_write_msr(MSR_F10H_DE_CFG, sCPUState.de_cfg);

	// CR4.OSXSAVE is back already; the FPU itself starts out clean.
	if (gHasXsave)
		xsetbv(0, gXsaveMask);
	asm volatile("fninit");
}


/*!	Moves the current CPU's TSC by \a delta. All CPUs' TSCs restart from 0
	together, so moving each by the same amount keeps them in step. The TSC
	adjust MSR does that exactly; without it, the write is late by the time
	between reading and writing the TSC. */
static void
adjust_tsc(int64 delta)
{
	if (x86_check_feature(IA32_FEATURE_TSC_ADJUST, FEATURE_7_EBX)) {
		x86_write_msr(kMSRTimeStampCounterAdjust,
			x86_read_msr(kMSRTimeStampCounterAdjust) + delta);
	} else {
		x86_write_msr(kMSRTimeStampCounter, __builtin_ia32_rdtsc() + delta);
	}
}


#ifdef TRACE_SUSPEND

// Checks how far the CPUs' TSCs are apart after the wake up: the boot CPU
// and the CPU being checked each send their TSC to the other, which takes
// the difference to its own. Half the difference of the two is the skew.
static int32 sTSCCheckCPU = -1;
static uint64 sTSCPing;
static uint64 sTSCPong;
static int64 sTSCReceived;


static void
answer_tsc_check(int32 cpu)
{
	while (atomic_get(&sCPUsState) == kStarted) {
		uint64 ping;
		if (atomic_get(&sTSCCheckCPU) != cpu
			|| (ping = atomic_get64((int64*)&sTSCPing)) == 0) {
			cpu_pause();
			continue;
		}
		sTSCReceived = __builtin_ia32_rdtsc() - ping;
		atomic_set64((int64*)&sTSCPing, 0);
		atomic_set64((int64*)&sTSCPong, __builtin_ia32_rdtsc());
	}
}


static void
check_tsc(int32 cpu)
{
	int64 bestRoundTrip = INT64_MAX;
	int64 bestSkew = 0;
	for (int i = 0; i < 16; i++) {
		atomic_set64((int64*)&sTSCPong, 0);
		atomic_set(&sTSCCheckCPU, cpu);
		atomic_set64((int64*)&sTSCPing, __builtin_ia32_rdtsc());
		uint64 pong;
		while ((pong = atomic_get64((int64*)&sTSCPong)) == 0)
			cpu_pause();
		int64 received = __builtin_ia32_rdtsc() - pong;
		atomic_set(&sTSCCheckCPU, -1);

		int64 roundTrip = sTSCReceived + received;
		if (roundTrip < bestRoundTrip) {
			bestRoundTrip = roundTrip;
			bestSkew = (sTSCReceived - received) / 2;
		}
	}
	dprintf("suspend: CPU %" B_PRId32 "'s TSC is %" B_PRId64 " cycles off the "
		"boot CPU's (round trip %" B_PRId64 ")\n", cpu, bestSkew,
		bestRoundTrip);
}


static void
record_system_time(void* times, int cpu)
{
	((bigtime_t*)times)[cpu] = system_time();
}


/*!	Checks that ICIs reach all CPUs and that system_time() agrees. */
static void
check_cpus()
{
	bigtime_t before = system_time();
	bigtime_t times[SMP_MAX_CPUS];
	call_all_cpus_sync(&record_system_time, times);
	bigtime_t after = system_time();
	for (int32 cpu = 0; cpu < smp_get_num_cpus(); cpu++) {
		dprintf("suspend: CPU %" B_PRId32 " answered an ICI, system_time() "
			"%" B_PRId64 " (call from %" B_PRId64 " to %" B_PRId64 ")\n",
			cpu, times[cpu], before, after);
	}
}

#endif	// TRACE_SUSPEND


static void
wait_for_cpus_state(int32 state)
{
	while (atomic_get(&sCPUsState) == state)
		cpu_pause();
}


/*!	Runs on each CPU but the boot CPU, pinned to it. Waits until all of
	them are here, then saves the CPU's state and parks it with interrupts
	disabled until the system is powered off. On wake up the boot CPU
	starts the CPU at the trampoline, which brings it back to here.
*/
static status_t
park_cpu(void* data)
{
	int32 cpu = (addr_t)data;

	// Interrupts stay enabled until every CPU is here, so that none waits
	// for an ICI one that is already parked would not answer.
	atomic_add(&sCPUsGathered, 1);
	wait_for_cpus_state(kGather);
	if (atomic_get(&sCPUsState) != kPark)
		return B_OK;

	cpu_status interruptState = disable_interrupts();
	if (smp_get_current_cpu() != cpu)
		panic("suspend: CPU %" B_PRId32 "'s thread runs elsewhere", cpu);

	save_per_cpu_state(cpu);

	if (x86_64_suspend_save(&sContexts[cpu]) == 0) {
		atomic_add(&sCPUsParked, 1);
		wbinvd();
		wait_for_cpus_state(kPark);
		// Entering S3 failed; nothing was lost.
	} else {
		restore_cpu_state(cpu);
		adjust_tsc(sTSCDelta);
		apic_resume();

		TRACE("CPU %" B_PRId32 " is back\n", cpu);

		// Wait until all CPUs are back: until then, an ICI to one that is
		// not would be lost.
		atomic_add(&sCPUsStarted, 1);
#ifdef TRACE_SUSPEND
		answer_tsc_check(cpu);
#endif
		wait_for_cpus_state(kStarted);
	}

	restore_interrupts(interruptState);
	return B_OK;
}


/*!	Starts a thread on each CPU but the boot CPU that will park it, and
	waits until they all run. Returns their IDs in \a threads.
*/
static status_t
gather_cpus(thread_id* threads)
{
	int32 cpuCount = smp_get_num_cpus();

	sCPUsState = kGather;
	sCPUsGathered = 0;
	sCPUsParked = 0;
	sCPUsStarted = 0;

	for (int32 cpu = 1; cpu < cpuCount; cpu++)
		threads[cpu] = -1;

	status_t status = B_OK;
	for (int32 cpu = 1; cpu < cpuCount; cpu++) {
		if (!gCPUEnabled.GetBit(cpu)) {
			dprintf("suspend: CPU %" B_PRId32 " is disabled\n", cpu);
			status = B_BUSY;
			break;
		}

		char name[32];
		snprintf(name, sizeof(name), "suspend cpu %" B_PRId32, cpu);
		thread_id thread = spawn_kernel_thread(&park_cpu, name,
			B_REAL_TIME_PRIORITY, (void*)(addr_t)cpu);
		if (thread < 0) {
			status = thread;
			break;
		}

		Thread* threadStruct = Thread::GetAndLock(thread);
		if (threadStruct != NULL) {
			CPUSet mask;
			mask.SetBit(cpu);
			threadStruct->cpumask = mask;
			threadStruct->UnlockAndReleaseReference();
		}

		threads[cpu] = thread;
		resume_thread(thread);
	}

	bigtime_t timeout = system_time() + 1000000;
	while (status == B_OK && atomic_get(&sCPUsGathered) < cpuCount - 1) {
		if (system_time() > timeout) {
			dprintf("suspend: only %" B_PRId32 " of %" B_PRId32 " CPUs "
				"answered\n", atomic_get(&sCPUsGathered) + 1, cpuCount);
			status = B_BUSY;
		} else
			snooze(1000);
	}

	return status;
}


/*!	Has the gathered CPUs park, and waits until they have. Interrupts must
	be disabled. Answers ICIs while it waits, as a CPU that has not parked
	yet may wait for one. Returns false if not all CPUs parked in time.
*/
static bool
park_cpus()
{
	int32 cpuCount = smp_get_num_cpus();
	atomic_set(&sCPUsState, kPark);

	bigtime_t timeout = system_time() + 1000000;
	while (atomic_get(&sCPUsParked) < cpuCount - 1) {
		if (system_time() > timeout) {
			dprintf("suspend: only %" B_PRId32 " of %" B_PRId32 " CPUs "
				"parked\n", atomic_get(&sCPUsParked) + 1, cpuCount);
			return false;
		}
		smp_intercpu_interrupt_handler(0);
		cpu_pause();
	}
	return true;
}


/*!	Lets the parked CPUs go on, and waits for their threads to end. */
static void
release_cpus(thread_id* threads)
{
	atomic_set(&sCPUsState, kRun);

	for (int32 cpu = 1; cpu < smp_get_num_cpus(); cpu++) {
		if (threads[cpu] >= 0)
			wait_for_thread(threads[cpu], NULL);
	}
}


static void
send_start_ipi(uint32 apicID, uint32 mode)
{
	apic_set_interrupt_command(apicID, mode);
	while (!apic_interrupt_delivered())
		cpu_pause();
}


/*!	Starts a CPU after the wake up with INIT and STARTUP IPIs at the
	trampoline, as the boot loader does, and waits until it has restored its
	state. */
static bool
start_cpu(int32 cpu)
{
	set_wakeup_context(cpu);
	int32 started = atomic_get(&sCPUsStarted);

	uint32 apicID = x86_get_cpu_apic_id(cpu);
	send_start_ipi(apicID, APIC_TRIGGER_MODE_LEVEL
		| APIC_INTR_COMMAND_1_ASSERT | APIC_DELIVERY_MODE_INIT);
	spin(200);
	send_start_ipi(apicID, APIC_TRIGGER_MODE_LEVEL | APIC_DELIVERY_MODE_INIT);
	spin(10000);

	for (int i = 0; i < 2; i++) {
		send_start_ipi(apicID, APIC_DELIVERY_MODE_STARTUP
			| (wakeup_page_address(kTrampolinePage) >> 12));
		spin(200);
	}

	bigtime_t timeout = system_time() + 1000000;
	while (atomic_get(&sCPUsStarted) == started) {
		if (system_time() > timeout)
			return false;
		cpu_pause();
	}
	return true;
}


/*!	Waits for the RTC's seconds to change, and returns the new time. The
	TSC is read right after, so that the two belong together to within the
	time a CMOS read takes. Gives up after about two seconds' worth of
	reads, which the RTC should never need. */
static uint64
wait_for_rtc_second(uint64* _tsc)
{
	uint64 start = arch_rtc_get_hw_time();
	uint64 now = start;
	for (int32 i = 0; i < 100000 && now == start; i++)
		now = arch_rtc_get_hw_time();

	*_tsc = __builtin_ia32_rdtsc();
	return now;
}


static status_t
suspend_on_boot_cpu()
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return B_NOT_SUPPORTED;

	status_t status = map_wakeup_pages();
	if (status != B_OK) {
		put_module(B_ACPI_MODULE_NAME);
		return status;
	}

	prepare_wakeup_pages();

	// Runs _PTS and fails if the firmware has no S3.
	status = acpi->prepare_sleep_state(ACPI_POWER_STATE_SLEEP_S3,
		(void (*)(void))wakeup_page(kTrampolinePage),
		(addr_t)x86_64_wakeup_trampoline_end
			- (addr_t)x86_64_wakeup_trampoline);
	if (status != B_OK) {
		dprintf("suspend: preparing for S3 failed: %s\n", strerror(status));
		put_module(B_ACPI_MODULE_NAME);
		return status;
	}

	int32 cpuCount = smp_get_num_cpus();
	thread_id threads[SMP_MAX_CPUS];
	if (cpuCount > 1)
		status = gather_cpus(threads);

	cpu_status interruptState = disable_interrupts();

	if (status == B_OK && cpuCount > 1 && !park_cpus())
		status = B_BUSY;
	if (status == B_OK)
		status = ioapic_suspend();
	if (status != B_OK) {
		restore_interrupts(interruptState);
		if (cpuCount > 1)
			release_cpus(threads);
		acpi->leave_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
		put_module(B_ACPI_MODULE_NAME);
		return status;
	}

	save_cpu_state();
	save_per_cpu_state(0);

	uint64 tscBefore;
	uint64 rtcBefore = wait_for_rtc_second(&tscBefore);

	dprintf("suspend: entering S3\n");

	bool resumed = false;
	if (x86_64_suspend_save(&sContexts[0]) == 0) {
		wbinvd();
		status = acpi->enter_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
		// only returns if entering S3 failed
		if (status == B_OK)
			status = B_ERROR;
	} else
		resumed = true;

	if (resumed) {
		restore_cpu_state(0);

		// The TSC restarted from 0. Set it to what it would be now, so
		// that system_time() goes on from where it was, counting the time
		// asleep: both ends are measured at a change of the RTC's seconds.
		uint64 tscAfter;
		uint64 rtcAfter = wait_for_rtc_second(&tscAfter);
		uint64 ticksPerSecond = (1000000ULL << 32)
			/ gSystemTimeConversionFactor;
		uint64 slept = rtcAfter > rtcBefore ? rtcAfter - rtcBefore : 0;
		sTSCDelta = tscBefore + slept * ticksPerSecond - tscAfter;
		adjust_tsc(sTSCDelta);

		// The legacy PICs are back to their reset state; keep them quiet.
		out8(0xff, 0x21);
		out8(0xff, 0xa1);

		apic_resume();
		ioapic_resume();
		status = B_OK;

		dprintf("suspend: woke up from S3 after %" B_PRIu64 " s\n", slept);

		atomic_set(&sCPUsState, kStarted);
		for (int32 cpu = 1; cpu < cpuCount; cpu++) {
			if (!start_cpu(cpu))
				panic("suspend: CPU %" B_PRId32 " did not wake up", cpu);
		}
		if (cpuCount > 1)
			dprintf("suspend: %" B_PRId32 " CPUs are back\n", cpuCount);
#ifdef TRACE_SUSPEND
		for (int32 cpu = 1; cpu < cpuCount; cpu++)
			check_tsc(cpu);
#endif
	}

	restore_interrupts(interruptState);
	if (cpuCount > 1)
		release_cpus(threads);
#ifdef TRACE_SUSPEND
	if (resumed)
		check_cpus();
#endif

	// Runs _WAK and enables the ACPI events again; also undoes _PTS when
	// entering S3 failed.
	acpi->leave_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
	put_module(B_ACPI_MODULE_NAME);

	return status;
}


/*!	Puts the system into ACPI S3 and returns after it woke up. The caller
	has frozen userland. Returns B_OK after a wake up, or an error if the
	system could not be suspended, in which case nothing was changed.
*/
status_t
arch_system_suspend()
{
	// The firmware starts only the boot CPU on wake up, so it has to be
	// the one that sleeps: move there for the time being.
	if (!gCPUEnabled.GetBit(0))
		return B_NOT_SUPPORTED;

	CPUSet bootCPU;
	bootCPU.SetBit(0);

	Thread* thread = thread_get_current_thread();
	ThreadLocker threadLocker(thread);
	CPUSet previousMask = thread->cpumask;
	thread->cpumask = bootCPU;
	threadLocker.Unlock();

	while (smp_get_current_cpu() != 0)
		thread_yield();

	status_t status = suspend_on_boot_cpu();

	threadLocker.Lock();
	thread->cpumask = previousMask;
	threadLocker.Unlock();

	return status;
}
