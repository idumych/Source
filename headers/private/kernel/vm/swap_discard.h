/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_VM_SWAP_DISCARD_H
#define _KERNEL_VM_SWAP_DISCARD_H


#include <SupportDefs.h>


/*!	A device that keeps swapped pages in memory (zram) wants to know when a
	swap slot is freed, so it can drop what it keeps for it. The swap code
	asks for this hook with ioctl() when it adds the device, from the kernel
	only, and calls it with its swap file list lock held, often with a cache
	locked too: it must not wait for memory or for anything that could.
*/
#define B_GET_SWAP_DISCARD_HOOK	'swdh'

struct swap_discard_hook {
	void	(*discard)(void* cookie, off_t offset, off_t length);
	void*	cookie;
};


#endif	/* _KERNEL_VM_SWAP_DISCARD_H */
