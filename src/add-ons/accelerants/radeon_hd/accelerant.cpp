/*
 * Copyright 2006-2011, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Alexander von Gluck, kallisti5@unixzen.com
 */


#include "accelerant.h"

#include <AGP.h>
#include <Debug.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <AutoDeleterOS.h>

#include "accelerant_protos.h"

#include "bios.h"
#include "connector.h"
#include "display.h"
#include "displayport.h"
#include "encoder.h"
#include "gpu.h"
#include "mode.h"
#include "pll.h"
#include "utility.h"


#undef TRACE

#define TRACE_ACCELERANT
#ifdef TRACE_ACCELERANT
#	define TRACE(x...) _sPrintf("radeon_hd: " x)
#else
#	define TRACE(x...) ;
#endif

#define ERROR(x...) _sPrintf("radeon_hd: " x)


struct accelerant_info* gInfo;
display_info* gDisplay[MAX_DISPLAY];
connector_info* gConnector[ATOM_MAX_SUPPORTED_DEVICE];
gpio_info* gGPIOInfo[MAX_GPIO_PINS];


//	#pragma mark -


/*! This is the common accelerant_info initializer. It is called by
	both, the first accelerant and all clones.
*/
static status_t
init_common(int device, bool isClone)
{
	// initialize global accelerant info structure

	gInfo = (accelerant_info*)malloc(sizeof(accelerant_info));
	MemoryDeleter infoDeleter(gInfo);

	if (gInfo == NULL)
		return B_NO_MEMORY;

	memset(gInfo, 0, sizeof(accelerant_info));

	// malloc memory for active display information
	for (uint32 id = 0; id < MAX_DISPLAY; id++) {
		gDisplay[id] = (display_info*)malloc(sizeof(display_info));
		if (gDisplay[id] == NULL)
			return B_NO_MEMORY;
		memset(gDisplay[id], 0, sizeof(display_info));

		gDisplay[id]->regs = (register_info*)malloc(sizeof(register_info));
		if (gDisplay[id]->regs == NULL)
			return B_NO_MEMORY;
		memset(gDisplay[id]->regs, 0, sizeof(register_info));
	}

	// malloc for possible physical card connectors
	for (uint32 id = 0; id < ATOM_MAX_SUPPORTED_DEVICE; id++) {
		gConnector[id] = (connector_info*)malloc(sizeof(connector_info));

		if (gConnector[id] == NULL)
			return B_NO_MEMORY;
		memset(gConnector[id], 0, sizeof(connector_info));

		// Init a few things
		gConnector[id]->router.ddcValid = false;
		gConnector[id]->router.cdValid = false;
		gConnector[id]->encoder.pll.id = ATOM_PPLL_INVALID;
	}

	// malloc for card gpio pin information
	for (uint32 id = 0; id < MAX_GPIO_PINS; id++) {
		gGPIOInfo[id] = (gpio_info*)malloc(sizeof(gpio_info));

		if (gGPIOInfo[id] == NULL)
			return B_NO_MEMORY;
		memset(gGPIOInfo[id], 0, sizeof(gpio_info));
	}

	gInfo->is_clone = isClone;
	gInfo->device = device;

	gInfo->dpms_mode = B_DPMS_ON;
		// initial state

	// get basic info from driver

	radeon_get_private_data data;
	data.magic = RADEON_PRIVATE_DATA_MAGIC;

	if (ioctl(device, RADEON_GET_PRIVATE_DATA, &data,
			sizeof(radeon_get_private_data)) != 0) {
		return B_ERROR;
	}

	AreaDeleter sharedDeleter(clone_area("radeon hd shared info",
		(void**)&gInfo->shared_info, B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA,
		data.shared_info_area));
	status_t status = gInfo->shared_info_area = sharedDeleter.Get();
	if (status < B_OK) {
		TRACE("%s, failed to create shared area\n", __func__);
		return status;
	}

	AreaDeleter regsDeleter(clone_area("radeon hd regs",
		(void**)&gInfo->regs, B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA,
		gInfo->shared_info->registers_area));
	status = gInfo->regs_area = regsDeleter.Get();
	if (status < B_OK) {
		TRACE("%s, failed to create mmio area\n", __func__);
		return status;
	}

	// XXX: We *should* only need B_READ_AREA here, but AtomBIOS calls fail with it RO #19348
	gInfo->rom_area = clone_area("radeon hd AtomBIOS",
		(void**)&gInfo->rom, B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA,
		gInfo->shared_info->rom_area);

	if (gInfo->rom_area < 0) {
		TRACE("%s: Clone of AtomBIOS failed!\n", __func__);
		gInfo->shared_info->has_rom = false;
	}

	if (gInfo->rom[0] != 0x55 || gInfo->rom[1] != 0xAA)
		TRACE("%s: didn't find a VGA bios in cloned region!\n", __func__);

	infoDeleter.Detach();
	sharedDeleter.Detach();
	regsDeleter.Detach();

	return B_OK;
}


