/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

// Indirect buffers: packets in a buffer of their own, which the gfx ring
// runs with PACKET3_INDIRECT_BUFFER. This is how clients will submit work:
// they fill an IB, the driver puts one small packet on the ring.
//
// Ported-from: Linux v6.12 drivers/gpu/drm/amd/amdgpu/gfx_v8_0.c
// Ported-from-license: MIT


#include "Steps.h"
#include "RingInternal.h"

#include <string.h>

#include "Diagnose.h"

#include "vid.h"
#include "gfx_8_0_d.h"
#include "gfx_8_0_sh_mask.h"


namespace gfx8 {


// gfx_v8_0_ring_funcs_gfx.nop: a type-3 NOP of count 0x3fff is one dword.
static const uint32 kIbNop = PACKET3(PACKET3_NOP, 0x3fff);
static const uint32 kIbAlignMask = 7;
	// amdgpu_ring_generic_pad_ib pads to the ring's align_mask; 8 dwords is
	// what the CP fetches at once

// The test buffer: dword 0 gets the WRITE_DATA, the fill goes to
// [kFillStart, kFillStart + kFillDwords), the rest keeps kBackground.
static const uint32 kBackground = 0x11111111;
static const uint32 kWriteValue = 0x1b0c0de0;
static const uint32 kFillValue = 0x0ff1ce10;
static const uint32 kFillStart = 64;
static const uint32 kFillDwords = 256;


uint32
pad_ib(uint32* ib, uint32 count)
{
	while ((count & kIbAlignMask) != 0)
		ib[count++] = kIbNop;
	return count;
}


void
emit_indirect_buffer(Ring& ring, uint64 address, uint32 dwords, uint32 vmid)
{
	// gfx_v8_0_ring_emit_ib_gfx(): the DE's IB (not the CE's), its address
	// dword aligned, the size in dwords and the VMID in the control dword.
	ring_write(ring, PACKET3(PACKET3_INDIRECT_BUFFER, 2));
	ring_write(ring, (uint32)address & 0xfffffffc);
	ring_write(ring, (uint32)(address >> 32) & 0xffff);
	ring_write(ring, dwords | (vmid << 24));
}


static status_t
fail(Gpu& gpu, const char* why, status_t status)
{
	Log("ib: %s", why);
	DumpGfxHang(gpu, why);
	return status;
}


status_t
TestIndirectBuffer(Gpu& gpu, Ring& ring)
{
	GpuMemory ib;
	GpuMemory target;
	status_t status = gpu.Allocate(4096, ib);
	if (status == B_OK)
		status = gpu.Allocate(4096, target);
	if (status != B_OK) {
		Log("ib: no GPU memory for the IB and its target");
		return status;
	}

	volatile uint32* data = (volatile uint32*)target.cpu;
	uint32 targetDwords = target.size / 4;
	for (uint32 i = 0; i < targetDwords; i++)
		data[i] = kBackground;

	// The packets: a WRITE_DATA to dword 0 and a CP DMA fill of 1 KB, as
	// steps 6 and 7 put them on the ring.
	uint32 packets[32];
	uint32 count = 0;
	packets[count++] = PACKET3(PACKET3_WRITE_DATA, 3);
	packets[count++] = WRITE_DATA_DST_SEL(5) | WR_CONFIRM;
	packets[count++] = (uint32)target.gpu;
	packets[count++] = (uint32)(target.gpu >> 32);
	packets[count++] = kWriteValue;

	uint64 fill = target.gpu + kFillStart * 4;
	packets[count++] = PACKET3(PACKET3_DMA_DATA, 5);
	packets[count++] = PACKET3_DMA_DATA_ENGINE(0) | PACKET3_DMA_DATA_DST_SEL(0)
		| PACKET3_DMA_DATA_SRC_SEL(2) | PACKET3_DMA_DATA_CP_SYNC;
	packets[count++] = kFillValue;
	packets[count++] = 0;
	packets[count++] = (uint32)fill;
	packets[count++] = (uint32)(fill >> 32);
	packets[count++] = kFillDwords * 4;
	count = pad_ib(packets, count);

	volatile uint32* ibCpu = (volatile uint32*)ib.cpu;
	for (uint32 i = 0; i < count; i++)
		ibCpu[i] = packets[i];
	flush_hdp(gpu);

	Log("ib: IB at MC 0x%" B_PRIx64 ", %" B_PRIu32 " dwords: WRITE_DATA 0x%08"
		B_PRIx32 " to MC 0x%" B_PRIx64 ", DMA_DATA fill of %" B_PRIu32
		" bytes with 0x%08" B_PRIx32 " at MC 0x%" B_PRIx64, ib.gpu, count,
		kWriteValue, target.gpu, kFillDwords * 4, kFillValue, fill);
	for (uint32 i = 0; i < count; i += 4) {
		Log("ib:   [%2" B_PRIu32 "] %08" B_PRIx32 " %08" B_PRIx32 " %08"
			B_PRIx32 " %08" B_PRIx32, i, packets[i], packets[i + 1],
			packets[i + 2], packets[i + 3]);
	}

	status = ring_alloc(gpu, ring, 4);
	if (status != B_OK)
		return fail(gpu, "ring stuck before the IB", status);
	emit_indirect_buffer(ring, ib.gpu, count, 0);
	ring_commit(gpu, ring);
	Log("ib: INDIRECT_BUFFER (VMID 0) committed, wptr 0x%" B_PRIx32,
		ring.wptr);

	status = fence_and_wait(gpu, ring, "ib");
	if (status != B_OK)
		return fail(gpu, "fence after the IB timed out", status);

	// The CP's view of the last IB it ran.
	Log("ib: CP_IB1_BASE 0x%08" B_PRIx32 "%08" B_PRIx32 " CP_IB1_BUFSZ %"
		B_PRIu32 " (dwords left)", gpu.Read(mmCP_IB1_BASE_HI),
		gpu.Read(mmCP_IB1_BASE_LO),
		gpu.Read(mmCP_IB1_BUFSZ) & CP_IB1_BUFSZ__IB1_BUFSZ_MASK);

	invalidate_hdp(gpu);
	uint32 bad = 0;
	for (uint32 i = 0; i < targetDwords; i++) {
		uint32 want = kBackground;
		if (i == 0)
			want = kWriteValue;
		else if (i >= kFillStart && i < kFillStart + kFillDwords)
			want = kFillValue;
		uint32 value = data[i];
		if (value != want) {
			if (bad++ < 8) {
				Log("ib: dword %" B_PRIu32 " is 0x%08" B_PRIx32 ", want 0x%08"
					B_PRIx32, i, value, want);
			}
		}
	}
	Log("ib: dword 0 0x%08" B_PRIx32 ", fill first 0x%08" B_PRIx32 " last 0x%08"
		B_PRIx32 ", around it 0x%08" B_PRIx32 " 0x%08" B_PRIx32, data[0],
		data[kFillStart], data[kFillStart + kFillDwords - 1],
		data[kFillStart - 1], data[kFillStart + kFillDwords]);
	if (bad != 0) {
		Log("ib: %" B_PRIu32 " of %" B_PRIu32 " dwords wrong", bad,
			targetDwords);
		return fail(gpu, "the IB's writes are wrong", B_ERROR);
	}

	Log("ib: passed, the IB's WRITE_DATA and fill arrived");
	return B_OK;
}


}	// namespace gfx8
