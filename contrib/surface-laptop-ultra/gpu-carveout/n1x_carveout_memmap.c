// SPDX-License-Identifier: GPL-2.0
// Give the NVIDIA N1x GPU carveout a memmap on the Surface Laptop Ultra.
//
// The firmware leaves the GPU's carveouts (IORT RMR ranges) out of the EFI
// memory map, so Linux has no struct pages for them, and the NVIDIA driver's
// vmap() of allocations that mix them with RAM fails (vmalloc.c pfn_valid
// WARN, "Unable to allocate LUT memory"). On the Dell/ASUS N1x laptops the
// firmware lists the carveout as reserved memory, which gives it a memmap but
// no linear mapping. This reproduces that state: memremap_pages() with
// MEMORY_DEVICE_PRIVATE adds struct pages without mapping the range, so the
// CPU never touches the carveout unless a driver maps it. Load before nvidia.
//
// The ranges are hard-coded for the firmware's EXPOSED_DISP_FRM = 4 GiB
// layout. Before touching anything the module checks that the layout is still
// the one they were made for, and refuses to load otherwise (see
// n1x_check_range()). A refused load does not block nvidia: modprobe ignores a
// failed softdep, so nvidia then behaves as it would without this module.
#include <linux/dmi.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/memremap.h>
#include <linux/mm.h>
#include <linux/pagemap.h>

/*
 * Carveout ranges without a memmap (the rest of each RMR range has one,
 * because it shares a 128 MiB memory section with RAM).
 *
 * memmap_before/after: the memory section just below the start / just above
 * the end must have a memmap (i.e. hold RAM). For the display block that pins
 * both edges of the hole the firmware leaves for EXPOSED_DISP_FRM, so a
 * smaller, larger or moved carveout is detected. RMR range 3 starts inside a
 * larger firmware hole, so only its upper edge can be checked.
 */
static const struct n1x_range {
	struct range r;
	const char *what;
	bool memmap_before;
	bool memmap_after;
} n1x_ranges[] = {
	{ { .start = 0x200000000ULL, .end = 0x2ffffffffULL },
	  "4 GiB display block (EXPOSED_DISP_FRM)", true, true },
	{ { .start = 0x0a1600000ULL, .end = 0x0b7ffffffULL },
	  "RMR range 3, below the RAM section", false, true },
};

static struct dev_pagemap n1x_pgmaps[ARRAY_SIZE(n1x_ranges)];
static bool n1x_mapped[ARRAY_SIZE(n1x_ranges)];

static const struct dmi_system_id n1x_dmi_table[] = {
	{
		.ident = "Microsoft Surface Laptop Ultra",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Microsoft Corporation"),
			DMI_MATCH(DMI_PRODUCT_NAME, "Microsoft Surface Laptop Ultra"),
		},
	},
	{ }
};

static void n1x_folio_free(struct folio *folio)
{
	/* Nothing to free: the pages belong to the firmware carveout. */
}

static vm_fault_t n1x_migrate_to_ram(struct vm_fault *vmf)
{
	/* No user mappings ever point at these pages. */
	return VM_FAULT_SIGBUS;
}

static const struct dev_pagemap_ops n1x_ops = {
	.folio_free = n1x_folio_free,
	.migrate_to_ram = n1x_migrate_to_ram,
};

/*
 * Check that a hard-coded range still describes this firmware's layout:
 * every memory section of it has no memmap, it does not overlap System RAM,
 * and the neighbouring sections that should hold RAM do. Returns 0 if so.
 */
