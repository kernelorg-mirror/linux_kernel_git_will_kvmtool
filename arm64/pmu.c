#include <dirent.h>
#include <sched.h>

#include "linux/cpumask.h"
#include "linux/err.h"

#include "kvm/fdt.h"
#include "kvm/gic.h"
#include "kvm/kvm.h"
#include "kvm/kvm-cpu.h"
#include "kvm/util.h"

#include "asm/pmu.h"

static const char *pmu_attr_names[] = {
	[KVM_ARM_VCPU_PMU_V3_IRQ]	= "KVM_ARM_VCPU_PMU_V3_IRQ",
	[KVM_ARM_VCPU_PMU_V3_INIT]	= "KVM_ARM_VCPU_PMU_V3_INIT",
	[KVM_ARM_VCPU_PMU_V3_FILTER]	= "KVM_ARM_VCPU_PMU_V3_FILTER",
	[KVM_ARM_VCPU_PMU_V3_SET_PMU]	= "KVM_ARM_VCPU_PMU_V3_SET_PMU",
	[KVM_ARM_VCPU_PMU_V3_SET_NR_COUNTERS] = "KVM_ARM_VCPU_PMU_V3_SET_NR_COUNTER",
};

static const char *pmu_get_attr_name(u64 attr)
{
	switch (attr) {
	case KVM_ARM_VCPU_PMU_V3_IRQ ... KVM_ARM_VCPU_PMU_V3_SET_NR_COUNTERS:
		return pmu_attr_names[attr];
	default:
		return "UNKNOWN";
	}
}

static bool pmu_has_attr(struct kvm_cpu *vcpu, u64 attr)
{
	struct kvm_device_attr pmu_attr = {
		.group	= KVM_ARM_VCPU_PMU_V3_CTRL,
		.attr	= attr,
	};
	int ret = ioctl(vcpu->vcpu_fd, KVM_HAS_DEVICE_ATTR, &pmu_attr);

	return ret == 0;
}

static void set_pmu_attr(struct kvm_cpu *vcpu, void *addr, u64 attr)
{
	struct kvm_device_attr pmu_attr = {
		.group	= KVM_ARM_VCPU_PMU_V3_CTRL,
		.addr	= (u64)addr,
		.attr	= attr,
	};
	int ret;

	if (!pmu_has_attr(vcpu, attr))
		die_perror("KVM_HAS_DEVICE_ATTR(%s)", pmu_get_attr_name(attr));

	ret = ioctl(vcpu->vcpu_fd, KVM_SET_DEVICE_ATTR, &pmu_attr);
	if (ret)
		die_perror("KVM_SET_DEVICE_ATTR(%s)", pmu_get_attr_name(attr));
}

#define SYS_EVENT_SOURCE	"/sys/bus/event_source/devices/"
/*
 * int is 32 bits and INT_MAX translates in decimal to 2 * 10^9.
 * Make room for newline and NUL.
 */
#define PMU_ID_MAXLEN		12

static int find_pmu_cpumask(struct kvm *kvm, cpumask_t *cpumask)
{
	cpumask_t pmu_cpumask, tmp;
	char buf[PMU_ID_MAXLEN];
	struct dirent *dirent;
	char *cpulist, *path;
	int pmu_id = -ENXIO;
	unsigned long val;
	ssize_t fd_sz;
	int fd, ret;
	DIR *dir = NULL;

	memset(buf, 0, sizeof(buf));

	cpulist = calloc(1, PAGE_SIZE);
	if (!cpulist)
		die_perror("calloc");

	path = calloc(1, PAGE_SIZE);
	if (!path)
		die_perror("calloc");

	dir = opendir(SYS_EVENT_SOURCE);
	if (!dir) {
		pmu_id = -errno;
		goto out_free;
	}

	/* Make the compiler happy by copying the NUL terminating byte. */
	strncpy(path, SYS_EVENT_SOURCE, strlen(SYS_EVENT_SOURCE) + 1);

	while ((dirent = readdir(dir))) {
		if (dirent->d_type != DT_LNK)
			continue;

		strcat(path, dirent->d_name);
		strcat(path, "/cpus");
		fd = open(path, O_RDONLY);
		if (fd < 0)
			goto next_dir;

		fd_sz = read_file(fd, cpulist, PAGE_SIZE);
		ret = errno;
		close(fd);
		if (fd_sz < 0) {
			pmu_id = -ret;
			goto out_free;
		}

		ret = cpulist_parse(cpulist, &pmu_cpumask);
		if (ret) {
			pmu_id = ret;
			goto out_free;
		}

		if (!cpumask_and(&tmp, cpumask, &pmu_cpumask))
			goto next_dir;

		/*
		 * One CPU cannot more than one PMU, hence the set of CPUs which
		 * share PMU A and the set of CPUs which share PMU B are
		 * disjoint. If the target CPUs and the current PMU have at
		 * least one CPU in common, but the target CPUs is not a subset
		 * of the current PMU, then a PMU which is associated with all
		 * the target CPUs does not exist. Stop searching for a PMU when
		 * this happens.
		 */
		if (!cpumask_subset(cpumask, &pmu_cpumask))
			goto out_free;

		strcpy(&path[strlen(path) - 4], "type");
		fd = open(path, O_RDONLY);
		if (fd < 0)
			goto next_dir;

		fd_sz = read_file(fd, buf, PMU_ID_MAXLEN - 1);
		ret = errno;
		close(fd);
		if (fd_sz < 0) {
			pmu_id = -ret;
			goto out_free;
		}

		val = strtoul(buf, NULL, 10);
		if (val > INT_MAX) {
			pmu_id = -EOVERFLOW;
			goto out_free;
		}
		pmu_id = (int)val;
		pr_debug("Using PMU %s (id %d)", dirent->d_name, pmu_id);
		break;

next_dir:
		/* Reset path. */
		memset(&path[strlen(SYS_EVENT_SOURCE)], '\0',
		       strlen(path) - strlen(SYS_EVENT_SOURCE));
	}

out_free:
	if (dir)
		closedir(dir);
	free(path);
	free(cpulist);
	return pmu_id;
}

