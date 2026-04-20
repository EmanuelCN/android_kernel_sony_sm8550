// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2024-2025 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

#include <linux/cpuhotplug.h>
#include <linux/fie.h>
#include <linux/units.h>
#include <asm/arch_timer.h>
#include <asm/cpufeature.h>
#include <asm/cputype.h>

#include "sched.h"

struct fie_sample {
	u64 core;
	u64 constant;
};

struct fie_domain;

struct fie_cpu {
	struct fie_domain *domain;
	raw_spinlock_t lock;
	struct fie_sample prev;
	struct fie_sample window;
	bool use_timer;
	bool initialized;
	bool idle;
	bool ready;
	bool stale;
};

struct fie_domain {
	struct fie_cpu __percpu *samples;
	unsigned int max_freq;
};

static DEFINE_MUTEX(fie_domains_lock);
static DEFINE_PER_CPU(struct fie_cpu __rcu *, fie_cpu_data);
static unsigned long fie_timer_rate __read_mostly;
static u64 fie_min_sample __read_mostly;

void fie_init_cpu_domain(const struct cpumask *cpus, unsigned int max_freq)
{
	struct fie_domain *domain;
	int cpu;

	if (!fie_timer_rate || !max_freq || cpumask_empty(cpus))
		return;

	mutex_lock(&fie_domains_lock);
	for_each_cpu(cpu, cpus)
		if (rcu_access_pointer(per_cpu(fie_cpu_data, cpu)))
			goto unlock;

	domain = kzalloc(sizeof(*domain), GFP_KERNEL);
	if (!domain)
		goto unlock;

	domain->samples = alloc_percpu(struct fie_cpu);
	if (!domain->samples) {
		kfree(domain);
		goto unlock;
	}
	domain->max_freq = max_freq;

	for_each_cpu(cpu, cpus) {
		struct fie_cpu *sample = per_cpu_ptr(domain->samples, cpu);

		sample->domain = domain;
		raw_spin_lock_init(&sample->lock);
		rcu_assign_pointer(per_cpu(fie_cpu_data, cpu), sample);
	}

unlock:
	mutex_unlock(&fie_domains_lock);
}
EXPORT_SYMBOL_GPL(fie_init_cpu_domain);

void fie_exit_cpu_domain(const struct cpumask *cpus)
{
	struct fie_cpu *sample;
	struct fie_domain *domain;
	int cpu;

	if (cpumask_empty(cpus))
		return;

	mutex_lock(&fie_domains_lock);
	sample = rcu_dereference_protected(per_cpu(fie_cpu_data, cpumask_first(cpus)),
					    lockdep_is_held(&fie_domains_lock));
	if (sample) {
		domain = sample->domain;
		for_each_cpu(cpu, cpus)
			RCU_INIT_POINTER(per_cpu(fie_cpu_data, cpu), NULL);

		synchronize_rcu();
		free_percpu(domain->samples);
		kfree(domain);
	}
	mutex_unlock(&fie_domains_lock);
}
EXPORT_SYMBOL_GPL(fie_exit_cpu_domain);

bool fie_cpu_enabled(unsigned int cpu)
{
	struct fie_cpu *sample;
	bool enabled = false;

	if (!rcu_access_pointer(per_cpu(fie_cpu_data, cpu)))
		return false;

	rcu_read_lock();
	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (sample)
		enabled = READ_ONCE(sample->ready);
	rcu_read_unlock();

	return enabled;
}

static struct fie_sample fie_read_counters(bool use_timer)
{
	struct fie_sample count;

	isb();
	count.constant = use_timer ? arch_timer_read_counter() :
				    read_sysreg_s(SYS_AMEVCNTR0_CONST_EL0);
	count.core = read_sysreg_s(SYS_AMEVCNTR0_CORE_EL0);

	return count;
}

static unsigned int fie_sample_freq(const struct fie_cpu *sample,
				    const struct fie_sample *window)
{
	u64 hz = mul_u64_u64_div_u64(window->core, fie_timer_rate,
				    window->constant);

	return min_t(u64, div_u64(hz, HZ_PER_KHZ), sample->domain->max_freq);
}

