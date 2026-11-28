// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) Jernej Skrabec <jernej.skrabec@gmail.com>
 */

#include <linux/bitops.h>
#include <linux/bug.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/string.h>

#include "sun8i_shadow.h"

/*
 * A block shadows one hardware unit. Its memory is indexed by register
 * offset. Only regions are ever written to the hardware, always as a whole,
 * so registers inside a region which are never set are written as zero.
 */
struct sun8i_shadow_block {
	struct list_head node;
	struct sun8i_shadow *shadow;
	void __iomem *base;
	void *mem;
	unsigned int size;
	const struct sun8i_shadow_region *regions;
	/* one bit per region */
	u32 dirty;
};

struct sun8i_shadow {
	struct device *dev;
	struct list_head blocks;
	bool dirty;
};

/*
 * Get the offset of a register range inside the display engine, which is
 * described by the parent bus node.
 */
int sun8i_shadow_reg_offset(struct device_node *np, unsigned int index,
			    u32 *offset)
{
	struct device_node *bus __free(device_node) = of_get_parent(np);
	struct resource res, bus_res;
	int ret;

	ret = of_address_to_resource(np, index, &res);
	if (ret)
		return ret;

	ret = of_address_to_resource(bus, 0, &bus_res);
	if (ret)
		return ret;

	if (res.start < bus_res.start || res.end > bus_res.end)
		return -EINVAL;

	*offset = res.start - bus_res.start;

	return 0;
}

struct sun8i_shadow *sun8i_shadow_init(struct device *dev)
{
	struct sun8i_shadow *shadow;

	shadow = devm_kzalloc(dev, sizeof(*shadow), GFP_KERNEL);
	if (!shadow)
		return NULL;

	shadow->dev = dev;
	INIT_LIST_HEAD(&shadow->blocks);

	return shadow;
}

static void sun8i_shadow_write_block(struct sun8i_shadow_block *block,
				     u32 regions)
{
	const struct sun8i_shadow_region *region;
	unsigned int i;

	for (i = 0, region = block->regions; region->count; i++, region++)
		if (regions & BIT(i))
			__iowrite32_copy(block->base + region->offset,
					 block->mem + region->offset,
					 region->count);
}

/* Returns true if any region has changed since the last flush. */
bool sun8i_shadow_dirty(struct sun8i_shadow *shadow)
{
	return shadow->dirty;
}

/* Make the next flush write all regions. */
void sun8i_shadow_invalidate(struct sun8i_shadow *shadow)
{
	struct sun8i_shadow_block *block;

	list_for_each_entry(block, &shadow->blocks, node)
		block->dirty = ~0;

	shadow->dirty = true;
}

/* Write all changed regions to the hardware */
void sun8i_shadow_flush(struct sun8i_shadow *shadow)
{
	struct sun8i_shadow_block *block;

	list_for_each_entry(block, &shadow->blocks, node) {
		if (!block->dirty)
			continue;

		sun8i_shadow_write_block(block, block->dirty);
		block->dirty = 0;
	}

	shadow->dirty = false;
}

struct sun8i_shadow_block *
sun8i_shadow_add_block(struct sun8i_shadow *shadow, void __iomem *base,
		       u32 reg_offset, unsigned int size,
		       const struct sun8i_shadow_region *regions)
{
	const struct sun8i_shadow_region *region;
	struct sun8i_shadow_block *block;
	unsigned int count = 0;

	for (region = regions; region->count; region++) {
		if (WARN_ON(region->offset + region->count * sizeof(u32) > size))
			return NULL;
		count++;
	}

	if (WARN_ON(count > BITS_PER_TYPE(block->dirty)))
		return NULL;

	block = devm_kzalloc(shadow->dev, sizeof(*block), GFP_KERNEL);
	if (!block)
		return NULL;

	block->mem = devm_kzalloc(shadow->dev, size, GFP_KERNEL);
	if (!block->mem)
		return NULL;

	block->shadow = shadow;
	block->base = base;
	block->size = size;
	block->regions = regions;
	/* The hardware state is unknown, write everything the first time. */
	block->dirty = GENMASK(count - 1, 0);
	shadow->dirty = true;
	list_add_tail(&block->node, &shadow->blocks);

	return block;
}

static void sun8i_shadow_mark_dirty(struct sun8i_shadow_block *block,
				    unsigned int reg, unsigned int size)
{
	const struct sun8i_shadow_region *region;
	u32 dirty = 0;
	unsigned int i;

	for (i = 0, region = block->regions; region->count; i++, region++)
		if (reg < region->offset + region->count * sizeof(u32) &&
		    reg + size > region->offset)
			dirty |= BIT(i);

	/* Registers outside of regions would never reach the hardware. */
	WARN_ON_ONCE(!dirty);
	block->dirty |= dirty;
	block->shadow->dirty = true;
}

void sun8i_shadow_write(struct sun8i_shadow_block *block,
			unsigned int reg, u32 value)
{
	u32 *ptr = block->mem + reg;

	if (WARN_ON(reg + sizeof(*ptr) > block->size))
		return;

	if (*ptr == value)
		return;

	*ptr = value;
	sun8i_shadow_mark_dirty(block, reg, sizeof(*ptr));
}

/*
 * Some register bits are commands. Such a register has to be written to the
 * hardware even if its value is the same as the last time.
 */
void sun8i_shadow_write_force(struct sun8i_shadow_block *block,
			      unsigned int reg, u32 value)
{
	u32 *ptr = block->mem + reg;

	if (WARN_ON(reg + sizeof(*ptr) > block->size))
		return;

	*ptr = value;
	sun8i_shadow_mark_dirty(block, reg, sizeof(*ptr));
}

/* Returns true if any value has changed. */
bool sun8i_shadow_memcpy(struct sun8i_shadow_block *block, unsigned int reg,
			 const u32 *values, unsigned int count)
{
	unsigned int size = count * sizeof(*values);

	if (WARN_ON(reg + size > block->size))
		return false;

	if (!memcmp(block->mem + reg, values, size))
		return false;

	memcpy(block->mem + reg, values, size);
	sun8i_shadow_mark_dirty(block, reg, size);

	return true;
}
