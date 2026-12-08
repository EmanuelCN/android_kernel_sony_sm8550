/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_FIE_H
#define _LINUX_FIE_H

#include <linux/types.h>

struct cpumask;
struct rq;

#ifdef CONFIG_ARM64
void fie_init_cpu_domain(const struct cpumask *cpus, unsigned int max_freq,
			 unsigned int nominal_freq);
void fie_exit_cpu_domain(const struct cpumask *cpus);
bool fie_cpu_enabled(unsigned int cpu);
unsigned int fie_get_cpu_freq(unsigned int cpu, unsigned int max_age_ms);
void fie_update_rq_clock(struct rq *rq);
void fie_cpu_idle(bool idle);
void fie_tick(void);
bool fie_cpufreq_pressure(unsigned int cpu, unsigned int cap);
void fie_rate_set(unsigned int cpu, unsigned int freq);
#else
static inline void fie_init_cpu_domain(const struct cpumask *cpus,
				       unsigned int max_freq,
			 unsigned int nominal_freq) { }
static inline void fie_exit_cpu_domain(const struct cpumask *cpus) { }
static inline bool fie_cpu_enabled(unsigned int cpu) { return false; }
static inline unsigned int fie_get_cpu_freq(unsigned int cpu, unsigned int max_age_ms)
{
	return 0;
}
static inline void fie_update_rq_clock(struct rq *rq) { }
static inline void fie_cpu_idle(bool idle) { }
static inline void fie_tick(void) { }
static inline bool fie_cpufreq_pressure(unsigned int cpu, unsigned int cap)
{
	return false;
}
static inline void fie_rate_set(unsigned int cpu, unsigned int freq) { }
#endif

#endif /* _LINUX_FIE_H */
