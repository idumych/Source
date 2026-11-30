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

	So far only the boot CPU is handled: with more than one CPU the call
	fails. Devices are not suspended or resumed either.
*/


#include <ksystem_sleep.h>

#include <ACPI.h>

#include <arch/real_time_clock.h>
#include <arch/x86/apic.h>
#include <arch/x86/arch_cpu.h>
#include <arch/x86/arch_kernel.h>
#include <arch/x86/ioapic.h>
#include <debug.h>
#include <smp.h>
#include <vm/vm.h>

#include <stddef.h>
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


extern "C" int x86_64_suspend_save(x86_64_suspend_context* context);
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
static const uint32 kFixedMTRRs[] = {
	0x250, 0x258, 0x259, 0x268, 0x269, 0x26a, 0x26b, 0x26c, 0x26d, 0x26e,
	0x26f
};
static const uint32 kMaxVariableMTRRs = 32;


static x86_64_suspend_context sContext;
static uint8* sWakeupPages;

// State outside the context that the boot CPU loses.
static struct {
	uint64	star, lstar, cstar, fmask;
	uint64	pat;
	uint64	tsc_aux;
	uint64	de_cfg;
	uint64	mtrr_default;
	uint64	mtrr_fixed[B_COUNT_OF(kFixedMTRRs)];
	uint64	mtrr_variable[kMaxVariableMTRRs * 2];
	uint32	variable_mtrr_count;
	bool	has_pat, has_tsc_aux, has_de_cfg, has_mtrrs, has_fixed_mtrrs;
} sCPUState;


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
	TRAMPOLINE_DATA(uint64, x86_64_wakeup_context) = (addr_t)&sContext;
	TRAMPOLINE_DATA(uint64, x86_64_wakeup_entry)
		= (addr_t)x86_64_suspend_resume;
	#undef TRAMPOLINE_DATA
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
	if (sCPUState.has_tsc_aux)
		sCPUState.tsc_aux = x86_read_msr(IA32_MSR_TSC_AUX);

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


static void
restore_cpu_state()
{
	restore_mtrrs();

	x86_write_msr(IA32_MSR_STAR, sCPUState.star);
	x86_write_msr(IA32_MSR_LSTAR, sCPUState.lstar);
	x86_write_msr(IA32_MSR_CSTAR, sCPUState.cstar);
	x86_write_msr(IA32_MSR_FMASK, sCPUState.fmask);
	if (sCPUState.has_pat)
		x86_write_msr(IA32_MSR_PAT, sCPUState.pat);
	if (sCPUState.has_tsc_aux)
		x86_write_msr(IA32_MSR_TSC_AUX, sCPUState.tsc_aux);
	if (sCPUState.has_de_cfg)
		x86_write_msr(MSR_F10H_DE_CFG, sCPUState.de_cfg);

	// CR4.OSXSAVE is back already; the FPU itself starts out clean.
	if (gHasXsave)
		xsetbv(0, gXsaveMask);
	asm volatile("fninit");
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


/*!	Puts the system into ACPI S3 and returns after it woke up. The caller
	has frozen userland. Returns B_OK after a wake up, or an error if the
	system could not be suspended, in which case nothing was changed.
*/
status_t
arch_system_suspend()
{
	if (smp_get_num_cpus() > 1)
		return B_NOT_SUPPORTED;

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

	cpu_status interruptState = disable_interrupts();

	status = ioapic_suspend();
	if (status != B_OK) {
		restore_interrupts(interruptState);
		acpi->leave_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
		put_module(B_ACPI_MODULE_NAME);
		return status;
	}
	apic_suspend();
	save_cpu_state();

	uint64 tscBefore;
	uint64 rtcBefore = wait_for_rtc_second(&tscBefore);

	dprintf("suspend: entering S3\n");

	bool resumed = false;
	if (x86_64_suspend_save(&sContext) == 0) {
		wbinvd();
		status = acpi->enter_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
		// only returns if entering S3 failed
		if (status == B_OK)
			status = B_ERROR;
	} else
		resumed = true;

	if (resumed) {
		restore_cpu_state();

		// The TSC restarted from 0. Set it to what it would be now, so
		// that system_time() goes on from where it was, counting the time
		// asleep: both ends are measured at a change of the RTC's seconds.
		uint64 tscAfter;
		uint64 rtcAfter = wait_for_rtc_second(&tscAfter);
		uint64 ticksPerSecond = (1000000ULL << 32)
			/ gSystemTimeConversionFactor;
		uint64 slept = rtcAfter > rtcBefore ? rtcAfter - rtcBefore : 0;
		x86_write_msr(kMSRTimeStampCounter,
			tscBefore + slept * ticksPerSecond + (__builtin_ia32_rdtsc() - tscAfter));

		// The legacy PICs are back to their reset state; keep them quiet.
		out8(0xff, 0x21);
		out8(0xff, 0xa1);

		apic_resume();
		ioapic_resume();
		status = B_OK;

		dprintf("suspend: woke up from S3 after %" B_PRIu64 " s\n", slept);
	}

	restore_interrupts(interruptState);

	// Runs _WAK and enables the ACPI events again; also undoes _PTS when
	// entering S3 failed.
	acpi->leave_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
	put_module(B_ACPI_MODULE_NAME);

	return status;
}