/*! Clean up data common to both primary and cloned accelerant */
static void
uninit_common(void)
{
	if (gInfo != NULL) {
		delete_area(gInfo->regs_area);
		delete_area(gInfo->shared_info_area);
		delete_area(gInfo->rom_area);

		gInfo->regs_area = gInfo->shared_info_area = -1;

		// close the file handle ONLY if we're the clone
		if (gInfo->is_clone)
			close(gInfo->device);

		free(gInfo);
	}

	for (uint32 id = 0; id < MAX_DISPLAY; id++) {
		if (gDisplay[id] != NULL) {
			free(gDisplay[id]->regs);
			free(gDisplay[id]);
		}
	}

	for (uint32 id = 0; id < ATOM_MAX_SUPPORTED_DEVICE; id++)
		free(gConnector[id]);

	for (uint32 id = 0; id < MAX_GPIO_PINS; id++)
		free(gGPIOInfo[id]);
}


//	#pragma mark - public accelerant functions


/*! Init primary accelerant */
status_t
radeon_init_accelerant(int device)
{
	TRACE("%s enter\n", __func__);

	status_t status = init_common(device, false);
	if (status != B_OK)
		return status;

	radeon_shared_info &info = *gInfo->shared_info;

	gInfo->resumeCount = atomic_get(&info.resume_count);

	init_lock(&info.accelerant_lock, "radeon hd accelerant");
	init_lock(&info.engine_lock, "radeon hd engine");

	radeon_init_bios(gInfo->rom);

	// what the firmware set up, to set it again after a suspend to RAM
	radeon_gpu_save_firmware_state();
	gInfo->backlightLevel = Read32(OUT, radeon_get_backlight_register())
		& ATOM_S2_CURRENT_BL_LEVEL_MASK;

	// probe firmware information
	radeon_gpu_probe();

	// apply GPU quirks
	radeon_gpu_quirks();

	// find GPIO pins from AtomBIOS
	gpio_populate();

	// find physical card connectors from AtomBIOS
	status = connector_probe();

	if (status != B_OK) {
		TRACE("%s: falling back to legacy connector probe.\n", __func__);
		status = connector_probe_legacy();
	}

	if (status != B_OK) {
		ERROR("%s: couldn't detect supported connectors!\n", __func__);
		radeon_uninit_accelerant();
		return status;
	}

	// print found connectors
	debug_connectors();

	// setup encoders on each connector if needed
	encoder_init();

	// program external pll clock
	pll_external_init();

	// setup link on any DisplayPort connectors
	dp_setup_connectors();

	// detect attached displays
	status = detect_displays();
	if (status != B_OK) {
		radeon_uninit_accelerant();
		return status;
	}

	// print found displays
	debug_displays();

	// create initial list of video modes
	status = create_mode_list();
	if (status != B_OK) {
		radeon_uninit_accelerant();
		return status;
	}

	radeon_gpu_mc_setup();

	// Set up data crunching + irq rings
	radeon_gpu_ring_setup();

	radeon_gpu_ring_boot(RADEON_QUEUE_TYPE_GFX_INDEX);

	radeon_retrace_init();

	TRACE("%s done\n", __func__);
	return B_OK;
}


/*! This function is called for both, the primary accelerant and all of
	its clones.
*/
void
radeon_uninit_accelerant(void)
{
	TRACE("%s enter\n", __func__);

	gInfo->mode_list = NULL;

	radeon_retrace_uninit();

	radeon_shared_info &info = *gInfo->shared_info;

	uninit_lock(&info.accelerant_lock);
	uninit_lock(&info.engine_lock);

	uninit_common();
	TRACE("%s done\n", __func__);
}


