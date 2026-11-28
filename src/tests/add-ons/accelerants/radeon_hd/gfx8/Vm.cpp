/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

// GPU virtual memory: VM context 1 (VMID 1) with a one-level page table,
// an IB that runs in it, and protection faults that do not stall.
//
// The register sequence follows gmc_v8_0_gart_enable() for the L1 TLB, the
// L2 and contexts 1-15, but with PAGE_TABLE_DEPTH 0 (a flat table of PTEs,
// as context 0's GART uses) instead of Linux's two levels. The PTE format
// and flags are those of gmc_v8_0.c ("PTE format on VI") and amdgpu_vm.h.
// On an APU, a PTE for "VRAM" holds the carve-out's system physical
// address: MC_VM_FB_OFFSET << 22 plus the offset into VRAM, as
// gmc_v8_0_sw_init() sets vm_manager.vram_base_offset and
// amdgpu_vm_update_range() adds it. A system page has the SYSTEM and
// SNOOPED bits.
//
// Everything this step changes in the MC is saved first and restored at
// the end, whether the step passed or not: VM context 1 is left disabled
// and the L1 TLB and L2 as radeon_hd left them. VMID 0, VM context 0 and
// the system aperture are not touched; the VMID 0 work (the ring, fences,
// the display) stays inside the system aperture, which StartGfx made cover
// the frame buffer.
//
// Ported-from: Linux v6.12 drivers/gpu/drm/amd/amdgpu/gmc_v8_0.c, gfx_v8_0.c, amdgpu_vm.c, amdgpu_vm.h
// Ported-from-license: MIT


#include "Steps.h"
#include "RingInternal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <poke.h>

#include "Diagnose.h"

#include "vid.h"
#include "gfx_8_0_d.h"
#include "gmc_8_1_d.h"
#include "gmc_8_1_sh_mask.h"


