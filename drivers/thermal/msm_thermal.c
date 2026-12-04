// SPDX-License-Identifier: GPL-2.0-only
/*
 * msm_thermal userspace interface for the vendor thermal-engine, as on the
 * OnePlus 3/3T 4.4 kernel (drivers/thermal/msm_thermal.c and
 * msm_thermal-dev.c).
 *
 * The vendor thermal-engine finds its sensors by thermal zone type and
 * needs the KTM interface for CPU mitigation. On 4.4 it sees:
 *  - thermal zones "tsens_tz_sensor0..20" (0.1 degC) and the PMIC ADC zones
 *    "msm_therm", "emmc_therm", "pa_therm0/1", "quiet_therm",
 *    "xo_therm_buf" (degC), and /sys/module/msm_thermal/sensor_info with
 *    those scaling factors;
 *  - /sys/module/msm_thermal/cluster_info and /dev/msm_thermal_query
 *    (cluster frequency/voltage plan, cluster/cpu max/min frequency).
 * Without them every section of thermal-engine.conf is rejected
 * ("Invalid sensor"), so neither the GPU (max_gpuclk) nor the CPU clusters
 * are ever mitigated.
 *
 * Here the 4.4 sensor names are extra, trip-less thermal zones that read
 * the 4.14 zones ("tr-tsens<ctrl>-<hw>", "<name>-adc") and report the 4.4
 * units. The 4.14 zones themselves (and their 115 degC reset trips, which
 * thermal-engine could otherwise rewrite) are left untouched. The ioctl is
 * the 4.4 msm_thermal-dev.c; the limits are applied through cpufreq like
 * 4.4 msm_thermal does without LMH DCVS (CPUFREQ_ADJUST notifier and
 * cpufreq_update_policy()). The KTM's own polling algorithm is not part of
 * this: thermal-engine disables it on 4.4 ("enabled" = 0) and the DT step
 * zones cover it on 4.14.
 */

#define pr_fmt(fmt) "msm_thermal: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/cpufreq.h>
#include <linux/pm_opp.h>
#include <linux/topology.h>
#include <linux/thermal.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <linux/msm_thermal_ioctl.h>

/* ---- 4.4 sensor names ------------------------------------------------ */

struct legacy_sensor {
	const char *name;	/* 4.4 thermal zone type */
	const char *src;	/* 4.14 thermal zone type */
	int div;		/* 4.14 mC -> 4.4 unit */
	struct thermal_zone_device *src_tz;
	struct thermal_zone_device *tz;
};

/*
 * 4.4 numbering: tsens0 hw 0-12 = tsens_tz_sensor0-12; tsens1 client 13-20
 * = hw 1, 6, 7, 0, 2, 3, 4, 5 (msm8996-v3.dtsi qcom,client-id/sensor-id).
 * ADC: msm_therm 0x73, emmc_therm 0x74, pa_therm0 0x75, pa_therm1 0x77,
 * quiet_therm 0x78, xo_therm_buf 0x7c (msm8996-thermal.dtsi *-adc zones).
 */
static struct legacy_sensor legacy_sensors[] = {
	{ "tsens_tz_sensor0",  "tr-tsens0-0",  100 },
	{ "tsens_tz_sensor1",  "tr-tsens0-1",  100 },
	{ "tsens_tz_sensor2",  "tr-tsens0-2",  100 },
	{ "tsens_tz_sensor3",  "tr-tsens0-3",  100 },
	{ "tsens_tz_sensor4",  "tr-tsens0-4",  100 },
	{ "tsens_tz_sensor5",  "tr-tsens0-5",  100 },
	{ "tsens_tz_sensor6",  "tr-tsens0-6",  100 },
	{ "tsens_tz_sensor7",  "tr-tsens0-7",  100 },
	{ "tsens_tz_sensor8",  "tr-tsens0-8",  100 },
	{ "tsens_tz_sensor9",  "tr-tsens0-9",  100 },
	{ "tsens_tz_sensor10", "tr-tsens0-10", 100 },
	{ "tsens_tz_sensor11", "tr-tsens0-11", 100 },
	{ "tsens_tz_sensor12", "tr-tsens0-12", 100 },
	{ "tsens_tz_sensor13", "tr-tsens1-1",  100 },
	{ "tsens_tz_sensor14", "tr-tsens1-6",  100 },
	{ "tsens_tz_sensor15", "tr-tsens1-7",  100 },
	{ "tsens_tz_sensor16", "tr-tsens1-0",  100 },
	{ "tsens_tz_sensor17", "tr-tsens1-2",  100 },
	{ "tsens_tz_sensor18", "tr-tsens1-3",  100 },
	{ "tsens_tz_sensor19", "tr-tsens1-4",  100 },
	{ "tsens_tz_sensor20", "tr-tsens1-5",  100 },
	{ "msm_therm",         "msm-therm-adc",   1000 },
	{ "emmc_therm",        "emmc-therm-adc",  1000 },
	{ "pa_therm0",         "pa-therm0-adc",   1000 },
	{ "pa_therm1",         "pa-therm1-adc",   1000 },
	{ "quiet_therm",       "quiet-therm-adc", 1000 },
	{ "xo_therm_buf",      "xo-therm-adc",    1000 },
};

