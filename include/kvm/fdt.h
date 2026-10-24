#ifndef KVM__FDT_H
#define KVM__FDT_H

#ifdef CONFIG_HAS_LIBFDT
#include <libfdt.h>
#endif

#include <linux/types.h>

#include "kvm/fdt-arch.h"
#include "kvm/util.h"

#define FDT_MAX_SIZE	0x10000

/* Those definitions are generic FDT values for specifying IRQ
 * types and are used in the Linux kernel internally as well as in
 * the dts files and their documentation.
 */
enum irq_type {
	IRQ_TYPE_NONE		= 0x00000000,
	IRQ_TYPE_EDGE_RISING	= 0x00000001,
	IRQ_TYPE_EDGE_FALLING	= 0x00000002,
	IRQ_TYPE_EDGE_BOTH	= (IRQ_TYPE_EDGE_FALLING | IRQ_TYPE_EDGE_RISING),
	IRQ_TYPE_LEVEL_HIGH	= 0x00000004,
	IRQ_TYPE_LEVEL_LOW	= 0x00000008,
	IRQ_TYPE_LEVEL_MASK	= (IRQ_TYPE_LEVEL_LOW | IRQ_TYPE_LEVEL_HIGH),
};

typedef void (*fdt_irq_fn)(void *fdt, const u8 *irqs,
			   const enum irq_type *irq_types,
			   unsigned int num_irqs);

extern char *fdt_stdout_path;

/* Helper for the various bits of code that generate FDT nodes */
#define _FDT(exp)							\
	do {								\
		int ret = (exp);					\
		if (ret < 0) {						\
			die("Error creating device tree: %s: %s\n",	\
			    #exp, fdt_strerror(ret));			\
		}							\
	} while (0)

#ifdef CONFIG_HAS_LIBFDT
static inline void fdt__copy_node(void *fdt_dest, const void *fdt_src,
				  int offset)
{
	int prop_offset, subnode_offset, len;
	const char *name;
	const void *prop;

	fdt_for_each_property_offset(prop_offset, fdt_src, offset) {
		prop = fdt_getprop_by_offset(fdt_src, prop_offset, &name, &len);
		if (!prop)
			continue;

		_FDT(fdt_property(fdt_dest, name, prop, len));
	}

	fdt_for_each_subnode(subnode_offset, fdt_src, offset) {
		name = fdt_get_name(fdt_src, subnode_offset, NULL);
		if (!name)
			continue;
		_FDT(fdt_begin_node(fdt_dest, name));
		fdt__copy_node(fdt_dest, fdt_src, subnode_offset);
		_FDT(fdt_end_node(fdt_dest));
	}
}
#endif

#endif /* KVM__FDT_H */
