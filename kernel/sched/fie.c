// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2024-2025 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

#include <linux/cpuhotplug.h>
#include <linux/fie.h>
#include <linux/topology.h>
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
	struct fie_sample throttle_window;
	u64 last_count;
	u64 throttle_after;
	u64 window_start;
	u64 window_end;
	u64 freq_sample_end;
	unsigned int freq_khz;
	bool use_timer;
	bool initialized;
	bool idle;
	bool stale;
};

struct fie_domain {
	struct fie_cpu __percpu *samples;
	struct cpumask cpus;
	struct cpumask idle_cpus;
	raw_spinlock_t pressure_lock;
	unsigned int max_freq;
	unsigned int nominal_freq;
	unsigned int rate;
	unsigned int ramp_rate;
	unsigned int prev_ramp_rate;
	unsigned int measured_cap;
	unsigned int cpufreq_cap;
	u64 rate_since;
	u64 ramp_start;
	u64 last_measurement;
	/* Lowest vote per CPU's sampling window, protected by pressure_lock. */
	unsigned int min_rate[];
};

static DEFINE_MUTEX(fie_domains_lock);
static DEFINE_PER_CPU(struct fie_cpu __rcu *, fie_cpu_data);
static unsigned long fie_timer_rate __read_mostly;
static u64 fie_min_sample __read_mostly;
static u64 fie_ramp_time __read_mostly;
static u64 fie_max_throttle_age __read_mostly;

void fie_init_cpu_domain(const struct cpumask *cpus, unsigned int max_freq,
			 unsigned int nominal_freq)
{
	struct fie_domain *domain;
	int cpu;

	if (!fie_timer_rate || !max_freq || cpumask_empty(cpus))
		return;

	mutex_lock(&fie_domains_lock);
	for_each_cpu(cpu, cpus)
		if (rcu_access_pointer(per_cpu(fie_cpu_data, cpu)))
			goto unlock;

	domain = kzalloc(struct_size(domain, min_rate, nr_cpu_ids), GFP_KERNEL);
	if (!domain)
		goto unlock;

	domain->samples = alloc_percpu(struct fie_cpu);
	if (!domain->samples) {
		kfree(domain);
		goto unlock;
	}
	cpumask_copy(&domain->cpus, cpus);
	raw_spin_lock_init(&domain->pressure_lock);
	domain->max_freq = max_freq;
	domain->nominal_freq = nominal_freq ?: max_freq;
	domain->measured_cap = UINT_MAX;
	domain->cpufreq_cap = UINT_MAX;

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
		arch_update_hw_pressure(&domain->cpus, UINT_MAX);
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
		enabled = READ_ONCE(sample->freq_khz) != 0;
	rcu_read_unlock();

	return enabled;
}

static unsigned int fie_recent_freq(struct fie_cpu *sample, u64 max_age)
{
	unsigned long flags;
	unsigned int freq = 0;

	raw_spin_lock_irqsave(&sample->lock, flags);
	if (sample->freq_khz &&
	    arch_timer_read_counter() - sample->freq_sample_end <= max_age)
		freq = sample->freq_khz;
	raw_spin_unlock_irqrestore(&sample->lock, flags);

	return freq;
}

unsigned int fie_get_cpu_freq(unsigned int cpu, unsigned int max_age_ms)
{
	u64 max_age = (u64)fie_timer_rate * max_age_ms / MSEC_PER_SEC;
	struct fie_domain *domain;
	struct fie_cpu *sample;
	unsigned int freq = 0;
	unsigned int peer;

	rcu_read_lock();
	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (!sample)
		goto out;

	if (cpu_active(cpu))
		freq = fie_recent_freq(sample, max_age);
	if (freq)
		goto out;

	/* An active sibling can measure the same frequency domain. */
	domain = sample->domain;
	for_each_cpu_and(peer, &domain->cpus, cpu_active_mask) {
		if (peer == cpu || idle_cpu(peer))
			continue;
		freq = fie_recent_freq(per_cpu_ptr(domain->samples, peer), max_age);
		if (freq)
			break;
	}
out:
	rcu_read_unlock();
	return freq;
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
	struct fie_sample count, delta;
	u64 now;

	if (!cpu_has_amu_feat(cpu) || sample->idle)
		return;

	if (!sample->initialized) {
		u32 midr = read_cpuid_id();

		/* The A510 AMU constant counter can stop after CPU hotplug. */
		sample->use_timer = MIDR_IMPLEMENTOR(midr) == ARM_CPU_IMP_ARM &&
			MIDR_PARTNUM(midr) == ARM_CPU_PART_CORTEX_A510;
		sample->prev = fie_read_counters(sample->use_timer);
		sample->last_count = arch_timer_read_counter();
		sample->throttle_after = sample->last_count + fie_ramp_time;
		sample->initialized = true;
		return;
	}

	count = fie_read_counters(sample->use_timer);
	now = arch_timer_read_counter();
	if (count.constant > sample->prev.constant && count.core > sample->prev.core) {
		delta.core = count.core - sample->prev.core;
		delta.constant = count.constant - sample->prev.constant;
		if (sample->stale && delta.constant >= fie_min_sample)
			sample->window = (struct fie_sample){ };
		sample->window.core += delta.core;
		sample->window.constant += delta.constant;
		sample->window_end = now;

		/* Keep wake-up transients in the PELT scale, out of pressure. */
		if (sample->last_count >= sample->throttle_after) {
			if (!sample->throttle_window.constant)
				sample->window_start = sample->last_count;
			sample->throttle_window.core += delta.core;
			sample->throttle_window.constant += delta.constant;
		}
	} else if (count.constant < sample->prev.constant || count.core < sample->prev.core) {
		sample->window = (struct fie_sample){ };
		sample->throttle_window = (struct fie_sample){ };
		WRITE_ONCE(sample->freq_khz, 0);
	}
	sample->prev = count;
	sample->last_count = now;
}