/* 4.4 /sys/module/msm_thermal/sensor_info on this board, verbatim. */
static const char sensor_info_str[] =
	"tsens:tsens_tz_sensor0::10 tsens:tsens_tz_sensor1:pop_mem:10 "
	"tsens:tsens_tz_sensor2::10 tsens:tsens_tz_sensor3::10 "
	"tsens:tsens_tz_sensor4:cpu0:10 tsens:tsens_tz_sensor5::10 "
	"tsens:tsens_tz_sensor6:cpu1:10 tsens:tsens_tz_sensor7::10 "
	"tsens:tsens_tz_sensor8::10 tsens:tsens_tz_sensor9:cpu2:10 "
	"tsens:tsens_tz_sensor10::10 tsens:tsens_tz_sensor11:cpu3:10 "
	"tsens:tsens_tz_sensor12::10 tsens:tsens_tz_sensor13::10 "
	"tsens:tsens_tz_sensor14::10 tsens:tsens_tz_sensor15:gpu:10 "
	"alarm:pm8994_tz::1000 adc:msm_therm::1 adc:emmc_therm::1 "
	"adc:pa_therm0::1 adc:pa_therm1::1 adc:quiet_therm::1 "
	"llm:DLMt_APC1::1 llm:LLM_m4m0::1 llm:LLM_cp10::1 llm:LLM_l3--::1 "
	"llm:LLM_cp01::1 llm:LLM_cp00::1 llm:LLM_l21-::1 llm:LLM_cp11::1 "
	"llm:LLM_l20-::1 tsens:tsens_tz_sensor16::10 "
	"tsens:tsens_tz_sensor17::10 tsens:tsens_tz_sensor18::10 "
	"tsens:tsens_tz_sensor19::10 tsens:tsens_tz_sensor20::10 ";

static int legacy_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct legacy_sensor *s = tz->devdata;
	struct thermal_zone_device *src = READ_ONCE(s->src_tz);
	int ret, t;

	/*
	 * The 4.14 zone is looked up from a work item, not here: this runs
	 * under tz->lock, and the lookup takes thermal_list_lock, which the
	 * core takes before tz->lock when binding cooling devices.
	 */
	if (!src)
		return -EAGAIN;

	ret = thermal_zone_get_temp(src, &t);
	if (ret)
		return ret;

	*temp = t / s->div;
	return 0;
}

static struct thermal_zone_device_ops legacy_tz_ops = {
	.get_temp = legacy_get_temp,
};

static struct thermal_zone_params legacy_tzp = {
	.no_hwmon = true,
};

static void legacy_resolve_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(legacy_resolve_work, legacy_resolve_fn);
static int legacy_resolve_tries;

static void legacy_resolve_fn(struct work_struct *work)
{
	bool missing = false;
	int i;

	for (i = 0; i < ARRAY_SIZE(legacy_sensors); i++) {
		struct legacy_sensor *s = &legacy_sensors[i];
		struct thermal_zone_device *src;

		if (s->src_tz || !s->tz)
			continue;
		src = thermal_zone_get_zone_by_name(s->src);
		if (IS_ERR(src)) {
			missing = true;
			continue;
		}
		WRITE_ONCE(s->src_tz, src);
	}

	if (!missing) {
		pr_info("%zu legacy sensor zones bound\n",
			ARRAY_SIZE(legacy_sensors));
		return;
	}
	if (++legacy_resolve_tries < 120) {
		schedule_delayed_work(&legacy_resolve_work, HZ);
		return;
	}
	for (i = 0; i < ARRAY_SIZE(legacy_sensors); i++)
		if (!legacy_sensors[i].src_tz)
			pr_err("no zone %s for %s\n", legacy_sensors[i].src,
				legacy_sensors[i].name);
}