/*
 * In the case of homogeneous systems, there only one hardware PMU, and all
 * VCPUs will use the same PMU, regardless of the physical CPUs on which the
 * VCPU threads will be executing.
 *
 * For heterogeneous systems, there are 2 ways for the user to ensure that the
 * VM runs on CPUs that have the same PMU:
 *
 * 1. By pinning the entire VM to the desired CPUs, in which case kvmtool will
 * choose the PMU associated with the CPU on which the main thread is executing
 * (the thread that calls find_pmu()).
 *
 * 2. By setting the affinity mask for the VCPUs with the --vcpu-affinity
 * command line argument. All CPUs in the affinity mask must have the same PMU,
 * otherwise kvmtool will not be able to set a PMU.
 */
static int find_pmu(struct kvm *kvm)
{
	cpu_set_t *affinity;
	cpumask_t *cpumask;
	size_t setsize;
	int i, ret = 0;

	cpumask = calloc(cpumask_size(), 1);
	if (!cpumask)
		die_perror("calloc");

	setsize = CPU_ALLOC_SIZE(NR_CPUS);

	if (kvm->vcpu_affinity) {
		affinity = kvm->vcpu_affinity;
	} else {
		affinity = CPU_ALLOC(NR_CPUS);
		if (!affinity)
			die_perror("CPU_ALLOC");
		CPU_ZERO_S(setsize, affinity);

		ret = sched_getaffinity(0, setsize, affinity);
		if (ret < 0) {
			ret = -errno;
			goto out_free;
		}
	}

	for (i = 0; i < NR_CPUS; i ++) {
		if (CPU_ISSET_S(i, setsize, affinity))
			cpumask_set_cpu(i, cpumask);
	}

	ret = find_pmu_cpumask(kvm, cpumask);

out_free:
	free(cpumask);
	if (!kvm->vcpu_affinity)
		CPU_FREE(affinity);
	return ret;
}

void pmu__generate_fdt_nodes(void *fdt, struct kvm *kvm)
{
	const char compatible[] = "arm,armv8-pmuv3";
	int irq = KVM_ARM_PMUv3_PPI;
	u32 irq_prop[3];
	u32 cpu_mask = gic__get_fdt_irq_cpumask(kvm);

	if (!kvm->cfg.arch.has_pmuv3)
		return;

	irq_prop[0] = cpu_to_fdt32(gic__get_ppi_fdt_type());
	irq_prop[1] = cpu_to_fdt32(irq - gic__get_ppi_base());
	irq_prop[2] = cpu_to_fdt32(cpu_mask | IRQ_TYPE_LEVEL_HIGH);

	_FDT(fdt_begin_node(fdt, "pmu"));
	_FDT(fdt_property(fdt, "compatible", compatible, sizeof(compatible)));
	_FDT(fdt_property(fdt, "interrupts", irq_prop, sizeof(irq_prop)));
	_FDT(fdt_end_node(fdt));
}

int pmu__init(struct kvm *kvm)
{
	int irq = KVM_ARM_PMUv3_PPI;
	struct kvm_cpu *vcpu;
	int pmu_id = -ENXIO;
	int i;

	if (!kvm->cfg.arch.has_pmuv3)
		return 0;

	if (pmu_has_attr(kvm->cpus[0], KVM_ARM_VCPU_PMU_V3_SET_PMU)) {
		pmu_id = find_pmu(kvm);
		if (pmu_id < 0) {
			pr_debug("Failed to find a PMU (errno: %d), "
				 "PMU events might not work", -pmu_id);
		}
	}

	irq = gic__encode_ppi_irq(kvm->cfg.arch.irqchip, irq);

	for (i = 0; i < kvm->nrcpus; i++) {
		vcpu = kvm->cpus[i];
		set_pmu_attr(vcpu, &irq, KVM_ARM_VCPU_PMU_V3_IRQ);
		/*
		 * PMU IDs 0-5 are reserved; a positive value means a PMU was
		 * found.
		 */
		if (pmu_id > 0)
			set_pmu_attr(vcpu, &pmu_id, KVM_ARM_VCPU_PMU_V3_SET_PMU);
		set_pmu_attr(vcpu, NULL, KVM_ARM_VCPU_PMU_V3_INIT);
	}

	return 0;
}
