/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2024 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

#ifndef _FIE_H_
#define _FIE_H_

#include <linux/cpumask.h>
#include <linux/types.h>

struct cpumask;
struct rq;

struct fie_rate_info {
	u64 set_time;
	u64 last_change;
	unsigned int freq;
};

#ifdef CONFIG_ARM64
void fie_cpu_idle(bool idle);
bool fie_cpu_enabled(void);
unsigned int fie_get_cpu_freq(unsigned int cpu, unsigned int max_age_ms);
void fie_cpufreq_ready(bool ready);
void fie_update_rq_clock(struct rq *rq);
void fie_init_cpu_domain(const struct cpumask *cpus, unsigned int max_freq);
bool fie_cpufreq_pressure(unsigned int cpu, unsigned int cap);
void fie_rate_set(int cpu, unsigned int freq);
#else
static inline void fie_cpu_idle(bool idle) { }
static inline bool fie_cpu_enabled(void) { return false; }
static inline unsigned int fie_get_cpu_freq(unsigned int cpu, unsigned int max_age_ms)
{
	return 0;
}
static inline void fie_cpufreq_ready(bool ready) { }
static inline void fie_update_rq_clock(struct rq *rq) { }
static inline void fie_init_cpu_domain(const struct cpumask *cpus, unsigned int max_freq) { }
static inline bool fie_cpufreq_pressure(unsigned int cpu, unsigned int cap)
{
	return false;
}
static inline void fie_rate_set(int cpu, unsigned int freq) { }
#endif

#endif /* _FIE_H_ */