static void legacy_sensors_init(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(legacy_sensors); i++) {
		struct legacy_sensor *s = &legacy_sensors[i];

		s->tz = thermal_zone_device_register(s->name, 0, 0, s,
				&legacy_tz_ops, &legacy_tzp, 0, 0);
		if (IS_ERR(s->tz)) {
			pr_err("zone %s: %ld\n", s->name, PTR_ERR(s->tz));
			s->tz = NULL;
		}
	}
	legacy_resolve_fn(NULL);
}

/* ---- cluster topology and frequency limits ---------------------------- */

#define MAX_CLUSTERS 2

struct cluster {
	int id;
	cpumask_t cpus;
};

static struct cluster clusters[MAX_CLUSTERS];
static int nr_clusters;
static u32 user_max_freq[NR_CPUS];
static u32 user_min_freq[NR_CPUS];
static DEFINE_MUTEX(limits_lock);

static bool mitigation = true;
module_param(mitigation, bool, 0444);

static int enabled = 1;

static int set_enabled(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);

	/*
	 * On 4.4 this only switches the KTM polling algorithm, which this
	 * kernel does not have (its job is done by the DT step zones).
	 */
	pr_info("set_enabled enabled = %d\n", enabled);
	return ret;
}

static struct kernel_param_ops module_ops = {
	.set = set_enabled,
	.get = param_get_bool,
};
module_param_cb(enabled, &module_ops, &enabled, 0644);
MODULE_PARM_DESC(enabled, "enforce thermal limit on cpu");

static struct cluster *find_cluster(u32 id)
{
	int i;

	for (i = 0; i < nr_clusters; i++)
		if (clusters[i].id == id)
			return &clusters[i];
	return NULL;
}

static void topology_init(void)
{
	int cpu, i;

	for_each_possible_cpu(cpu) {
		int id = topology_physical_package_id(cpu);

		for (i = 0; i < nr_clusters; i++)
			if (clusters[i].id == id)
				break;
		if (i == nr_clusters) {
			if (nr_clusters == MAX_CLUSTERS) {
				pr_err("too many clusters\n");
				continue;
			}
			clusters[i].id = id;
			cpumask_clear(&clusters[i].cpus);
			nr_clusters++;
		}
		cpumask_set_cpu(cpu, &clusters[i].cpus);
		user_max_freq[cpu] = UINT_MAX;
		user_min_freq[cpu] = 0;
	}
}

static int msm_thermal_cpufreq_callback(struct notifier_block *nfb,
		unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;
	u32 max = UINT_MAX, min = 0;
	int cpu;

	if (event != CPUFREQ_ADJUST)
		return NOTIFY_OK;

	/* The cluster aggregate, as 4.4 update_cluster_freq(). */
	for_each_cpu(cpu, policy->related_cpus) {
		max = min(max, user_max_freq[cpu]);
		min = max(min, user_min_freq[cpu]);
	}
	/* If the limits overshoot each other, the min request wins. */
	if (min > max)
		max = min;

	if (max == UINT_MAX && min == 0)
		return NOTIFY_OK;

	cpufreq_verify_within_limits(policy, min, max);
	return NOTIFY_OK;
}

static struct notifier_block msm_thermal_cpufreq_notifier = {
	.notifier_call = msm_thermal_cpufreq_callback,
};

static void update_cluster_freq(const cpumask_t *mask)
{
	int cpu;

	get_online_cpus();
	for_each_cpu(cpu, mask) {
		if (cpu_online(cpu)) {
			/* The policy covers the whole cluster. */
			cpufreq_update_policy(cpu);
			break;
		}
	}
	put_online_cpus();
}

int msm_thermal_set_cluster_freq(uint32_t cluster, uint32_t freq, bool is_max)
{
	struct cluster *c;
	bool notify = false;
	int cpu;

	if (!mitigation) {
		pr_err("Thermal Mitigations disabled.\n");
		return -ENODEV;
	}

	c = find_cluster(cluster);
	if (!c) {
		pr_err("Invalid cluster ID:%d\n", cluster);
		return -EINVAL;
	}

	pr_debug("Update Cluster%d %s frequency to %d\n",
		cluster, is_max ? "max" : "min", freq);

	for_each_cpu(cpu, &c->cpus) {
		u32 *p = is_max ? &user_max_freq[cpu] : &user_min_freq[cpu];

		if (*p == freq)
			continue;
		notify = true;
		*p = freq;
	}

	if (notify)
		update_cluster_freq(&c->cpus);
	return 0;
}