namespace gfx8 {


#define SET_FIELD(value, reg, field, x) \
	(((value) & ~reg##__##field##_MASK) \
		| (((uint32)(x) << reg##__##field##__SHIFT) & reg##__##field##_MASK))
#define GET_FIELD(value, reg, field) \
	(((value) & reg##__##field##_MASK) >> reg##__##field##__SHIFT)


// PTE bits (amdgpu_vm.h AMDGPU_PTE_*); bits 39:12 are the page address.
static const uint64 kPteValid = 1 << 0;
static const uint64 kPteSystem = 1 << 1;
static const uint64 kPteSnooped = 1 << 2;
static const uint64 kPteExecutable = 1 << 4;
static const uint64 kPteReadable = 1 << 5;
static const uint64 kPteWriteable = 1 << 6;
static const uint64 kPteAddressMask = 0xfffffff000ULL;

static const uint32 kVmid = 1;
static const uint32 kPageSize = 4096;

// The virtual range: 8 pages at 4 GB, away from the frame buffer's MC range
// (0xf400000000 on the Chromebook), the AGP aperture and page 0.
static const uint32 kVmStartPage = 0x100000;
enum {
	kPageIb = 0,		// the IB itself: the CP fetches it through VMID 1
	kPageData = 1,		// kDataPages VRAM pages, mapped in reverse order
	kPageHole = 4,		// an invalid PTE inside the range
	kPageSystem = 5,	// a page of system memory, if we got one
	kVmPages = 8		// pages 6 and 7 are invalid too
};
static const uint32 kDataPages = 3;

static const uint32 kWriteOffset = 0x100;	// bytes into a page
static const uint32 kBackground = 0x22222222;
static const uint32 kVmValue = 0x7e570000;	// | page index
static const uint32 kFaultValue = 0xbad0f000;	// | test number

// Dword offsets of the three IBs in the IB page.
static const uint32 kIbMapped = 0;
static const uint32 kIbOutOfRange = 256;
static const uint32 kIbHole = 512;

static const uint32 kIbNop = PACKET3(PACKET3_NOP, 0x3fff);


struct SavedRegister {
	const char*	name;
	uint32		reg;
	uint32		value;
};

#define SAVED(reg) { #reg, mm##reg, 0 }

// In the order they are written; restored in reverse, so that context 1 is
// disabled first.
static SavedRegister sSaved[] = {
	SAVED(MC_VM_MX_L1_TLB_CNTL),
	SAVED(VM_L2_CNTL),
	SAVED(VM_L2_CNTL2),
	SAVED(VM_L2_CNTL4),
	SAVED(VM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR),
	SAVED(VM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR),
	SAVED(VM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET),
	SAVED(VM_CONTEXT1_PAGE_TABLE_START_ADDR),
	SAVED(VM_CONTEXT1_PAGE_TABLE_END_ADDR),
	SAVED(VM_CONTEXT1_PAGE_TABLE_BASE_ADDR),
	SAVED(VM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR),
	SAVED(VM_CONTEXT1_CNTL2),
	SAVED(VM_CONTEXT1_CNTL),
};


struct VmSetup {
	uint64		vramBase;		// system address of VRAM offset 0
	GpuMemory	pageTable;
	GpuMemory	ib;
	GpuMemory	data;			// kDataPages pages
	GpuMemory	dummy;			// where faulting accesses go
	area_id		systemArea;
	volatile uint32* systemCpu;
	phys_addr_t	systemPhys;
};


//	#pragma mark - helpers


static void
vm_write(Gpu& gpu, const char* name, uint32 reg, uint32 value)
{
	uint32 old = gpu.Read(reg);
	gpu.Write(reg, value);
	Log("vm: %s (0x%04" B_PRIx32 ") 0x%08" B_PRIx32 " -> 0x%08" B_PRIx32
		" (reads 0x%08" B_PRIx32 ")", name, reg, old, value, gpu.Read(reg));
}

#define VM_WRITE(gpu, reg, value) vm_write(gpu, #reg, mm##reg, value)


static inline uint64
va(uint32 page, uint32 offset = 0)
{
	return ((uint64)(kVmStartPage + page) << 12) + offset;
}


// The address a PTE (or the default page) takes for a piece of VRAM.
static inline uint64
vram_physical(const Gpu& gpu, const VmSetup& setup, uint64 mc)
{
	return setup.vramBase + (mc - gpu.VramStart());
}


static void
fill_dwords(void* memory, size_t size, uint32 value)
{
	volatile uint32* dwords = (volatile uint32*)memory;
	for (size_t i = 0; i < size / 4; i++)
		dwords[i] = value;
}


/*!	A page of system memory and its physical address. Userland has no
	get_memory_map(); the poke driver (/dev/misc/poke, in the Haiku package)
	runs it for us with POKE_GET_PHYSICAL_ADDRESS on a locked, contiguous
	area. Returns false, after saying why, if that is not possible.
*/
static bool
allocate_system_page(VmSetup& setup)
{
	void* address;
	setup.systemArea = create_area("gfx8 vm system page", &address,
		B_ANY_ADDRESS, kPageSize, B_CONTIGUOUS, B_READ_AREA | B_WRITE_AREA);
	if (setup.systemArea < 0) {
		Log("vm: system page: create_area(B_CONTIGUOUS) failed: %s",
			strerror(setup.systemArea));
		return false;
	}
	setup.systemCpu = (volatile uint32*)address;

	int fd = open(POKE_DEVICE_FULLNAME, O_RDWR);
	if (fd < 0) {
		Log("vm: system page: cannot open %s (%s), so no physical address "
			"from userland", POKE_DEVICE_FULLNAME, strerror(errno));
		return false;
	}
	mem_map_args args;
	memset(&args, 0, sizeof(args));
	args.signature = POKE_SIGNATURE;
	args.address = address;
	args.size = kPageSize;
	int result = ioctl(fd, POKE_GET_PHYSICAL_ADDRESS, &args, sizeof(args));
	close(fd);
	if (result != 0) {
		Log("vm: system page: POKE_GET_PHYSICAL_ADDRESS failed: %s",
			strerror(errno));
		return false;
	}
	// A PTE holds 40 address bits.
	if (args.size < kPageSize || (args.physical_address & (kPageSize - 1)) != 0
		|| (uint64)args.physical_address > kPteAddressMask) {
		Log("vm: system page: unusable physical address %#" B_PRIxPHYSADDR
			" (%" B_PRIuSIZE " bytes)", args.physical_address, args.size);
		return false;
	}
	setup.systemPhys = args.physical_address;
	Log("vm: system page at %p, physical %#" B_PRIxPHYSADDR " (from %s)",
		address, setup.systemPhys, POKE_DEVICE_FULLNAME);
	return true;
}


static void
log_context1(Gpu& gpu, const char* when)
{
	Log("vm: %s: MC_VM_MX_L1_TLB_CNTL 0x%08" B_PRIx32 " VM_L2_CNTL 0x%08"
		B_PRIx32 " VM_L2_CNTL2 0x%08" B_PRIx32 " VM_L2_CNTL3 0x%08" B_PRIx32
		" VM_L2_CNTL4 0x%08" B_PRIx32, when, gpu.Read(mmMC_VM_MX_L1_TLB_CNTL),
		gpu.Read(mmVM_L2_CNTL), gpu.Read(mmVM_L2_CNTL2),
		gpu.Read(mmVM_L2_CNTL3), gpu.Read(mmVM_L2_CNTL4));
	Log("vm: %s: VM_CONTEXT1_CNTL 0x%08" B_PRIx32 " CNTL2 0x%08" B_PRIx32
		" PT_START 0x%" B_PRIx32 " PT_END 0x%" B_PRIx32 " PT_BASE 0x%" B_PRIx32
		" FAULT_DEFAULT 0x%" B_PRIx32, when, gpu.Read(mmVM_CONTEXT1_CNTL),
		gpu.Read(mmVM_CONTEXT1_CNTL2),
		gpu.Read(mmVM_CONTEXT1_PAGE_TABLE_START_ADDR),
		gpu.Read(mmVM_CONTEXT1_PAGE_TABLE_END_ADDR),
		gpu.Read(mmVM_CONTEXT1_PAGE_TABLE_BASE_ADDR),
		gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR));
	Log("vm: %s: VM_CONTEXT0_CNTL 0x%08" B_PRIx32 " (not touched) "
		"SYSTEM_APERTURE 0x%" B_PRIx32 "-0x%" B_PRIx32 " (not touched)", when,
		gpu.Read(mmVM_CONTEXT0_CNTL),
		gpu.Read(mmMC_VM_SYSTEM_APERTURE_LOW_ADDR),
		gpu.Read(mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR));
}


// gmc_v8_0_vm_decode_fault(), raw: the PROTECTIONS bits are logged as they
// are, since AMD documents them nowhere public.
static uint32
log_fault(Gpu& gpu, const char* what)
{
	uint32 status = gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_STATUS);
	uint32 page = gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_ADDR);
	uint32 client = gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_MCCLIENT);
	char block[5];
	for (int i = 0; i < 4; i++) {
		char c = (client >> (24 - 8 * i)) & 0xff;
		block[i] = c >= 0x20 && c < 0x7f ? c : '.';
	}
	block[4] = '\0';
	Log("vm: %s: VM_CONTEXT1_PROTECTION_FAULT_STATUS 0x%08" B_PRIx32
		" (PROTECTIONS 0x%" B_PRIx32 " client %" B_PRIu32 " %s VMID %" B_PRIu32
		") ADDR page 0x%" B_PRIx32 " (VA 0x%" B_PRIx64 ") MCCLIENT 0x%08"
		B_PRIx32 " (\"%s\")", what, status,
		GET_FIELD(status, VM_CONTEXT1_PROTECTION_FAULT_STATUS, PROTECTIONS),
		GET_FIELD(status, VM_CONTEXT1_PROTECTION_FAULT_STATUS,
			MEMORY_CLIENT_ID),
		(status & VM_CONTEXT1_PROTECTION_FAULT_STATUS__MEMORY_CLIENT_RW_MASK)
			!= 0 ? "write" : "read",
		GET_FIELD(status, VM_CONTEXT1_PROTECTION_FAULT_STATUS, VMID), page,
		(uint64)page << 12, client, block);
	return status;
}


// As gmc_v8_0_process_interrupt() does: CLEAR_PROTECTION_FAULT_STATUS_ADDR,
// then the old CNTL2 back.
static void
clear_fault(Gpu& gpu)
{
	uint32 cntl2 = gpu.Read(mmVM_CONTEXT1_CNTL2)
		& ~VM_CONTEXT1_CNTL2__CLEAR_PROTECTION_FAULT_STATUS_ADDR_MASK;
	VM_WRITE(gpu, VM_CONTEXT1_CNTL2,
		cntl2 | VM_CONTEXT1_CNTL2__CLEAR_PROTECTION_FAULT_STATUS_ADDR_MASK);
	VM_WRITE(gpu, VM_CONTEXT1_CNTL2, cntl2);
	Log("vm: fault cleared: STATUS 0x%08" B_PRIx32 " ADDR 0x%" B_PRIx32,
		gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_STATUS),
		gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_ADDR));
}


static void
invalidate_context1(Gpu& gpu)
{
	VM_WRITE(gpu, VM_INVALIDATE_REQUEST, 1u << kVmid);
	status_t status = gpu.Wait(mmVM_INVALIDATE_RESPONSE, 1u << kVmid,
		1u << kVmid, 10000);
	Log("vm: VM_INVALIDATE_RESPONSE 0x%08" B_PRIx32 "%s",
		gpu.Read(mmVM_INVALIDATE_RESPONSE),
		status == B_OK ? "" : " (context 1 not acknowledged in 10 ms)");
}


//	#pragma mark - set up and tear down


static void
build_page_table(const Gpu& gpu, VmSetup& setup)
{
	uint64 pte[kVmPages];
	memset(pte, 0, sizeof(pte));

	pte[kPageIb] = (vram_physical(gpu, setup, setup.ib.gpu) & kPteAddressMask)
		| kPteValid | kPteReadable | kPteWriteable | kPteExecutable;
	for (uint32 i = 0; i < kDataPages; i++) {
		// Reversed, so that only a real translation gets them right.
		uint64 mc = setup.data.gpu + (uint64)(kDataPages - 1 - i) * kPageSize;
		pte[kPageData + i] = (vram_physical(gpu, setup, mc) & kPteAddressMask)
			| kPteValid | kPteReadable | kPteWriteable;
	}
	if (setup.systemCpu != NULL && setup.systemPhys != 0) {
		pte[kPageSystem] = ((uint64)setup.systemPhys & kPteAddressMask)
			| kPteValid | kPteSystem | kPteSnooped | kPteReadable
			| kPteWriteable;
	}

	volatile uint32* table = (volatile uint32*)setup.pageTable.cpu;
	for (uint32 i = 0; i < kVmPages; i++) {
		table[i * 2] = (uint32)pte[i];
		table[i * 2 + 1] = (uint32)(pte[i] >> 32);
		Log("vm: PTE %" B_PRIu32 " (VA 0x%" B_PRIx64 ") = 0x%016" B_PRIx64, i,
			va(i), pte[i]);
	}
}


static void
set_up_context1(Gpu& gpu, const VmSetup& setup)
{
	for (size_t i = 0; i < B_COUNT_OF(sSaved); i++)
		sSaved[i].value = gpu.Read(sSaved[i].reg);

	// gmc_v8_0_gart_enable(): the L1 TLB with the advanced driver model
	// (the VMIDs) and accesses outside the system aperture translated.
	uint32 value = gpu.Read(mmMC_VM_MX_L1_TLB_CNTL);
	value = SET_FIELD(value, MC_VM_MX_L1_TLB_CNTL, ENABLE_L1_TLB, 1);
	value = SET_FIELD(value, MC_VM_MX_L1_TLB_CNTL,
		ENABLE_L1_FRAGMENT_PROCESSING, 1);
	value = SET_FIELD(value, MC_VM_MX_L1_TLB_CNTL, SYSTEM_ACCESS_MODE, 3);
	value = SET_FIELD(value, MC_VM_MX_L1_TLB_CNTL,
		ENABLE_ADVANCED_DRIVER_MODEL, 1);
	value = SET_FIELD(value, MC_VM_MX_L1_TLB_CNTL,
		SYSTEM_APERTURE_UNMAPPED_ACCESS, 0);
	VM_WRITE(gpu, MC_VM_MX_L1_TLB_CNTL, value);

	// The L2, which walks the page tables.
	value = gpu.Read(mmVM_L2_CNTL);
	value = SET_FIELD(value, VM_L2_CNTL, ENABLE_L2_CACHE, 1);
	value = SET_FIELD(value, VM_L2_CNTL, ENABLE_L2_FRAGMENT_PROCESSING, 1);
	value = SET_FIELD(value, VM_L2_CNTL,
		ENABLE_L2_PTE_CACHE_LRU_UPDATE_BY_WRITE, 1);
	value = SET_FIELD(value, VM_L2_CNTL,
		ENABLE_L2_PDE0_CACHE_LRU_UPDATE_BY_WRITE, 1);
	value = SET_FIELD(value, VM_L2_CNTL, EFFECTIVE_L2_QUEUE_SIZE, 7);
	value = SET_FIELD(value, VM_L2_CNTL, CONTEXT1_IDENTITY_ACCESS_MODE, 1);
	value = SET_FIELD(value, VM_L2_CNTL,
		ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY, 1);
	VM_WRITE(gpu, VM_L2_CNTL, value);
	value = gpu.Read(mmVM_L2_CNTL2);
	value = SET_FIELD(value, VM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);
	value = SET_FIELD(value, VM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);
	VM_WRITE(gpu, VM_L2_CNTL2, value);
	// VM_L2_CNTL3 (bank select, big-K fragment size) is a tuning register;
	// it stays as it is (logged above).

	// Context 1's page table walks go to memory through the MC, not as
	// physical or snooped requests.
	value = gpu.Read(mmVM_L2_CNTL4);
	value = SET_FIELD(value, VM_L2_CNTL4, VMC_TAP_CONTEXT1_PDE_REQUEST_PHYSICAL,
		0);
	value = SET_FIELD(value, VM_L2_CNTL4, VMC_TAP_CONTEXT1_PDE_REQUEST_SHARED,
		0);
	value = SET_FIELD(value, VM_L2_CNTL4, VMC_TAP_CONTEXT1_PDE_REQUEST_SNOOP,
		0);
	value = SET_FIELD(value, VM_L2_CNTL4, VMC_TAP_CONTEXT1_PTE_REQUEST_PHYSICAL,
		0);
	value = SET_FIELD(value, VM_L2_CNTL4, VMC_TAP_CONTEXT1_PTE_REQUEST_SHARED,
		0);
	value = SET_FIELD(value, VM_L2_CNTL4, VMC_TAP_CONTEXT1_PTE_REQUEST_SNOOP,
		0);
	VM_WRITE(gpu, VM_L2_CNTL4, value);

	// No identity aperture for context 1.
	VM_WRITE(gpu, VM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR, 0);
	VM_WRITE(gpu, VM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR, 0);
	VM_WRITE(gpu, VM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET, 0);

	// The range (shared by contexts 1-15) and context 1's table.
	VM_WRITE(gpu, VM_CONTEXT1_PAGE_TABLE_START_ADDR, kVmStartPage);
	VM_WRITE(gpu, VM_CONTEXT1_PAGE_TABLE_END_ADDR,
		kVmStartPage + kVmPages - 1);
	VM_WRITE(gpu, VM_CONTEXT1_PAGE_TABLE_BASE_ADDR,
		(uint32)(setup.pageTable.gpu >> 12));

	// Faults go to the dummy page instead of stalling the client
	// (gmc_v8_0_set_fault_enable_default(adev, true)); no interrupts, as
	// nothing here handles them.
	VM_WRITE(gpu, VM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR,
		(uint32)(vram_physical(gpu, setup, setup.dummy.gpu) >> 12));
	VM_WRITE(gpu, VM_CONTEXT1_CNTL2,
		VM_CONTEXT1_CNTL2__ENABLE_INTERRUPT_PROCESSING_FOR_SUBSEQUENT_FAULTS_PER_CONTEXT_MASK);
	value = SET_FIELD(0, VM_CONTEXT1_CNTL, ENABLE_CONTEXT, 1);
	value = SET_FIELD(value, VM_CONTEXT1_CNTL, PAGE_TABLE_DEPTH, 0);
	value |= VM_CONTEXT1_CNTL__RANGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
		| VM_CONTEXT1_CNTL__DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
		| VM_CONTEXT1_CNTL__PDE0_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
		| VM_CONTEXT1_CNTL__VALID_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
		| VM_CONTEXT1_CNTL__READ_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
		| VM_CONTEXT1_CNTL__WRITE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK
		| VM_CONTEXT1_CNTL__EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT_MASK;
	VM_WRITE(gpu, VM_CONTEXT1_CNTL, value);

	// gmc_v8_0_flush_gpu_tlb(), for context 1 only.
	invalidate_context1(gpu);
	log_context1(gpu, "after setup");
}


static void
tear_down_context1(Gpu& gpu)
{
	Log("vm: restoring the MC registers this step changed");
	clear_fault(gpu);
	for (size_t i = B_COUNT_OF(sSaved); i-- > 0;)
		vm_write(gpu, sSaved[i].name, sSaved[i].reg, sSaved[i].value);
	invalidate_context1(gpu);
	log_context1(gpu, "after restore");
	if ((gpu.Read(mmVM_CONTEXT1_CNTL) & VM_CONTEXT1_CNTL__ENABLE_CONTEXT_MASK)
			!= 0) {
		Log("vm: warning: VM context 1 was enabled before this step and is "
			"again");
	}
}


//	#pragma mark - the tests


// Puts packets in the IB page at `offset` (dwords) and runs them in VMID 1,
// after the VM flush gfx_v8_0_ring_emit_vm_flush() emits; then a fence.
static status_t
run_vm_ib(Gpu& gpu, Ring& ring, const VmSetup& setup, uint32* packets,
	uint32 count, uint32 offset, const char* what)
{
	count = pad_ib(packets, count);
	volatile uint32* ib = (volatile uint32*)setup.ib.cpu + offset;
	for (uint32 i = 0; i < count; i++)
		ib[i] = packets[i];
	flush_hdp(gpu);
	for (uint32 i = 0; i < count; i += 4) {
		Log("vm: %s IB [%2" B_PRIu32 "] %08" B_PRIx32 " %08" B_PRIx32 " %08"
			B_PRIx32 " %08" B_PRIx32, what, i, packets[i], packets[i + 1],
			packets[i + 2], packets[i + 3]);
	}

	status_t status = ring_alloc(gpu, ring, 24);
	if (status != B_OK) {
		DumpGfxHang(gpu, "vm: ring stuck before the IB");
		return status;
	}

	// gmc_v8_0_emit_flush_gpu_tlb() through gfx_v8_0_ring_emit_wreg(): the
	// page table base and the invalidation, written by the PFP.
	uint32 base = (uint32)(setup.pageTable.gpu >> 12);
	ring_write(ring, PACKET3(PACKET3_WRITE_DATA, 3));
	ring_write(ring, WRITE_DATA_ENGINE_SEL(1) | WR_CONFIRM);
	ring_write(ring, mmVM_CONTEXT1_PAGE_TABLE_BASE_ADDR);
	ring_write(ring, 0);
	ring_write(ring, base);
	ring_write(ring, PACKET3(PACKET3_WRITE_DATA, 3));
	ring_write(ring, WRITE_DATA_ENGINE_SEL(1) | WR_CONFIRM);
	ring_write(ring, mmVM_INVALIDATE_REQUEST);
	ring_write(ring, 0);
	ring_write(ring, 1u << kVmid);
	// Wait for the invalidation (function "always", as Linux), then make the
	// PFP wait for the ME.
	ring_write(ring, PACKET3(PACKET3_WAIT_REG_MEM, 5));
	ring_write(ring, WAIT_REG_MEM_OPERATION(0) | WAIT_REG_MEM_FUNCTION(0)
		| WAIT_REG_MEM_ENGINE(0));
	ring_write(ring, mmVM_INVALIDATE_REQUEST);
	ring_write(ring, 0);
	ring_write(ring, 0);
	ring_write(ring, 0);
	ring_write(ring, 0x20);
	ring_write(ring, PACKET3(PACKET3_PFP_SYNC_ME, 0));
	ring_write(ring, 0);
	Log("vm: %s: ring: WRITE_DATA VM_CONTEXT1_PAGE_TABLE_BASE_ADDR (0x%04x) = "
		"0x%" B_PRIx32 ", WRITE_DATA VM_INVALIDATE_REQUEST (0x%04x) = 0x%x, "
		"WAIT_REG_MEM, PFP_SYNC_ME", what, mmVM_CONTEXT1_PAGE_TABLE_BASE_ADDR,
		base, mmVM_INVALIDATE_REQUEST, 1u << kVmid);

	uint64 address = va(kPageIb, offset * 4);
	emit_indirect_buffer(ring, address, count, kVmid);
	ring_commit(gpu, ring);
	Log("vm: %s: INDIRECT_BUFFER at VA 0x%" B_PRIx64 ", %" B_PRIu32
		" dwords, VMID %" B_PRIu32 ", wptr 0x%" B_PRIx32, what, address, count,
		kVmid, ring.wptr);

	status = fence_and_wait(gpu, ring, what);
	if (status != B_OK) {
		log_fault(gpu, what);
		DumpGfxHang(gpu, "vm: fence after a VMID 1 IB timed out");
	}
	return status;
}


static uint32
write_data(uint32* packets, uint32 count, uint64 address, uint32 value)
{
	packets[count++] = PACKET3(PACKET3_WRITE_DATA, 3);
	packets[count++] = WRITE_DATA_DST_SEL(5) | WR_CONFIRM;
	packets[count++] = (uint32)address;
	packets[count++] = (uint32)(address >> 32);
	packets[count++] = value;
	return count;
}


// Checks that exactly the dword at kWriteOffset of a page changed to `want`.
static bool
check_page(const char* name, volatile uint32* page, uint32 want)
{
	uint32 bad = 0;
	for (uint32 i = 0; i < kPageSize / 4; i++) {
		uint32 expected = i == kWriteOffset / 4 ? want : kBackground;
		if (page[i] != expected) {
			if (bad++ < 4) {
				Log("vm: %s: dword %" B_PRIu32 " is 0x%08" B_PRIx32 ", want "
					"0x%08" B_PRIx32, name, i, page[i], expected);
			}
		}
	}
	Log("vm: %s: 0x%08" B_PRIx32 " at +0x%x (want 0x%08" B_PRIx32 ")%s", name,
		page[kWriteOffset / 4], kWriteOffset, want,
		bad == 0 ? ", rest unchanged" : "");
	return bad == 0;
}


static status_t
test_mapped(Gpu& gpu, Ring& ring, const VmSetup& setup, bool system)
{
	fill_dwords(setup.data.cpu, setup.data.size, kBackground);
	if (system)
		fill_dwords((void*)setup.systemCpu, kPageSize, kBackground);

	uint32 packets[32];
	uint32 count = 0;
	for (uint32 i = 0; i < kDataPages; i++) {
		count = write_data(packets, count, va(kPageData + i, kWriteOffset),
			kVmValue | (kPageData + i));
	}
	if (system) {
		count = write_data(packets, count, va(kPageSystem, kWriteOffset),
			kVmValue | kPageSystem);
	}
	Log("vm: mapped: WRITE_DATA to VA 0x%" B_PRIx64 "..0x%" B_PRIx64 "%s",
		va(kPageData, kWriteOffset), va(kPageData + kDataPages - 1,
			kWriteOffset), system ? " and the system page" : "");

	status_t status = run_vm_ib(gpu, ring, setup, packets, count, kIbMapped,
		"mapped");
	if (status != B_OK)
		return status;

	invalidate_hdp(gpu);
	bool ok = true;
	for (uint32 i = 0; i < kDataPages; i++) {
		// VA page kPageData + i is VRAM page kDataPages - 1 - i.
		uint32 physical = kDataPages - 1 - i;
		char name[64];
		snprintf(name, sizeof(name), "VRAM page %" B_PRIu32 " (MC 0x%" B_PRIx64
			", VA page %" B_PRIu32 ")", physical,
			setup.data.gpu + physical * kPageSize, kPageData + i);
		if (!check_page(name,
				(volatile uint32*)((uint8*)setup.data.cpu
					+ physical * kPageSize), kVmValue | (kPageData + i))) {
			ok = false;
		}
	}
	if (system && !check_page("system page", setup.systemCpu,
			kVmValue | kPageSystem)) {
		ok = false;
	}

	uint32 fault = log_fault(gpu, "after the mapped writes");
	if (fault != 0) {
		Log("vm: mapped: a fault although every access was mapped");
		ok = false;
	}
	if (!ok) {
		DumpGfxHang(gpu, "vm: writes through VMID 1 went wrong");
		return B_ERROR;
	}
	Log("vm: mapped: every write landed on the page its PTE names");
	return B_OK;
}


// A write to a page that must fault (outside the range, or an invalid PTE
// inside it): the fence must still come, the fault be recorded with the
// right page, and clearing must reset it.
static status_t
test_fault(Gpu& gpu, Ring& ring, const VmSetup& setup, uint32 page,
	uint32 ibOffset, uint32 number, const char* what)
{
	// The dummy page holds NOPs, so that an IB fetch that faults runs
	// nothing; a redirected write leaves its value at kWriteOffset.
	fill_dwords(setup.dummy.cpu, setup.dummy.size, kIbNop);
	clear_fault(gpu);

	uint32 value = kFaultValue | number;
	uint32 packets[16];
	uint32 count = write_data(packets, 0, va(page, kWriteOffset), value);
	Log("vm: %s: WRITE_DATA 0x%08" B_PRIx32 " to VA 0x%" B_PRIx64 " (page 0x%"
		B_PRIx32 ")", what, value, va(page, kWriteOffset), kVmStartPage + page);
	status_t status = run_vm_ib(gpu, ring, setup, packets, count, ibOffset,
		what);
	if (status != B_OK) {
		Log("vm: %s: the faulting write stalled the CP", what);
		return status;
	}

	uint32 fault = log_fault(gpu, what);
	uint32 faultPage = gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_ADDR);
	invalidate_hdp(gpu);
	uint32 dummy = ((volatile uint32*)setup.dummy.cpu)[kWriteOffset / 4];
	Log("vm: %s: the dummy page has 0x%08" B_PRIx32 " at +0x%x (%s)", what,
		dummy, kWriteOffset, dummy == value ? "the write was redirected there"
			: "not the write");

