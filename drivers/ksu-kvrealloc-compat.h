/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KSU_KVREALLOC_COMPAT_H
#define _KSU_KVREALLOC_COMPAT_H

#include <linux/slab.h>

/*
 * KernelSU uses the four-argument form on 6.6. The backported allocator
 * determines the old allocation size itself.
 */
#undef kvrealloc
#define kvrealloc(p, old_size, new_size, flags) \
	kvrealloc_node(p, new_size, flags, NUMA_NO_NODE)

#endif
