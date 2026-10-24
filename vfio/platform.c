#include "linux/sizes.h"

#include "kvm/kvm.h"
#include "kvm/vfio.h"

#include <errno.h>

#include <sys/ioctl.h>
#include <stdlib.h>
#include "kvm/fdt.h"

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
	_FDT(fdt_property(fdt, "reg", reg_prop,
			  2 * sizeof(*reg_prop) * num_regions));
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

int vfio_platform_setup_device(struct kvm *kvm, struct vfio_device *vdev)
{
	int ret;

	ret = vfio_platform_configure_regs(kvm, vdev);
	if (ret) {
		vfio_dev_err(vdev, "failed to configure regs");
		return ret;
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
		vfio_platform_unmap_regions(kvm, vdev, vdev->info.num_regions);
		return ret;
	}

	return 0;
}

void vfio_platform_teardown_device(struct kvm *kvm, struct vfio_device *vdev)
{
	vfio_platform_unmap_regions(kvm, vdev, vdev->info.num_regions);

	device__unregister(&vdev->dev_hdr);
}
