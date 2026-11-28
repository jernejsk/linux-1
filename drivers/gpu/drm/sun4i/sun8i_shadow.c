// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) Jernej Skrabec <jernej.skrabec@gmail.com>
 */

#include <linux/bitops.h>
#include <linux/bug.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/string.h>

#include "sun8i_shadow.h"

/* Register command queue (RCQ) registers */
#define SUN8I_RCQ_CTL			0x00
#define SUN8I_RCQ_CTL_UPDATE			BIT(0)
#define SUN8I_RCQ_HEAD_ADDR_LO		0x04
#define SUN8I_RCQ_HEAD_ADDR_HI		0x08
#define SUN8I_RCQ_HEAD_LEN		0x0c

/* RCQ flags in the display engine status register, write 1 to clear */
#define SUN8I_RCQ_STATUS_FINISH		BIT(2)
#define SUN8I_RCQ_STATUS_ACCEPT		BIT(3)

/* The queue fetches register values from addresses aligned to 32 bytes. */
#define SUN8I_RCQ_ALIGN			32

#define SUN8I_RCQ_MAX_HEADS		128

/* One head describes one region */
struct sun8i_rcq_head {
	u32 low_addr;
	u32 len_hi;
	u32 dirty;
	u32 reg_offset;
};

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
	/* memory fetched by the queue, same layout as mem */
	void *rcq_mem;
	struct sun8i_rcq_head *heads;
	unsigned int size;
	const struct sun8i_shadow_region *regions;
	/* one bit per region */
	u32 dirty;
};

/*
 * Changed regions reach the hardware in one of two ways. Either the CPU
 * copies them to the registers, or, if the display engine has a register
 * command queue (RCQ), they are copied to DMA memory from which the queue
 * writes them to the registers at the start of the next frame. A head list
 * tells the queue where each region is and whether it has to be written.
 *
 * The queue must be the only one which accesses the registers of a block.
 * After the CPU reads or writes them, the hardware was seen to drop or
 * corrupt register writes of the following queue run.
 */
struct sun8i_shadow {
	struct device *dev;
	struct list_head blocks;
	void __iomem *rcq;
	void __iomem *rcq_status;
	struct sun8i_rcq_head *heads;
	dma_addr_t heads_dma;
	unsigned int head_count;
	/* the queue was triggered and did not finish yet */
	bool rcq_armed;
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

/*
 * rcq and rcq_status are NULL for display engines without a register
 * command queue.
 */
struct sun8i_shadow *sun8i_shadow_init(struct device *dev, void __iomem *rcq,
				       void __iomem *rcq_status)
{
	struct sun8i_shadow *shadow;

	shadow = devm_kzalloc(dev, sizeof(*shadow), GFP_KERNEL);
	if (!shadow)
		return NULL;

	shadow->dev = dev;
	shadow->rcq = rcq;
	shadow->rcq_status = rcq_status;
	INIT_LIST_HEAD(&shadow->blocks);

	if (rcq) {
		shadow->heads = dmam_alloc_coherent(dev, SUN8I_RCQ_MAX_HEADS *
						    sizeof(*shadow->heads),
						    &shadow->heads_dma,
						    GFP_KERNEL);
		if (!shadow->heads)
			return NULL;
	}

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

/*
 * Make the next flush write all regions. Must be called every time the
 * display is enabled, before the first flush.
 */
void sun8i_shadow_invalidate(struct sun8i_shadow *shadow)
{
	struct sun8i_shadow_block *block;

	list_for_each_entry(block, &shadow->blocks, node)
		block->dirty = ~0;

	shadow->dirty = true;

	if (!shadow->rcq)
		return;

	/* Drop an update which the queue did not fetch yet, it is stale. */
	writel(0, shadow->rcq + SUN8I_RCQ_CTL);
	shadow->rcq_armed = false;

	/*
	 * The head list is set here and not before every update. Written
	 * right before the queue is triggered, these values were seen to
	 * leak into registers written by the queue. The hardware fetches
	 * heads in pairs.
	 */
	writel(lower_32_bits(shadow->heads_dma),
	       shadow->rcq + SUN8I_RCQ_HEAD_ADDR_LO);
	writel(upper_32_bits(shadow->heads_dma),
	       shadow->rcq + SUN8I_RCQ_HEAD_ADDR_HI);
	writel(ALIGN(shadow->head_count, 2) * sizeof(*shadow->heads),
	       shadow->rcq + SUN8I_RCQ_HEAD_LEN);
}

static void sun8i_shadow_cpu_flush(struct sun8i_shadow *shadow)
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

/* The queue must be idle, see sun8i_shadow_done(). */
static void sun8i_shadow_rcq_flush(struct sun8i_shadow *shadow)
{
	struct sun8i_shadow_block *block;

	list_for_each_entry(block, &shadow->blocks, node) {
		const struct sun8i_shadow_region *region;
		unsigned int i;

		for (i = 0, region = block->regions; region->count;
		     i++, region++) {
			block->heads[i].dirty = !!(block->dirty & BIT(i));
			if (block->dirty & BIT(i))
				memcpy(block->rcq_mem + region->offset,
				       block->mem + region->offset,
				       region->count * sizeof(u32));
		}
		block->dirty = 0;
	}
	shadow->dirty = false;

	dma_wmb();

	writel(SUN8I_RCQ_STATUS_FINISH | SUN8I_RCQ_STATUS_ACCEPT,
	       shadow->rcq_status);
	writel(SUN8I_RCQ_CTL_UPDATE, shadow->rcq + SUN8I_RCQ_CTL);
	shadow->rcq_armed = true;
}

/*
 * Write all changed regions to the hardware. With RCQ they take effect at
 * the start of the next frame, see sun8i_shadow_done(), and the previous
 * flush must be done.
 */
void sun8i_shadow_flush(struct sun8i_shadow *shadow)
{
	if (shadow->rcq)
		sun8i_shadow_rcq_flush(shadow);
	else
		sun8i_shadow_cpu_flush(shadow);
}

/* Returns true if regions written by the last flush reached the hardware. */
bool sun8i_shadow_done(struct sun8i_shadow *shadow)
{
	if (!shadow->rcq_armed)
		return true;

	if (readl(shadow->rcq_status) & SUN8I_RCQ_STATUS_FINISH)
		shadow->rcq_armed = false;

	return !shadow->rcq_armed;
}

struct sun8i_shadow_block *
sun8i_shadow_add_block(struct sun8i_shadow *shadow, void __iomem *base,
		       u32 reg_offset, unsigned int size,
		       const struct sun8i_shadow_region *regions)
{
	const struct sun8i_shadow_region *region;
	struct sun8i_shadow_block *block;
	unsigned int i, count = 0;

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

	if (shadow->rcq) {
		dma_addr_t rcq_dma;

		if (WARN_ON(shadow->head_count + count > SUN8I_RCQ_MAX_HEADS))
			return NULL;

		block->rcq_mem = dmam_alloc_coherent(shadow->dev, size,
						     &rcq_dma, GFP_KERNEL);
		if (!block->rcq_mem)
			return NULL;

		block->heads = shadow->heads + shadow->head_count;
		shadow->head_count += count;

		for (i = 0, region = regions; region->count; i++, region++) {
			dma_addr_t addr = rcq_dma + region->offset;

			if (WARN_ON(region->offset % SUN8I_RCQ_ALIGN))
				return NULL;

			block->heads[i].low_addr = lower_32_bits(addr);
			block->heads[i].len_hi = region->count * sizeof(u32) |
						 (upper_32_bits(addr) << 24);
			block->heads[i].reg_offset = reg_offset +
						     region->offset;
		}
	}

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