	if (fault == 0) {
		Log("vm: %s: no protection fault recorded", what);
		return B_ERROR;
	}
	if (faultPage != kVmStartPage + page) {
		Log("vm: %s: warning: fault at page 0x%" B_PRIx32 ", expected 0x%"
			B_PRIx32, what, faultPage, kVmStartPage + page);
	}
	if (GET_FIELD(fault, VM_CONTEXT1_PROTECTION_FAULT_STATUS, VMID) != kVmid) {
		Log("vm: %s: warning: fault VMID %" B_PRIu32 ", expected %" B_PRIu32,
			what, GET_FIELD(fault, VM_CONTEXT1_PROTECTION_FAULT_STATUS, VMID),
			kVmid);
	}

	clear_fault(gpu);
	if (gpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_STATUS) != 0) {
		Log("vm: %s: the fault status did not clear", what);
		return B_ERROR;
	}
	Log("vm: %s: fault raised without a stall, and cleared", what);
	return B_OK;
}


//	#pragma mark - step


status_t
TestGpuVm(Gpu& gpu, Ring& ring)
{
	VmSetup setup;
	memset(&setup, 0, sizeof(setup));
	setup.systemArea = -1;

	uint32 fbOffset = gpu.Read(mmMC_VM_FB_OFFSET);
	setup.vramBase = (uint64)fbOffset << 22;
	Log("vm: MC_VM_FB_OFFSET 0x%08" B_PRIx32 ": VRAM offset 0 is system "
		"address 0x%" B_PRIx64 " (vram_base_offset)", fbOffset,
		setup.vramBase);
	if (fbOffset == 0) {
		Log("vm: MC_VM_FB_OFFSET is 0, so VRAM PTEs cannot be built");
		return B_NOT_SUPPORTED;
	}

	status_t status = gpu.Allocate(kPageSize, setup.pageTable);
	if (status == B_OK)
		status = gpu.Allocate(kPageSize, setup.ib);
	if (status == B_OK)
		status = gpu.Allocate(kDataPages * kPageSize, setup.data);
	if (status == B_OK)
		status = gpu.Allocate(kPageSize, setup.dummy);
	if (status != B_OK) {
		Log("vm: no GPU memory for the page table and pages");
		return status;
	}
	Log("vm: page table at MC 0x%" B_PRIx64 ", IB page 0x%" B_PRIx64
		", data pages 0x%" B_PRIx64 " (%" B_PRIu32 "), dummy page 0x%" B_PRIx64,
		setup.pageTable.gpu, setup.ib.gpu, setup.data.gpu, kDataPages,
		setup.dummy.gpu);

	bool system = allocate_system_page(setup);
	if (!system)
		Log("vm: no system page: the system memory mapping is skipped");

	log_context1(gpu, "before");
	log_fault(gpu, "before");

	build_page_table(gpu, setup);
	fill_dwords(setup.dummy.cpu, setup.dummy.size, kIbNop);
	flush_hdp(gpu);

	set_up_context1(gpu, setup);
	clear_fault(gpu);

	status = test_mapped(gpu, ring, setup, system);
	if (status == B_OK) {
		status = test_fault(gpu, ring, setup, kVmPages, kIbOutOfRange, 1,
			"out of range");
	}
	if (status == B_OK) {
		status = test_fault(gpu, ring, setup, kPageHole, kIbHole, 2,
			"invalid PTE");
	}

	tear_down_context1(gpu);
	if (setup.systemArea >= 0)
		delete_area(setup.systemArea);

	if (status == B_OK) {
		Log("vm: passed: VMID 1 translates%s, faults do not stall",
			system ? " VRAM and system pages" : " VRAM pages");
	}
	return status;
}


}	// namespace gfx8