status_t
radeon_get_accelerant_device_info(accelerant_device_info* di)
{
	radeon_shared_info &info = *gInfo->shared_info;

	di->version = B_ACCELERANT_VERSION;
	strcpy(di->name, info.deviceName);

	char chipset[32];
	sprintf(chipset, "%s", gInfo->shared_info->chipsetName);
	strcpy(di->chipset, chipset);

	// add flags onto chipset name
	if ((info.chipsetFlags & CHIP_IGP) != 0)
		strcat(di->chipset, " IGP");
	if ((info.chipsetFlags & CHIP_MOBILE) != 0)
		strcat(di->chipset, " Mobile");
	if ((info.chipsetFlags & CHIP_APU) != 0)
		strcat(di->chipset, " APU");

	strcpy(di->serial_no, "None" );

	di->memory = gInfo->shared_info->graphics_memory_size;
	return B_OK;
}


//	#pragma mark - resume


/*!	Sets the GPU up again as at the first start, after a suspend to RAM. */
static status_t
radeon_resume_gpu()
{
	radeon_shared_info &info = *gInfo->shared_info;

	uint32 memSize = Read32(OUT, info.chipsetID >= RADEON_R600
		? R600_CONFIG_MEMSIZE : RADEON_CONFIG_MEMSIZE);
	if (memSize == 0xffffffff) {
		ERROR("%s: the GPU doesn't answer\n", __func__);
		return B_IO_ERROR;
	}

	// The firmware doesn't run the video BIOS on resume: post the GPU,
	// unless the BIOS scratch register says it is still posted, as amdgpu
	// does.
	bool posted = false;
	if (info.chipsetID >= RADEON_R600) {
		uint32 scratch7 = Read32(OUT, R600_SCRATCH_REG7);
		posted = (scratch7 & ATOM_S7_ASIC_INIT_COMPLETE_MASK) != 0;
		TRACE("%s: CONFIG_MEMSIZE 0x%08" B_PRIx32 ", BIOS scratch 7 0x%08"
			B_PRIx32 "\n", __func__, memSize, scratch7);
	}
	if (posted)
		TRACE("%s: the GPU is still posted\n", __func__);
	else {
		bigtime_t start = system_time();
		status_t status = atom_asic_init(gAtomContext);
		ERROR("%s: ASIC init %s after %" B_PRIdBIGTIME " us\n", __func__,
			status == B_OK ? "done" : "failed", system_time() - start);
		if (status != B_OK)
			return status;
	}

	radeon_bios_init_scratch();
	uint32 backlightRegister = radeon_get_backlight_register();
	Write32(OUT, backlightRegister, (Read32(OUT, backlightRegister)
			& ~ATOM_S2_CURRENT_BL_LEVEL_MASK) | gInfo->backlightLevel);

	radeon_gpu_quirks();
	encoder_init();
	pll_external_init();

	status_t status = radeon_gpu_restore_firmware_state();
	if (status != B_OK) {
		ERROR("%s: restoring the memory controller and display setup "
			"failed: %s\n", __func__, strerror(status));
		return status;
	}

	if (gDisplay[0]->attached)
		encoder_edp_panel_power_on(gDisplay[0]->connectorIndex);

	return B_OK;
}


/*!	Logs whether the CRTC scans out after the mode was set again. */
static void
radeon_resume_check_scanout(uint8 crtcID)
{
	if (gInfo->shared_info->dceMajor < 4)
		return;

	register_info* regs = gDisplay[crtcID]->regs;
	uint32 offset = regs->crtcOffset;
	uint32 control = Read32(CRT, EVERGREEN_CRTC_CONTROL + offset);
	uint32 position = Read32(CRT, EVERGREEN_CRTC_STATUS_POSITION + offset);
	snooze(5000);
	uint32 laterPosition
		= Read32(CRT, EVERGREEN_CRTC_STATUS_POSITION + offset);
	uint32 surface = Read32(OUT, regs->grphPrimarySurfaceAddr);
	uint32 surfaceHigh = Read32(OUT, regs->grphPrimarySurfaceAddrHigh);

	if ((control & EVERGREEN_CRTC_MASTER_EN) != 0
		&& position != laterPosition) {
		ERROR("radeon_resume: CRTC %" B_PRIu8 " scans out (control 0x%08"
			B_PRIx32 ", position 0x%08" B_PRIx32 " then 0x%08" B_PRIx32
			", surface 0x%02" B_PRIx32 "%08" B_PRIx32 ")\n", crtcID, control,
			position, laterPosition, surfaceHigh, surface);
	} else {
		ERROR("radeon_resume: CRTC %" B_PRIu8 " doesn't scan out (control "
			"0x%08" B_PRIx32 ", position 0x%08" B_PRIx32 " then 0x%08"
			B_PRIx32 ")\n", crtcID, control, position, laterPosition);
	}
}


