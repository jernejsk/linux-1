/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) Jernej Skrabec <jernej.skrabec@gmail.com> */

#ifndef _SUN8I_SHADOW_H_
#define _SUN8I_SHADOW_H_

#include <linux/types.h>

struct device;
struct device_node;
struct sun8i_shadow;
struct sun8i_shadow_block;

/* Range of registers which is written to the hardware as a whole */
struct sun8i_shadow_region {
	unsigned int offset;
	unsigned int count;
};

struct sun8i_shadow *sun8i_shadow_init(struct device *dev, void __iomem *rcq,
				       void __iomem *rcq_status);
int sun8i_shadow_reg_offset(struct device_node *np, unsigned int index,
			    u32 *offset);
bool sun8i_shadow_dirty(struct sun8i_shadow *shadow);
void sun8i_shadow_flush(struct sun8i_shadow *shadow);
void sun8i_shadow_invalidate(struct sun8i_shadow *shadow);
bool sun8i_shadow_done(struct sun8i_shadow *shadow);

struct sun8i_shadow_block *
sun8i_shadow_add_block(struct sun8i_shadow *shadow, void __iomem *base,
		       u32 reg_offset, unsigned int size,
		       const struct sun8i_shadow_region *regions);
void sun8i_shadow_write(struct sun8i_shadow_block *block,
			unsigned int reg, u32 value);
void sun8i_shadow_write_force(struct sun8i_shadow_block *block,
			      unsigned int reg, u32 value);
bool sun8i_shadow_memcpy(struct sun8i_shadow_block *block, unsigned int reg,
			 const u32 *values, unsigned int count);

#endif /* _SUN8I_SHADOW_H_ */