int msm_thermal_set_frequency(uint32_t cpu, uint32_t freq, bool is_max)
{
	u32 *p;

	if (!mitigation) {
		pr_err("Thermal Mitigations disabled.\n");
		return 0;
	}

	if (cpu >= num_possible_cpus()) {
		pr_err("Invalid input\n");
		return -EINVAL;
	}

	pr_debug("Userspace requested %s frequency %u for CPU%u\n",
		is_max ? "Max" : "Min", freq, cpu);

	p = is_max ? &user_max_freq[cpu] : &user_min_freq[cpu];
	if (*p == freq)
		return 0;
	*p = freq;

	update_cluster_freq(topology_core_cpumask(cpu));
	return 0;
}

/* Frequency plan of a cluster: the cpufreq table, ascending as on 4.4. */
static int get_freq_table(uint32_t cluster, unsigned int *table,
		unsigned int *len)
{
	struct cpufreq_frequency_table *pos;
	struct cpufreq_policy *policy;
	struct cluster *c;
	unsigned int n = 0;

	c = find_cluster(cluster);
	if (!c) {
		pr_err("Invalid cluster ID:%d\n", cluster);
		return -EINVAL;
	}

	policy = cpufreq_cpu_get(cpumask_first(&c->cpus));
	if (!policy || !policy->freq_table) {
		if (policy)
			cpufreq_cpu_put(policy);
		pr_err("Cluster%d clock plan not initialized\n", cluster);
		return -EINVAL;
	}

	cpufreq_for_each_valid_entry(pos, policy->freq_table) {
		if (table)
			table[n] = pos->frequency;
		n++;
	}
	cpufreq_cpu_put(policy);

	*len = n;
	return 0;
}

int msm_thermal_get_freq_plan_size(uint32_t cluster, unsigned int *table_len)
{
	if (!table_len)
		return -EINVAL;
	return get_freq_table(cluster, NULL, table_len);
}

int msm_thermal_get_cluster_freq_plan(uint32_t cluster, unsigned int *table_ptr)
{
	unsigned int len;

	if (!table_ptr)
		return -EINVAL;
	return get_freq_table(cluster, table_ptr, &len);
}

int msm_thermal_get_cluster_voltage_plan(uint32_t cluster, uint32_t *table_ptr)
{
	struct device *cpu_dev;
	struct cluster *c;
	unsigned int *freqs, len, i;
	int ret;

	if (!table_ptr)
		return -EINVAL;

	c = find_cluster(cluster);
	if (!c) {
		pr_err("Invalid cluster ID:%d\n", cluster);
		return -EINVAL;
	}

	ret = get_freq_table(cluster, NULL, &len);
	if (ret)
		return ret;
	freqs = kcalloc(len, sizeof(*freqs), GFP_KERNEL);
	if (!freqs)
		return -ENOMEM;
	ret = get_freq_table(cluster, freqs, &len);
	if (ret)
		goto out;

	cpu_dev = get_cpu_device(cpumask_first(&c->cpus));
	for (i = 0; i < len; i++) {
		struct dev_pm_opp *opp;
		unsigned long uv;

		opp = dev_pm_opp_find_freq_exact(cpu_dev,
				freqs[i] * 1000UL, true);
		if (IS_ERR(opp)) {
			pr_err("Error on OPP freq :%d\n", freqs[i]);
			ret = -EINVAL;
			goto out;
		}
		uv = dev_pm_opp_get_voltage(opp);
		dev_pm_opp_put(opp);
		if (uv == 0) {
			pr_err("Bad voltage corner for OPP freq :%d\n",
				freqs[i]);
			ret = -EINVAL;
			goto out;
		}
		table_ptr[i] = uv / 1000;
		pr_debug("Cluster:%d freq:%d Khz voltage:%d mV\n",
			cluster, freqs[i], table_ptr[i]);
	}
out:
	kfree(freqs);
	return ret;
}

/* ---- /dev/msm_thermal_query (4.4 msm_thermal-dev.c) ------------------- */

