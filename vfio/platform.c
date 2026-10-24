#include "linux/sizes.h"

#include "kvm/irq.h"
#include "kvm/kvm.h"
#include "kvm/vfio.h"

#include <errno.h>

#include <sys/ioctl.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "kvm/fdt.h"
#include "kvm/read-write.h"

static u64 vfio_mmio_io_space_next = KVM_VFIO_MMIO_AREA;

static int vfio_mmio_alloc_io_space(u64 size, u64 *addr)
{
	u64 align = max_t(u64, PAGE_SIZE, MAX_PAGE_SIZE);
	u64 end = KVM_VFIO_MMIO_AREA + KVM_VFIO_MMIO_SIZE;

	vfio_mmio_io_space_next = ALIGN(vfio_mmio_io_space_next, align);
	size = ALIGN(size, align);
	if (size > end - vfio_mmio_io_space_next)
		return -ENOSPC;

	*addr = vfio_mmio_io_space_next;
	vfio_mmio_io_space_next += size;

	return 0;
}

#ifdef CONFIG_HAS_LIBFDT
static void vfio_platform_generate_fdt_from_template(void *fdt,
						     struct vfio_device *vdev)
{
	int fd;
	struct stat st;
	void *tmp_fdt;
	int root_offset;

	if (!vdev->params->dt_template)
		return;

	fd = open(vdev->params->dt_template, O_RDONLY);
	if (fd < 0)
		die("Failed to open device tree template '%s'", vdev->params->dt_template);

	if (fstat(fd, &st) < 0)
		die("Failed to stat device tree template");

	if (st.st_size < (off_t)sizeof(struct fdt_header))
		die("Invalid device tree blob (DTB) provided in '%s'",
		    vdev->params->dt_template);

	tmp_fdt = malloc(st.st_size);
	if (!tmp_fdt)
		die("Failed to allocate memory for device tree template");

	if (read_in_full(fd, tmp_fdt, st.st_size) != st.st_size)
		die("Failed to read device tree template");

	if (fdt_check_header(tmp_fdt))
		die("Invalid DTB: '%s'", vdev->params->dt_template);

	root_offset = fdt_path_offset(tmp_fdt, "/");
	if (root_offset < 0)
		die("Failed to parse device tree template");

	fdt__copy_node(fdt, tmp_fdt, root_offset);

	free(tmp_fdt);
	close(fd);
}

static void generate_interrupts_prop(void *fdt, struct vfio_device *vdev,
				     fdt_irq_fn generate_irq_prop)
{
	struct vfio_platform_device *pdev = &vdev->platform;
	unsigned int i, num_irqs = vdev->info.num_irqs;
	enum irq_type *irq_types = NULL;
	u8 *irqs = NULL;

	if (num_irqs) {
		irqs = calloc(num_irqs, sizeof(*irqs));
		irq_types = calloc(num_irqs, sizeof(*irq_types));
		if (!irqs || !irq_types)
			die("Failed to allocate the interrupts property");

		for (i = 0; i < num_irqs; i++) {
			struct vfio_irq *irq = &pdev->irqs[i];

			irqs[i] = irq->gsi + KVM_IRQ_OFFSET;
			irq_types[i] = irq->unmask_fd >= 0 ?
				       IRQ_TYPE_LEVEL_HIGH :
				       IRQ_TYPE_EDGE_RISING;
		}
	}

	generate_irq_prop(fdt, irqs, irq_types, num_irqs);

	free(irqs);
	free(irq_types);
}

static void generate_mmio_fdt_node(void *fdt,
				   struct device_header *dev_hdr,
				   fdt_irq_fn generate_irq_prop)
{
	struct vfio_device *vdev = container_of(dev_hdr,
						struct vfio_device, dev_hdr);
	unsigned int i, num_regions = vdev->info.num_regions;
	char node_name[PATH_MAX];
	u64 *reg_prop;

	reg_prop = calloc(num_regions, 2 * sizeof(*reg_prop));
	if (!reg_prop)
		die("Failed to allocate the reg property");

	for (i = 0; i < num_regions; i++) {
		reg_prop[2 * i] = cpu_to_fdt64(vdev->regions[i].guest_phys_addr);
		reg_prop[2 * i + 1] = cpu_to_fdt64(vdev->regions[i].info.size);
	}

	snprintf(node_name, sizeof(node_name), "%s@%llx",
		 vdev->params->name, vdev->regions[0].guest_phys_addr);

	_FDT(fdt_begin_node(fdt, node_name));
	/* Extra user supplied binding. */
	vfio_platform_generate_fdt_from_template(fdt, vdev);

	_FDT(fdt_property(fdt, "reg", reg_prop,
			  2 * sizeof(*reg_prop) * num_regions));
	generate_interrupts_prop(fdt, vdev, generate_irq_prop);
	_FDT(fdt_end_node(fdt));

	free(reg_prop);
}
#endif /* CONFIG_HAS_LIBFDT */

static void vfio_platform_unmap_regions(struct kvm *kvm,
					struct vfio_device *vdev,
					unsigned int nr_regions)
{
	unsigned int i;

	for (i = 0; i < nr_regions; i++)
		vfio_unmap_region(kvm, &vdev->regions[i]);
}