/* Read counters only on their owning CPU, with interrupts disabled. */
static void fie_sample_cpu(struct fie_cpu *sample, int cpu)
{
	struct fie_sample count;

	if (!cpu_has_amu_feat(cpu) || sample->idle)
		return;

	if (!sample->initialized) {
		u32 midr = read_cpuid_id();

		/* The A510 AMU constant counter can stop after CPU hotplug. */
		sample->use_timer = MIDR_IMPLEMENTOR(midr) == ARM_CPU_IMP_ARM &&
			MIDR_PARTNUM(midr) == ARM_CPU_PART_CORTEX_A510;
		sample->prev = fie_read_counters(sample->use_timer);
		sample->initialized = true;
		return;
	}

	count = fie_read_counters(sample->use_timer);
	if (count.constant > sample->prev.constant && count.core > sample->prev.core) {
		if (sample->stale && count.constant - sample->prev.constant >= fie_min_sample)
			sample->window = (struct fie_sample){ };
		sample->window.core += count.core - sample->prev.core;
		sample->window.constant += count.constant - sample->prev.constant;
	} else if (count.constant < sample->prev.constant || count.core < sample->prev.core) {
		sample->window = (struct fie_sample){ };
		WRITE_ONCE(sample->ready, false);
	}
	sample->prev = count;
}

static void fie_update_cpu(int cpu, bool local, bool publish)
{
	struct fie_cpu *sample;
	unsigned int freq;

	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (!sample || !cpu_active(cpu))
		return;

	raw_spin_lock(&sample->lock);
	if (local)
		fie_sample_cpu(sample, cpu);

	if (publish && sample->window.constant >= fie_min_sample) {
		freq = fie_sample_freq(sample, &sample->window);
		sample->window = (struct fie_sample){ };
		sample->stale = false;
		if (freq) {
			WRITE_ONCE(per_cpu(arch_freq_scale, cpu),
				   (freq << SCHED_CAPACITY_SHIFT) / sample->domain->max_freq);
			WRITE_ONCE(sample->ready, true);
		}
	} else if (publish && sample->window.constant) {
		sample->stale = true;
	}
	raw_spin_unlock(&sample->lock);
}

/* Refresh the scale before update_rq_clock_task() feeds time into PELT. */
void fie_update_rq_clock(struct rq *rq)
{
	int cpu = raw_smp_processor_id();
	int rq_cpu = cpu_of(rq);

	if (!rcu_access_pointer(per_cpu(fie_cpu_data, cpu)) &&
	    (rq_cpu == cpu || !rcu_access_pointer(per_cpu(fie_cpu_data, rq_cpu))))
		return;

	rcu_read_lock();
	fie_update_cpu(cpu, true, rq_cpu == cpu);
	if (rq_cpu != cpu)
		fie_update_cpu(rq_cpu, false, true);
	rcu_read_unlock();
}

void fie_cpu_idle(bool idle)
{
	int cpu = raw_smp_processor_id();
	struct fie_cpu *sample;

	rcu_read_lock();
	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (sample && cpu_active(cpu)) {
		raw_spin_lock(&sample->lock);
		if (idle)
			fie_sample_cpu(sample, cpu);
		else if (sample->initialized)
			sample->prev = fie_read_counters(sample->use_timer);
		sample->idle = idle;
		raw_spin_unlock(&sample->lock);
	}
	rcu_read_unlock();
}

static int fie_reset_cpu(unsigned int cpu)
{
	struct fie_cpu *sample;
	unsigned long flags;

	rcu_read_lock();
	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (sample) {
		raw_spin_lock_irqsave(&sample->lock, flags);
		sample->window = (struct fie_sample){ };
		sample->initialized = false;
		sample->stale = false;
		sample->idle = false;
		WRITE_ONCE(sample->ready, false);
		raw_spin_unlock_irqrestore(&sample->lock, flags);
	}
	rcu_read_unlock();

	return 0;
}

static int __init fie_init(void)
{
	int ret;

	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, "sched/fie:online",
				       fie_reset_cpu, fie_reset_cpu);
	if (ret < 0)
		return ret;

	fie_timer_rate = arch_timer_get_rate();
	/* Match the B branch's 3 us minimum sample window. */
	fie_min_sample = DIV_ROUND_UP(fie_timer_rate * 3, USEC_PER_SEC);

	return 0;
}
subsys_initcall(fie_init);