static int msm_thermal_major;
static struct class *thermal_class;
static struct cdev msm_thermal_cdev;
static unsigned int freq_table_len[NR_CPUS], freq_table_set[NR_CPUS];
static unsigned int voltage_table_set[NR_CPUS];
static unsigned int *freq_table_ptr[NR_CPUS];
static uint32_t *voltage_table_ptr[NR_CPUS];

static long validate_and_copy(unsigned int *cmd, unsigned long *arg,
	struct msm_thermal_ioctl *query)
{
	long err_val = 0;

	if ((_IOC_TYPE(*cmd) != MSM_THERMAL_MAGIC_NUM) ||
		(_IOC_NR(*cmd) >= MSM_CMD_MAX_NR))
		return -ENOTTY;

	if (_IOC_DIR(*cmd) & _IOC_READ)
		err_val = !access_ok(VERIFY_WRITE, (void __user *)*arg,
				_IOC_SIZE(*cmd));
	else if (_IOC_DIR(*cmd) & _IOC_WRITE)
		err_val = !access_ok(VERIFY_READ, (void __user *)*arg,
				_IOC_SIZE(*cmd));
	if (err_val)
		return -EFAULT;

	if (copy_from_user(query, (void __user *)(*arg),
		sizeof(struct msm_thermal_ioctl)))
		return -EACCES;

	if (query->size != sizeof(struct msm_thermal_ioctl)) {
		pr_err("%s: Invalid input argument size\n", __func__);
		return -EINVAL;
	}

	switch (*cmd) {
	case MSM_THERMAL_SET_CPU_MAX_FREQUENCY:
	case MSM_THERMAL_SET_CPU_MIN_FREQUENCY:
		if (query->cpu_freq.cpu_num >= num_possible_cpus()) {
			pr_err("%s: Invalid CPU number: %u\n", __func__,
				query->cpu_freq.cpu_num);
			return -EINVAL;
		}
		break;
	default:
		break;
	}

	return 0;
}

static long process_freq_table_req(struct msm_thermal_ioctl *query,
		unsigned long *arg)
{
	long ret = 0;
	uint32_t table_idx, idx = 0, cluster_id = query->clock_freq.cluster_num;
	struct clock_plan_arg *clock_freq = &(query->clock_freq);

	if (cluster_id >= num_possible_cpus())
		return -EINVAL;

	if (!freq_table_len[cluster_id]) {
		ret = msm_thermal_get_freq_plan_size(cluster_id,
			&freq_table_len[cluster_id]);
		if (ret)
			return ret;
		if (!freq_table_len[cluster_id])
			return -EAGAIN;

		freq_table_set[cluster_id] = DIV_ROUND_UP(
			freq_table_len[cluster_id], MSM_IOCTL_FREQ_SIZE);

		if (!freq_table_ptr[cluster_id]) {
			freq_table_ptr[cluster_id] = kcalloc(
				freq_table_len[cluster_id],
				sizeof(unsigned int), GFP_KERNEL);
			if (!freq_table_ptr[cluster_id]) {
				freq_table_len[cluster_id] = 0;
				return -ENOMEM;
			}
		}
		ret = msm_thermal_get_cluster_freq_plan(cluster_id,
			freq_table_ptr[cluster_id]);
		if (ret) {
			pr_err("Error getting frequency table. err:%ld\n", ret);
			freq_table_len[cluster_id] = 0;
			freq_table_set[cluster_id] = 0;
			kfree(freq_table_ptr[cluster_id]);
			freq_table_ptr[cluster_id] = NULL;
			return ret;
		}
	}

	if (!clock_freq->freq_table_len) {
		clock_freq->freq_table_len = freq_table_len[cluster_id];
		goto copy_and_return;
	}
	if (clock_freq->set_idx >= freq_table_set[cluster_id]) {
		pr_err("Invalid freq table set%d for cluster%d\n",
			clock_freq->set_idx, cluster_id);
		return -EINVAL;
	}

	table_idx = MSM_IOCTL_FREQ_SIZE * clock_freq->set_idx;
	for (; table_idx < freq_table_len[cluster_id]
		&& idx < MSM_IOCTL_FREQ_SIZE; idx++, table_idx++)
		clock_freq->freq_table[idx] =
			freq_table_ptr[cluster_id][table_idx];
	clock_freq->freq_table_len = idx;

copy_and_return:
	if (copy_to_user((void __user *)(*arg), query,
		sizeof(struct msm_thermal_ioctl)))
		return -EFAULT;
	return 0;
}