static void fie_set_cap(struct fie_domain *domain, unsigned int *source,
			unsigned int cap)
{
	unsigned int prev = min(domain->measured_cap, domain->cpufreq_cap);

	WRITE_ONCE(*source, cap);
	cap = min(domain->measured_cap, domain->cpufreq_cap);
	if (prev != cap)
		arch_update_hw_pressure(&domain->cpus, cap);
}

bool fie_cpufreq_pressure(unsigned int cpu, unsigned int cap)
{
	struct fie_cpu *sample;
	struct fie_domain *domain;
	unsigned long flags;
	bool handled = false;

	rcu_read_lock();
	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (sample) {
		domain = sample->domain;
		raw_spin_lock_irqsave(&domain->pressure_lock, flags);
		fie_set_cap(domain, &domain->cpufreq_cap, cap);
		raw_spin_unlock_irqrestore(&domain->pressure_lock, flags);
		handled = true;
	}
	rcu_read_unlock();

	return handled;
}
EXPORT_SYMBOL_GPL(fie_cpufreq_pressure);

/* Called under pressure_lock when the non-boost target changes. */
static void fie_update_rate(struct fie_domain *domain, unsigned int freq)
{
	u64 now = arch_timer_read_counter();
	int cpu;

	/*
	 * Keep the lowest vote in this ramp interval and the preceding
	 * one. This covers overlapping ramps at a tick boundary without
	 * carrying a low vote forward indefinitely.
	 */
	if (now - domain->ramp_start >= fie_ramp_time) {
		if (now - domain->rate_since < fie_ramp_time)
			domain->prev_ramp_rate = domain->ramp_rate;
		else
			domain->prev_ramp_rate = domain->rate;
		domain->ramp_start = now;
		domain->ramp_rate = freq;
	} else {
		domain->ramp_rate = min(domain->ramp_rate, freq);
	}

	/*
	 * Siblings have independent measurement windows. Keep the lowest
	 * vote each could have seen, including intermediate downscales
	 * between ticks.
	 */
	if (freq < domain->rate) {
		for_each_cpu(cpu, &domain->cpus)
			domain->min_rate[cpu] = min(domain->min_rate[cpu], freq);
	}
	domain->rate = freq;
	domain->rate_since = now;
	if (!freq)
		fie_set_cap(domain, &domain->measured_cap, UINT_MAX);
}