static int vfio_platform_configure_regs(struct kvm *kvm,
					struct vfio_device *vdev)
{
	int ret = 0;
	unsigned int i = 0;
	struct vfio_region *region;
	struct vfio_region_info *info;

	if (!vdev->info.num_regions)
		return -ENODEV;

	for (i = 0; i < vdev->info.num_regions; i++) {
		info = &vdev->regions[i].info;
		*info = (struct vfio_region_info) {
			.argsz = sizeof(*info),
			.index = i,
		};

		if (ioctl(vdev->fd, VFIO_DEVICE_GET_REGION_INFO, info)) {
			ret = -errno;
			vfio_dev_err(vdev, "failed to get info for region[%u]", i);
			goto err_unmap;
		}

		if (!info->size) {
			ret = -EINVAL;
			goto err_unmap;
		}

		region = &vdev->regions[i];
		region->vdev = vdev;
		region->is_ioport = false;
		ret = vfio_mmio_alloc_io_space(region->info.size,
					       &region->guest_phys_addr);
		if (ret) {
			vfio_dev_err(vdev, "no guest address space left for region[%u] (0x%llx bytes)",
				     i, info->size);
			goto err_unmap;
		}

		ret = vfio_map_region(kvm, vdev, region);
		if (ret) {
			vfio_dev_err(vdev, "failed to map region[%u] at 0x%llx", i, info->offset);
			goto err_unmap;
		}
	}

	return 0;

err_unmap:
	vfio_platform_unmap_regions(kvm, vdev, i);
	return ret;
}

static int vfio_platform_setup_irq(struct kvm *kvm, struct vfio_device *vdev,
				   unsigned int index)
{
	struct vfio_irq *irq = &vdev->platform.irqs[index];
	struct vfio_irq_info irq_info = {
		.argsz	= sizeof(irq_info),
		.index	= index,
	};
	int ret;

	if (ioctl(vdev->fd, VFIO_DEVICE_GET_IRQ_INFO, &irq_info)) {
		ret = -errno;
		vfio_dev_err(vdev, "failed to get irq[%u] info", index);
		return ret;
	}

	if (!(irq_info.flags & VFIO_IRQ_INFO_EVENTFD)) {
		vfio_dev_err(vdev, "irq[%u] is not eventfd capable", index);
		return -EINVAL;
	}

	irq->gsi = irq__alloc_line() - KVM_IRQ_OFFSET;
	irq->trigger_fd = -1;

	return vfio_irq_enable(kvm, vdev, index,
			       irq_info.flags & VFIO_IRQ_INFO_AUTOMASKED, irq);
}

static int vfio_platform_configure_dev_irqs(struct kvm *kvm, struct vfio_device *vdev)
{
	struct vfio_platform_device *pdev = &vdev->platform;
	unsigned int i, num_irqs = vdev->info.num_irqs;
	int ret;

	if (!num_irqs)
		return 0;

	pdev->irqs = calloc(num_irqs, sizeof(*pdev->irqs));
	if (!pdev->irqs)
		return -ENOMEM;

	for (i = 0; i < num_irqs; i++) {
		ret = vfio_platform_setup_irq(kvm, vdev, i);
		if (ret)
			goto err_teardown;
	}

	return 0;

err_teardown:
	while (i--)
		vfio_irq_disable(kvm, vdev, i, &pdev->irqs[i]);
	free(pdev->irqs);
	return ret;
}

int vfio_platform_setup_device(struct kvm *kvm, struct vfio_device *vdev)
{
	unsigned int i;
	int ret;

	ret = vfio_platform_configure_regs(kvm, vdev);
	if (ret) {
		vfio_dev_err(vdev, "failed to configure regs");
		return ret;
	}

	ret = vfio_platform_configure_dev_irqs(kvm, vdev);
	if (ret) {
		vfio_dev_err(vdev, "failed to configure IRQs");
		goto err_unmap;
	}

	vdev->dev_hdr = (struct device_header) {
		.bus_type	= DEVICE_BUS_MMIO,
#ifdef CONFIG_HAS_LIBFDT
		.data		= generate_mmio_fdt_node,
#endif
	};

	ret = device__register(&vdev->dev_hdr);
	if (ret) {
		vfio_dev_err(vdev, "failed to register VFIO device");
		goto err_teardown_irqs;
	}

	return 0;

err_teardown_irqs:
	for (i = 0; i < vdev->info.num_irqs; i++)
		vfio_irq_disable(kvm, vdev, i, &vdev->platform.irqs[i]);
	free(vdev->platform.irqs);
err_unmap:
	vfio_platform_unmap_regions(kvm, vdev, vdev->info.num_regions);
	return ret;
}

void vfio_platform_teardown_device(struct kvm *kvm, struct vfio_device *vdev)
{
	size_t i;
	struct vfio_platform_device *pdev = &vdev->platform;

	vfio_platform_unmap_regions(kvm, vdev, vdev->info.num_regions);

	for (i = 0; i < vdev->info.num_irqs; ++i)
		vfio_irq_disable(kvm, vdev, i, &pdev->irqs[i]);

	device__unregister(&vdev->dev_hdr);
	free(pdev->irqs);
	free(vdev->params->dt_template);
}