/*!	After a suspend to RAM, which the kernel driver counts, the GPU is in
	its power-on state. This sets it up again as at the first start, and if
	\a setMode is true, sets the current display mode again, which turns the
	display on.

	It is called from the mode and DPMS hooks, which app_server serializes.
	Returns B_OK when there was nothing to do or the GPU is set up again,
	and an error if it couldn't be; the display then stays dark until the
	next resume.
*/
status_t
radeon_resume(bool setMode)
{
	radeon_shared_info &info = *gInfo->shared_info;

	int32 count = atomic_get(&info.resume_count);
	if (count == gInfo->resumeCount)
		return gInfo->resumeFailed ? B_ERROR : B_OK;

	ERROR("%s: resume generation %" B_PRId32 ", setting the GPU up again\n",
		__func__, count);

	gInfo->resumeFailed = false;
	status_t status = radeon_resume_gpu();

	// From here on the hooks use the GPU again, or know it is lost.
	gInfo->resumeCount = count;

	if (status != B_OK) {
		gInfo->resumeFailed = true;
		gDisplay[0]->powered = false;
		gInfo->dpms_mode = B_DPMS_OFF;
		ERROR("%s: failed: %s, leaving the display dark\n", __func__,
			strerror(status));
		return status;
	}

	if (!setMode || !gDisplay[0]->attached)
		return B_OK;

	display_mode mode = gDisplay[0]->currentMode;
	if (mode.timing.pixel_clock == 0) {
		ERROR("%s: no mode was set before the sleep\n", __func__);
		return B_OK;
	}

	ERROR("%s: setting the %" B_PRIu16 "x%" B_PRIu16 " mode again\n",
		__func__, mode.timing.h_display, mode.timing.v_display);
	status = radeon_set_display_mode(&mode);
	if (status != B_OK) {
		ERROR("%s: setting the mode failed: %s\n", __func__,
			strerror(status));
		return status;
	}

	// Apply the brightness level the panel had, as radeon_set_brightness()
	// does.
	uint32 connectorIndex = gDisplay[0]->connectorIndex;
	if ((gConnector[connectorIndex]->flags & ATOM_DEVICE_LCD_SUPPORT) != 0
		&& gInfo->backlightLevel != 0) {
		uint32 pixelClock = gConnector[connectorIndex]->encoder.pll.pixelClock;
		transmitter_dig_setup(connectorIndex, pixelClock, 0, 0,
			ATOM_TRANSMITTER_ACTION_BL_BRIGHTNESS_CONTROL);
		transmitter_dig_setup(connectorIndex, pixelClock, 0, 0,
			ATOM_TRANSMITTER_ACTION_LCD_BLON);
	}

	radeon_resume_check_scanout(0);
	ERROR("%s: done\n", __func__);
	return B_OK;
}


//	#pragma mark - retrace


/*!	Wakes those waiting for the vertical retrace. */
static void
release_retrace_waiters()
{
	int32 count;
	if (get_sem_count(gInfo->retraceSemaphore, &count) == B_OK && count < 0)
		release_sem_etc(gInfo->retraceSemaphore, -count, B_DO_NOT_RESCHEDULE);
}