static long process_voltage_table_req(struct msm_thermal_ioctl *query,
		unsigned long *arg)
{
	long ret = 0;
	uint32_t table_idx = 0, idx = 0;
	uint32_t cluster_id = query->voltage.cluster_num;
	struct voltage_plan_arg *voltage = &(query->voltage);

	if (cluster_id >= num_possible_cpus())
		return -EINVAL;

	if (!voltage_table_ptr[cluster_id]) {
		if (!freq_table_len[cluster_id]) {
			ret = msm_thermal_get_freq_plan_size(cluster_id,
				&freq_table_len[cluster_id]);
			if (ret)
				return ret;
			if (!freq_table_len[cluster_id])
				return -EAGAIN;
		}
		voltage_table_ptr[cluster_id] = kcalloc(
			freq_table_len[cluster_id], sizeof(uint32_t),
			GFP_KERNEL);
		if (!voltage_table_ptr[cluster_id])
			return -ENOMEM;
		ret = msm_thermal_get_cluster_voltage_plan(cluster_id,
			voltage_table_ptr[cluster_id]);
		if (ret) {
			pr_err("Error getting voltage table. err:%ld\n", ret);
			kfree(voltage_table_ptr[cluster_id]);
			voltage_table_ptr[cluster_id] = NULL;
			return ret;
		}
	}

	if (!voltage->voltage_table_len) {
		voltage->voltage_table_len = freq_table_len[cluster_id];
		goto copy_and_return;
	}

	voltage_table_set[cluster_id] = DIV_ROUND_UP(
		freq_table_len[cluster_id], MSM_IOCTL_FREQ_SIZE);

	if (voltage->set_idx >= voltage_table_set[cluster_id]) {
		pr_err("Invalid voltage table set%d for cluster%d\n",
			voltage->set_idx, cluster_id);
		return -EINVAL;
	}

	table_idx = MSM_IOCTL_FREQ_SIZE * voltage->set_idx;
	for (; table_idx < freq_table_len[cluster_id]
		&& idx < MSM_IOCTL_FREQ_SIZE; idx++, table_idx++)
		voltage->voltage_table[idx] =
			voltage_table_ptr[cluster_id][table_idx];
	voltage->voltage_table_len = idx;

copy_and_return:
	if (copy_to_user((void __user *)(*arg), query,
		sizeof(struct msm_thermal_ioctl)))
		return -EFAULT;
	return 0;
}

static long msm_thermal_ioctl_process(struct file *filep, unsigned int cmd,
	unsigned long arg)
{
	struct msm_thermal_ioctl query;
	long ret;

	ret = validate_and_copy(&cmd, &arg, &query);
	if (ret)
		return ret;

	mutex_lock(&limits_lock);
	switch (cmd) {
	case MSM_THERMAL_SET_CPU_MAX_FREQUENCY:
		ret = msm_thermal_set_frequency(query.cpu_freq.cpu_num,
			query.cpu_freq.freq_req, true);
		break;
	case MSM_THERMAL_SET_CPU_MIN_FREQUENCY:
		ret = msm_thermal_set_frequency(query.cpu_freq.cpu_num,
			query.cpu_freq.freq_req, false);
		break;
	case MSM_THERMAL_SET_CLUSTER_MAX_FREQUENCY:
		ret = msm_thermal_set_cluster_freq(query.cpu_freq.cpu_num,
			query.cpu_freq.freq_req, true);
		break;
	case MSM_THERMAL_SET_CLUSTER_MIN_FREQUENCY:
		ret = msm_thermal_set_cluster_freq(query.cpu_freq.cpu_num,
			query.cpu_freq.freq_req, false);
		break;
	case MSM_THERMAL_GET_CLUSTER_FREQUENCY_PLAN:
		ret = process_freq_table_req(&query, &arg);
		break;
	case MSM_THERMAL_GET_CLUSTER_VOLTAGE_PLAN:
		ret = process_voltage_table_req(&query, &arg);
		break;
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&limits_lock);
	return ret;
}

#ifdef CONFIG_COMPAT
static long msm_thermal_compat_ioctl_process(struct file *filep,
		unsigned int cmd, unsigned long arg)
{
	arg = (unsigned long)compat_ptr(arg);
	return msm_thermal_ioctl_process(filep, cmd, arg);
}
#endif