static int n1x_check_range(const struct n1x_range *nr)
{
	const struct range *r = &nr->r;
	unsigned long pfn, first = PHYS_PFN(r->start), last = PHYS_PFN(r->end);
	int ret;

	if (!IS_ALIGNED(r->start, SZ_2M) || !IS_ALIGNED(r->end + 1, SZ_2M)) {
		pr_err("n1x_carveout: %#llx-%#llx (%s) is not 2 MiB aligned\n",
		       r->start, r->end, nr->what);
		return -EINVAL;
	}

	/* No memmap anywhere in the range: one probe per section, plus the end. */
	for (pfn = first; pfn <= last; pfn += PAGES_PER_SECTION) {
		if (pfn_valid(pfn))
			goto has_memmap;
	}
	if (pfn_valid(last)) {
		pfn = last;
		goto has_memmap;
	}

	/* The range lies in a hole of the memory map, not in System RAM. */
	ret = region_intersects(r->start, range_len(r), IORESOURCE_SYSTEM_RAM,
				IORES_DESC_NONE);
	if (ret != REGION_DISJOINT) {
		pr_err("n1x_carveout: %#llx-%#llx (%s) overlaps System RAM\n",
		       r->start, r->end, nr->what);
		return -EINVAL;
	}

	/* The hole ends (and for the display block, starts) where expected. */
	if (nr->memmap_after && !pfn_valid(last + 1)) {
		pr_err("n1x_carveout: no memmap right above %#llx-%#llx (%s): the hole is larger than expected\n",
		       r->start, r->end, nr->what);
		return -EINVAL;
	}
	if (nr->memmap_before && !pfn_valid(first - 1)) {
		pr_err("n1x_carveout: no memmap right below %#llx-%#llx (%s): the hole is larger than expected\n",
		       r->start, r->end, nr->what);
		return -EINVAL;
	}
	return 0;

has_memmap:
	pr_err("n1x_carveout: %#llx-%#llx (%s) already has a memmap at pfn %#lx\n",
	       r->start, r->end, nr->what, pfn);
	return -ENODEV;
}

/*
 * Device-private pages start with refcount 0, so a get_page()/put_page() pair
 * from a driver would "free" them. Hold one reference on each, like the
 * reserved pages the Dell/ASUS firmware's memmap has, and drop it on unload.
 */
static void n1x_hold_pages(struct dev_pagemap *pgmap, bool hold)
{
	unsigned long pfn;

	for (pfn = PHYS_PFN(pgmap->range.start);
	     pfn <= PHYS_PFN(pgmap->range.end); pfn++) {
		struct page *page = pfn_to_page(pfn);

		if (hold) {
			zone_device_page_init(page, pgmap, 0);
			if (PageLocked(page))
				unlock_page(page);
		} else if (page_ref_count(page) == 1) {
			put_page(page);
		}
		if ((pfn & 0xffff) == 0)
			cond_resched();
	}
}

static void n1x_unmap_all(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(n1x_ranges); i++) {
		if (n1x_mapped[i]) {
			n1x_hold_pages(&n1x_pgmaps[i], false);
			memunmap_pages(&n1x_pgmaps[i]);
		}
		n1x_mapped[i] = false;
	}
}

static int __init n1x_init(void)
{
	int i, ret;

	if (!dmi_check_system(n1x_dmi_table)) {
		pr_err("n1x_carveout: not a Microsoft Surface Laptop Ultra; its carveout ranges are hard-coded for that machine, refusing to load\n");
		return -ENODEV;
	}

	/* Validate every range before touching any of them. */
	for (i = 0; i < ARRAY_SIZE(n1x_ranges); i++) {
		ret = n1x_check_range(&n1x_ranges[i]);
		if (ret) {
			pr_err("n1x_carveout: the firmware memory map no longer matches the ranges this module was made for (EXPOSED_DISP_FRM = 4 GiB). Refusing to load; nothing was mapped. If EXPOSED_DISP_FRM changed, update n1x_ranges. If the firmware now gives the carveout a memmap itself, this module is no longer needed.\n");
			return -ENODEV;
		}
	}

	for (i = 0; i < ARRAY_SIZE(n1x_ranges); i++) {
		const struct range *r = &n1x_ranges[i].r;
		struct dev_pagemap *pgmap = &n1x_pgmaps[i];
		void *addr;

		pgmap->type = MEMORY_DEVICE_PRIVATE;
		pgmap->range = *r;
		pgmap->nr_range = 1;
		pgmap->ops = &n1x_ops;
		pgmap->owner = (void *)&n1x_ranges;

		addr = memremap_pages(pgmap, NUMA_NO_NODE);
		if (IS_ERR(addr)) {
			pr_err("n1x_carveout: memremap_pages %#llx-%#llx failed: %ld\n",
			       r->start, r->end, PTR_ERR(addr));
			n1x_unmap_all();
			return PTR_ERR(addr);
		}
		n1x_mapped[i] = true;
		n1x_hold_pages(pgmap, true);
		pr_info("n1x_carveout: memmap for %#llx-%#llx (pfn_valid now %d, refcount %d)\n",
			r->start, r->end, pfn_valid(PHYS_PFN(r->start)),
			page_ref_count(pfn_to_page(PHYS_PFN(r->start))));
	}
	return 0;
}

static void __exit n1x_exit(void)
{
	n1x_unmap_all();
}

module_init(n1x_init);
module_exit(n1x_exit);
MODULE_DESCRIPTION("memmap for the NVIDIA N1x GPU carveout (Surface Laptop Ultra)");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.1");