void fie_rate_set(unsigned int cpu, unsigned int freq)
{
	struct fie_cpu *sample;
	struct fie_domain *domain;
	unsigned long flags;

	rcu_read_lock();
	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (sample) {
		domain = sample->domain;
		raw_spin_lock_irqsave(&domain->pressure_lock, flags);
		freq = min(freq, domain->nominal_freq);
		if (domain->rate != freq)
			fie_update_rate(domain, freq);
		raw_spin_unlock_irqrestore(&domain->pressure_lock, flags);
	}
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(fie_rate_set);

void fie_tick(void)
{
	struct fie_cpu *sample;
	struct fie_domain *domain;
	unsigned int freq, rate;
	int cpu = smp_processor_id();
	u64 start, end, ramp_end;

	rcu_read_lock();
	sample = rcu_dereference(*this_cpu_ptr(&fie_cpu_data));
	if (!sample || !cpu_active(cpu))
		goto unlock_rcu;

	raw_spin_lock(&sample->lock);
	start = sample->window_start;
	end = sample->last_count;
	freq = sample->throttle_window.constant >= fie_min_sample ?
		fie_sample_freq(sample, &sample->throttle_window) : 0;
	sample->throttle_window = (struct fie_sample){ };
	raw_spin_unlock(&sample->lock);

	domain = sample->domain;
	if (!freq && READ_ONCE(domain->measured_cap) == UINT_MAX)
		goto unlock_rcu;

	raw_spin_lock(&domain->pressure_lock);
	/*
	 * A mixed window is evidence of throttling only below every request
	 * that could have contributed to it. Comparing with the latest vote
	 * alone would mistake a normal upshift for a hardware limit.
	 */
	ramp_end = domain->rate_since + fie_ramp_time;
	rate = domain->rate;
	if (start < ramp_end)
		rate = min(rate, domain->min_rate[cpu]);

	/* Carry an unfinished ramp across the tick boundary. */
	domain->min_rate[cpu] = end < ramp_end ?
				min(domain->prev_ramp_rate, domain->ramp_rate) : domain->rate;

	if (!freq || !rate || end < domain->rate_since) {
		/*
		 * Siblings can alternate short wakeups without ever idling
		 * together. After two ticks without a valid measurement,
		 * retire only the unconfirmed AMU cap.
		 */
		if (arch_timer_read_counter() - domain->last_measurement >= fie_max_throttle_age)
			fie_set_cap(domain, &domain->measured_cap, UINT_MAX);
		goto unlock_pressure;
	}
	if (end <= domain->last_measurement)
		goto unlock_pressure;

	/* Ignore frequencies within about 5% of target. */
	if ((u64)freq * 1078 >= (u64)rate * 1024)
		freq = UINT_MAX;

	domain->last_measurement = end;
	fie_set_cap(domain, &domain->measured_cap, freq);

unlock_pressure:
	raw_spin_unlock(&domain->pressure_lock);
unlock_rcu:
	rcu_read_unlock();
}

static void fie_set_idle(struct fie_domain *domain, int cpu, bool idle)
{
	int active;

	raw_spin_lock(&domain->pressure_lock);
	if (idle) {
		cpumask_set_cpu(cpu, &domain->idle_cpus);
		for_each_cpu_and(active, &domain->cpus, cpu_active_mask)
			if (!cpumask_test_cpu(active, &domain->idle_cpus))
				goto unlock;
		domain->last_measurement = arch_timer_read_counter();
		fie_set_cap(domain, &domain->measured_cap, UINT_MAX);
	} else {
		cpumask_clear_cpu(cpu, &domain->idle_cpus);
		domain->min_rate[cpu] = domain->rate;
	}
unlock:
	raw_spin_unlock(&domain->pressure_lock);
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
			/* A remote runqueue can publish an older sample. */
			sample->freq_sample_end = sample->window_end;
			WRITE_ONCE(sample->freq_khz, freq);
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
		else if (sample->initialized) {
			sample->prev = fie_read_counters(sample->use_timer);
			sample->last_count = arch_timer_read_counter();
			sample->throttle_after = sample->last_count + fie_ramp_time;
			sample->throttle_window = (struct fie_sample){ };
		}
		sample->idle = idle;
		raw_spin_unlock(&sample->lock);
		fie_set_idle(sample->domain, cpu, idle);
	}
	rcu_read_unlock();
}

static int fie_reset_cpu(unsigned int cpu, bool offline)
{
	struct fie_cpu *sample;
	unsigned long flags;

	rcu_read_lock();
	sample = rcu_dereference(per_cpu(fie_cpu_data, cpu));
	if (sample) {
		raw_spin_lock_irqsave(&sample->lock, flags);
		sample->window = (struct fie_sample){ };
		sample->throttle_window = (struct fie_sample){ };
		sample->initialized = false;
		sample->idle = false;
		sample->stale = false;
		WRITE_ONCE(sample->freq_khz, 0);
		raw_spin_unlock(&sample->lock);
		fie_set_idle(sample->domain, cpu, offline);
		local_irq_restore(flags);
	}
	rcu_read_unlock();

	return 0;
}

static int fie_online_cpu(unsigned int cpu)
{
	return fie_reset_cpu(cpu, false);
}

static int fie_offline_cpu(unsigned int cpu)
{
	return fie_reset_cpu(cpu, true);
}

static int __init fie_init(void)
{
	int ret;

	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, "sched/fie:online",
				       fie_online_cpu, fie_offline_cpu);
	if (ret < 0)
		return ret;

	fie_timer_rate = arch_timer_get_rate();
	/* Match the B branch's 3 us minimum sample window. */
	fie_min_sample = DIV_ROUND_UP(fie_timer_rate * 3, USEC_PER_SEC);
	fie_ramp_time = DIV_ROUND_UP(fie_timer_rate * 500, USEC_PER_SEC);
	fie_max_throttle_age = DIV_ROUND_UP(2 * fie_timer_rate, HZ);

	return 0;
}
subsys_initcall(fie_init);