static const struct file_operations msm_thermal_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = msm_thermal_ioctl_process,
#ifdef CONFIG_COMPAT
	.compat_ioctl = msm_thermal_compat_ioctl_process,
#endif
};

static int msm_thermal_ioctl_init(void)
{
	struct device *therm_device;
	dev_t thermal_dev;
	int ret;

	ret = alloc_chrdev_region(&thermal_dev, 0, 1, MSM_THERMAL_IOCTL_NAME);
	if (ret < 0)
		return ret;
	msm_thermal_major = MAJOR(thermal_dev);

	thermal_class = class_create(THIS_MODULE, "msm_thermal");
	if (IS_ERR(thermal_class)) {
		ret = PTR_ERR(thermal_class);
		goto class_fail;
	}

	cdev_init(&msm_thermal_cdev, &msm_thermal_fops);
	ret = cdev_add(&msm_thermal_cdev, thermal_dev, 1);
	if (ret < 0)
		goto cdev_fail;

	therm_device = device_create(thermal_class, NULL, thermal_dev, NULL,
			MSM_THERMAL_IOCTL_NAME);
	if (IS_ERR(therm_device)) {
		ret = PTR_ERR(therm_device);
		goto dev_fail;
	}
	return 0;

dev_fail:
	cdev_del(&msm_thermal_cdev);
cdev_fail:
	class_destroy(thermal_class);
class_fail:
	unregister_chrdev_region(thermal_dev, 1);
	return ret;
}

/* ---- /sys/module/msm_thermal/{sensor_info,cluster_info} --------------- */

static ssize_t sensor_info_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n", sensor_info_str);
}

static ssize_t cluster_info_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	ssize_t tot = 0;
	int i;

	for (i = 0; i < nr_clusters; i++)
		tot += scnprintf(buf + tot, PAGE_SIZE - tot, "%d:%lu:1 ",
			clusters[i].id, *cpumask_bits(&clusters[i].cpus));
	tot += scnprintf(buf + tot, PAGE_SIZE - tot, "\n");
	return tot;
}

static struct kobj_attribute sensor_info_attr = __ATTR_RO(sensor_info);
static struct kobj_attribute cluster_info_attr = __ATTR_RO(cluster_info);

static struct attribute *msm_thermal_attrs[] = {
	&sensor_info_attr.attr,
	&cluster_info_attr.attr,
	NULL,
};

static const struct attribute_group msm_thermal_attr_group = {
	.attrs = msm_thermal_attrs,
};

static int msm_thermal_sysfs_init(void)
{
	struct kobject *module_kobj;
	int ret;

	module_kobj = kset_find_obj(module_kset, KBUILD_MODNAME);
	if (!module_kobj) {
		pr_err("cannot find kobject\n");
		return -ENOENT;
	}
	ret = sysfs_create_group(module_kobj, &msm_thermal_attr_group);
	kobject_put(module_kobj);
	return ret;
}

static void log_plans(void)
{
	static uint32_t volt[64];
	static unsigned int freq[64];
	unsigned int len, i;
	int c;

	for (c = 0; c < nr_clusters; c++) {
		if (get_freq_table(clusters[c].id, NULL, &len) || len > 64)
			continue;
		if (get_freq_table(clusters[c].id, freq, &len) ||
		    msm_thermal_get_cluster_voltage_plan(clusters[c].id, volt))
			continue;
		pr_info("cluster%d cpus 0x%lx: %u levels, %u kHz %u mV .. %u kHz %u mV\n",
			clusters[c].id, *cpumask_bits(&clusters[c].cpus), len,
			freq[0], volt[0], freq[len - 1], volt[len - 1]);
		for (i = 0; i < len; i++)
			pr_debug("cluster%d %u kHz %u mV\n", clusters[c].id,
				freq[i], volt[i]);
	}
}

static int __init msm_thermal_compat_init(void)
{
	int ret;

	topology_init();

	ret = cpufreq_register_notifier(&msm_thermal_cpufreq_notifier,
			CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		pr_err("cannot register cpufreq notifier: %d\n", ret);

	ret = msm_thermal_ioctl_init();
	if (ret)
		pr_err("ioctl init failed: %d\n", ret);

	ret = msm_thermal_sysfs_init();
	if (ret)
		pr_err("sysfs init failed: %d\n", ret);

	legacy_sensors_init();
	log_plans();
	return 0;
}
late_initcall(msm_thermal_compat_init);
