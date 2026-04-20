/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_FIE_H
#define _LINUX_FIE_H

#include <linux/types.h>

struct cpumask;
struct rq;

#ifdef CONFIG_ARM64
void fie_init_cpu_domain(const struct cpumask *cpus, unsigned int max_freq);
void fie_exit_cpu_domain(const struct cpumask *cpus);
bool fie_cpu_enabled(unsigned int cpu);
void fie_update_rq_clock(struct rq *rq);
void fie_cpu_idle(bool idle);
#else
static inline void fie_init_cpu_domain(const struct cpumask *cpus,
				       unsigned int max_freq) { }
static inline void fie_exit_cpu_domain(const struct cpumask *cpus) { }
static inline bool fie_cpu_enabled(unsigned int cpu) { return false; }
static inline void fie_update_rq_clock(struct rq *rq) { }
static inline void fie_cpu_idle(bool idle) { }
#endif

#endif /* _LINUX_FIE_H */