/*!	The driver gets no vertical blank interrupt, so this follows the CRTC
	instead: it reads where the scanout is, sleeps until just before the
	vertical blank, waits for the blank to begin, and then wakes those
	waiting for the retrace, such as app_server's compositor.

	After a suspend to RAM, until the GPU is set up again, and whenever the
	CRTC doesn't run the mode set, its registers say nothing useful: then
	the waiters are woken at about 60 Hz instead.
*/
static status_t
retrace_thread(void*)
{
	while (!gInfo->retraceQuit) {
		display_info* display = gDisplay[0];
		if (display == NULL || display->regs == NULL) {
			snooze(16667);
			release_retrace_waiters();
			continue;
		}
		const display_timing& timing = display->currentMode.timing;
		bool resumed = atomic_get(&gInfo->shared_info->resume_count)
			!= gInfo->resumeCount;
		if (resumed || !display->attached || !display->powered
			|| timing.pixel_clock == 0 || timing.h_total == 0
			|| timing.v_total == 0) {
			// nothing is shown: keep waiters going at about 60 Hz
			snooze(16667);
			release_retrace_waiters();
			continue;
		}

		uint32 offset = display->regs->crtcOffset;
		uint32 control = Read32(CRT, EVERGREEN_CRTC_CONTROL + offset);
		uint32 vTotal
			= (Read32(CRT, EVERGREEN_CRTC_V_TOTAL + offset) & 0x3fff) + 1;
		uint32 modeVTotal = timing.v_total;
		if ((control & EVERGREEN_CRTC_MASTER_EN) == 0
			|| vTotal < modeVTotal / 2 || vTotal > modeVTotal * 2) {
			// the CRTC isn't running the mode set (or the GPU is gone)
			snooze(16667);
			release_retrace_waiters();
			continue;
		}
		uint32 vBlankStart
			= Read32(CRT, EVERGREEN_CRTC_V_BLANK_START_END + offset) & 0x3fff;
		uint32 position
			= Read32(CRT, EVERGREEN_CRTC_STATUS_POSITION + offset) & 0x3fff;

		// pixel_clock is in kHz
		bigtime_t lineTime = (bigtime_t)timing.h_total * 1000
			/ timing.pixel_clock;
		if (lineTime < 1)
			lineTime = 1;
		bigtime_t frameTime = lineTime * vTotal;

		uint32 lines = (vBlankStart + vTotal - position) % vTotal;
		if (lines > 2)
			snooze((lines - 2) * lineTime);

		// Wait for the blank to begin; give up after a frame, should the
		// registers not say what is expected.
		bigtime_t deadline = system_time() + frameTime;
		while ((Read32(CRT, EVERGREEN_CRTC_STATUS + offset) & 1) == 0
			&& system_time() < deadline && !gInfo->retraceQuit) {
			snooze(max_c(lineTime / 2, 20));
		}

		release_retrace_waiters();

		// and for it to end, so that one blank wakes the waiters once
		deadline = system_time() + frameTime;
		while ((Read32(CRT, EVERGREEN_CRTC_STATUS + offset) & 1) != 0
			&& system_time() < deadline && !gInfo->retraceQuit) {
			snooze(max_c(lineTime, 20));
		}
	}
	return B_OK;
}


void
radeon_retrace_init()
{
	gInfo->retraceSemaphore = -1;
	gInfo->retraceThread = -1;
	gInfo->retraceQuit = false;

	// The CRTC registers used are where they are from Evergreen (DCE 4) on.
	if (gInfo->shared_info->dceMajor < 4)
		return;

	gInfo->retraceSemaphore = create_sem(0, "radeon hd retrace");
	if (gInfo->retraceSemaphore < 0)
		return;

	gInfo->retraceThread = spawn_thread(&retrace_thread, "radeon hd retrace",
		B_REAL_TIME_DISPLAY_PRIORITY, NULL);
	if (gInfo->retraceThread < 0) {
		delete_sem(gInfo->retraceSemaphore);
		gInfo->retraceSemaphore = -1;
		return;
	}
	resume_thread(gInfo->retraceThread);
}


void
radeon_retrace_uninit()
{
	if (gInfo->retraceThread >= 0) {
		gInfo->retraceQuit = true;
		status_t result;
		wait_for_thread(gInfo->retraceThread, &result);
		gInfo->retraceThread = -1;
	}
	if (gInfo->retraceSemaphore >= 0) {
		delete_sem(gInfo->retraceSemaphore);
		gInfo->retraceSemaphore = -1;
	}
}


sem_id
radeon_accelerant_retrace_semaphore()
{
	return gInfo->retraceSemaphore;
}
