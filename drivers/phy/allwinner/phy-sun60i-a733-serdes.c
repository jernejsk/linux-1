// SPDX-License-Identifier: GPL-2.0-only
/*
 * Allwinner A733 SerDes subsystem driver
 *
 * Copyright (C) 2026 Jernej Skrabec <jernej.skrabec@gmail.com>
 *
 * The SerDes subsystem glues the PCIe and USB 3.1 controllers and the
 * DisplayPort transmitter to two Cadence Torrent PHYs, COMB0 and COMB1,
 * which the Torrent driver programs. This driver owns the glue registers:
 * the bus clock gates and resets of the controllers, the resets and the
 * configuration pins of the PHYs and the lane routing. The same registers
 * mix all of these, so everything is serialised by a single lock.
 */

#include <dt-bindings/clock/allwinner,sun60i-a733-serdes.h>
#include <dt-bindings/phy/phy.h>
#include <dt-bindings/reset/allwinner,sun60i-a733-serdes.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/reset-controller.h>
#include <linux/spinlock.h>

#define SERDES_PCIE_BGR			0x0004
#define   PCIE_HCLK_EN			16
#define   PCIE_MST_ACLK_EN		17
#define   PCIE_SLV_ACLK_EN		18
#define SERDES_USB3_BGR			0x0008
#define   USB3_USB2_PHY_RST_N		BIT(4)
#define   USB3_HCLK_EN			16
#define   USB3_ACLK_EN			17
#define   USB3_PIPE_CLK_SEL		20
#define SERDES_DBG_CTL			0x00f0
#define   COMB1_REFCLK_AUTOGATE_DIS	BIT(29)

#define COMB0_CTRL0			0x1000
#define   COMB0_DP_LINK_RST_N		BIT(8)
#define   COMB0_PIPE_LINK_RST_N		BIT(4)
#define   COMB0_PHY_RST_N		BIT(0)

#define COMB1_CTRL0			0x2000
#define   COMB1_PHY_RST_N		BIT(0)
#define COMB1_CTRL1			0x2004
#define   COMB1_EN_REFCLK		28
#define   COMB1_REFCLK_CFG		GENMASK(27, 0)
#define   COMB1_PLL1_REFCLK_SEL_INT	BIT(24)
#define   COMB1_PLL0_REFCLK_SEL_INT	BIT(20)
#define   COMB1_REFCLK_DIG_SEL_INT	BIT(0)
#define COMB1_LANE0_CTRL0		0x2100
#define   COMB1_LANE0_MODE		GENMASK(5, 4)
#define   COMB1_LANE0_MODE_PCIE		0
#define   COMB1_LANE0_RST_N		BIT(0)

#define COMB1_PIPE_TXD_MAP		0x6c44
#define   COMB1_PIPE_TXD_MAP_LN0	GENMASK(3, 0)
#define   COMB1_PIPE_TXD_MAP_PCIE	1

#define SUN60I_SERDES_NUM_CLKS		(CLK_SERDES_COMB1_REFCLK_OUT + 1)

struct sun60i_serdes {
	struct device *dev;
	void __iomem *base;
	/* Serialises the read-modify-write cycles on all registers */
	spinlock_t lock;
	struct reset_controller_dev rcdev;
	u32 comb1_type;
	struct clk_hw_onecell_data *clk_data;
};

static const struct {
	u16 reg;
	u32 bit;
} sun60i_serdes_resets[] = {
	[RST_SERDES_USB3_USB2_PHY]	= { SERDES_USB3_BGR, USB3_USB2_PHY_RST_N },
	[RST_SERDES_COMB0_PHY]		= { COMB0_CTRL0, COMB0_PHY_RST_N },
	[RST_SERDES_COMB0_USB]		= { COMB0_CTRL0, COMB0_PIPE_LINK_RST_N },
	[RST_SERDES_COMB0_DP]		= { COMB0_CTRL0, COMB0_DP_LINK_RST_N },
	[RST_SERDES_COMB1_PHY]		= { COMB1_CTRL0, COMB1_PHY_RST_N },
	[RST_SERDES_COMB1_LANE0]	= { COMB1_LANE0_CTRL0, COMB1_LANE0_RST_N },
};

static void sun60i_serdes_update(struct sun60i_serdes *serdes, u32 reg,
				 u32 mask, u32 val)
{
	u32 tmp = readl(serdes->base + reg);

	writel((tmp & ~mask) | val, serdes->base + reg);
}

static struct sun60i_serdes *to_sun60i_serdes(struct reset_controller_dev *rcdev)
{
	return container_of(rcdev, struct sun60i_serdes, rcdev);
}

/*
 * The PHY samples its configuration pins when its reset is released. Set
 * them up right before that, like the TI WIZ glue does with P_ENABLE, so
 * they are also restored after the PHY lost power.
 */
static int sun60i_serdes_comb1_setup(struct sun60i_serdes *serdes,
				     unsigned long id)
{
	if (id != RST_SERDES_COMB1_PHY && id != RST_SERDES_COMB1_LANE0)
		return 0;

	/* Only the PCIe mode is supported for now */
	if (serdes->comb1_type != PHY_TYPE_PCIE)
		return -EOPNOTSUPP;

	if (id == RST_SERDES_COMB1_PHY) {
		writel(FIELD_PREP(COMB1_PIPE_TXD_MAP_LN0, COMB1_PIPE_TXD_MAP_PCIE),
		       serdes->base + COMB1_PIPE_TXD_MAP);
	} else {
		sun60i_serdes_update(serdes, COMB1_LANE0_CTRL0, COMB1_LANE0_MODE,
				     FIELD_PREP(COMB1_LANE0_MODE,
						COMB1_LANE0_MODE_PCIE));
	}

	return 0;
}

static int sun60i_serdes_reset_update(struct reset_controller_dev *rcdev,
				      unsigned long id, bool assert)
{
	struct sun60i_serdes *serdes = to_sun60i_serdes(rcdev);
	u32 bit = sun60i_serdes_resets[id].bit;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&serdes->lock, flags);

	if (!assert)
		ret = sun60i_serdes_comb1_setup(serdes, id);

	/* All resets are active low */
	if (!ret)
		sun60i_serdes_update(serdes, sun60i_serdes_resets[id].reg, bit,
				     assert ? 0 : bit);

	spin_unlock_irqrestore(&serdes->lock, flags);

	return ret;
}

static int sun60i_serdes_reset_assert(struct reset_controller_dev *rcdev,
				      unsigned long id)
{
	return sun60i_serdes_reset_update(rcdev, id, true);
}

static int sun60i_serdes_reset_deassert(struct reset_controller_dev *rcdev,
					unsigned long id)
{
	return sun60i_serdes_reset_update(rcdev, id, false);
}

static int sun60i_serdes_reset_status(struct reset_controller_dev *rcdev,
				      unsigned long id)
{
	struct sun60i_serdes *serdes = to_sun60i_serdes(rcdev);

	return !(readl(serdes->base + sun60i_serdes_resets[id].reg) &
		 sun60i_serdes_resets[id].bit);
}

static const struct reset_control_ops sun60i_serdes_reset_ops = {
	.assert		= sun60i_serdes_reset_assert,
	.deassert	= sun60i_serdes_reset_deassert,
	.status		= sun60i_serdes_reset_status,
};

static const struct clk_parent_data sun60i_serdes_ahb = { .fw_name = "ahb" };
static const struct clk_parent_data sun60i_serdes_mbus = { .fw_name = "mbus" };
static const struct clk_parent_data sun60i_serdes_pcie_slv = { .fw_name = "pcie-slv" };

/*
 * The USB 3.1 PIPE clock comes from a combo PHY, which does not model its
 * PIPE clock output yet, or from the USB 2.0 PIPE clock of the CCU.
 */
static const struct clk_parent_data sun60i_serdes_usb3_pipe[] = {
	{ .index = -1 },
	{ .fw_name = "u2-pipe" },
};

/*
 * The controller masters share one memory bus port. The reference clock
 * output gate has no parent, as the PHY drives the clock from its PLL.
 */
static const struct sun60i_serdes_gate {
	unsigned int id;
	const char *name;
	const struct clk_parent_data *parent;
	u16 reg;
	u8 bit;
} sun60i_serdes_gates[] = {
	{ CLK_SERDES_USB3_HCLK, "serdes-usb3-hclk", &sun60i_serdes_ahb,
	  SERDES_USB3_BGR, USB3_HCLK_EN },
	{ CLK_SERDES_USB3_ACLK, "serdes-usb3-aclk", &sun60i_serdes_mbus,
	  SERDES_USB3_BGR, USB3_ACLK_EN },
	{ CLK_SERDES_PCIE_HCLK, "serdes-pcie-hclk", &sun60i_serdes_ahb,
	  SERDES_PCIE_BGR, PCIE_HCLK_EN },
	{ CLK_SERDES_PCIE_MST_ACLK, "serdes-pcie-mst-aclk", &sun60i_serdes_mbus,
	  SERDES_PCIE_BGR, PCIE_MST_ACLK_EN },
	{ CLK_SERDES_PCIE_SLV_ACLK, "serdes-pcie-slv-aclk", &sun60i_serdes_pcie_slv,
	  SERDES_PCIE_BGR, PCIE_SLV_ACLK_EN },
	{ CLK_SERDES_COMB1_REFCLK_OUT, "serdes-comb1-refclk-out", NULL,
	  COMB1_CTRL1, COMB1_EN_REFCLK },
};

static int sun60i_serdes_register_clks(struct sun60i_serdes *serdes)
{
	struct device *dev = serdes->dev;
	struct clk_hw **hws;
	struct clk_hw *hw;
	unsigned int i;

	serdes->clk_data = devm_kzalloc(dev, struct_size(serdes->clk_data, hws,
							 SUN60I_SERDES_NUM_CLKS),
					GFP_KERNEL);
	if (!serdes->clk_data)
		return -ENOMEM;

	serdes->clk_data->num = SUN60I_SERDES_NUM_CLKS;
	hws = serdes->clk_data->hws;

	for (i = 0; i < ARRAY_SIZE(sun60i_serdes_gates); i++) {
		const struct sun60i_serdes_gate *gate = &sun60i_serdes_gates[i];

		hw = devm_clk_hw_register_gate_parent_data(dev, gate->name, gate->parent,
							   0, serdes->base + gate->reg,
							   gate->bit, 0, &serdes->lock);
		if (IS_ERR(hw))
			return dev_err_probe(dev, PTR_ERR(hw), "failed to register %s\n",
					     gate->name);

		hws[gate->id] = hw;
	}

	hw = devm_clk_hw_register_mux_parent_data_table(dev, "serdes-usb3-pipe",
							sun60i_serdes_usb3_pipe,
							ARRAY_SIZE(sun60i_serdes_usb3_pipe),
							CLK_SET_RATE_NO_REPARENT,
							serdes->base + SERDES_USB3_BGR,
							USB3_PIPE_CLK_SEL, 1, 0, NULL,
							&serdes->lock);
	if (IS_ERR(hw))
		return dev_err_probe(dev, PTR_ERR(hw), "failed to register the PIPE mux\n");

	hws[CLK_SERDES_USB3_PIPE] = hw;

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,
					   serdes->clk_data);
}

/*
 * Like the TI WIZ glue, take the mode of the COMB1 lane from the PHY type
 * of the Torrent link node which uses the lane reset.
 */
static void sun60i_serdes_get_comb1_type(struct sun60i_serdes *serdes)
{
	struct device_node *np = serdes->dev->of_node;
	struct of_phandle_args args;

	for_each_available_child_of_node_scoped(np, phy) {
		for_each_available_child_of_node_scoped(phy, link) {
			if (of_parse_phandle_with_args(link, "resets", "#reset-cells",
						       0, &args))
				continue;

			if (args.np == np && args.args[0] == RST_SERDES_COMB1_LANE0)
				of_property_read_u32(link, "cdns,phy-type",
						     &serdes->comb1_type);
			of_node_put(args.np);
		}
	}

	if (serdes->comb1_type && serdes->comb1_type != PHY_TYPE_PCIE)
		dev_warn(serdes->dev, "COMB1 PHY type %u is not supported\n",
			 serdes->comb1_type);
}

static int sun60i_serdes_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sun60i_serdes *serdes;
	struct reset_control *rst;
	struct clk *clk;
	int ret;

	serdes = devm_kzalloc(dev, sizeof(*serdes), GFP_KERNEL);
	if (!serdes)
		return -ENOMEM;

	serdes->dev = dev;
	spin_lock_init(&serdes->lock);

	serdes->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(serdes->base))
		return PTR_ERR(serdes->base);

	clk = devm_clk_get_enabled(dev, "ahb");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to enable the bus clock\n");

	/* The PHYs need it for their register interface */
	clk = devm_clk_get_enabled(dev, "cfg");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to enable the configuration clock\n");

	rst = devm_reset_control_get_exclusive_deasserted(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "failed to deassert the reset\n");

	sun60i_serdes_get_comb1_type(serdes);

	/*
	 * The PHY needs its reference clock, ungated, while it is programmed,
	 * so set it up before the PHY probes. The PLLs and the digital logic
	 * run from the internal reference, the other fields stay zero like in
	 * the vendor kernel.
	 */
	if (serdes->comb1_type == PHY_TYPE_PCIE) {
		sun60i_serdes_update(serdes, SERDES_DBG_CTL,
				     COMB1_REFCLK_AUTOGATE_DIS,
				     COMB1_REFCLK_AUTOGATE_DIS);
		sun60i_serdes_update(serdes, COMB1_CTRL1, COMB1_REFCLK_CFG,
				     COMB1_PLL1_REFCLK_SEL_INT |
				     COMB1_PLL0_REFCLK_SEL_INT |
				     COMB1_REFCLK_DIG_SEL_INT);
	}

	ret = sun60i_serdes_register_clks(serdes);
	if (ret)
		return ret;

	serdes->rcdev.owner = THIS_MODULE;
	serdes->rcdev.ops = &sun60i_serdes_reset_ops;
	serdes->rcdev.of_node = dev->of_node;
	serdes->rcdev.nr_resets = ARRAY_SIZE(sun60i_serdes_resets);
	serdes->rcdev.dev = dev;

	ret = devm_reset_controller_register(dev, &serdes->rcdev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register the resets\n");

	return devm_of_platform_populate(dev);
}

static const struct of_device_id sun60i_serdes_of_match[] = {
	{ .compatible = "allwinner,sun60i-a733-serdes" },
	{ }
};
MODULE_DEVICE_TABLE(of, sun60i_serdes_of_match);

static struct platform_driver sun60i_serdes_driver = {
	.probe	= sun60i_serdes_probe,
	.driver	= {
		.name			= "sun60i-a733-serdes",
		.of_match_table		= sun60i_serdes_of_match,
		.suppress_bind_attrs	= true,
	},
};
module_platform_driver(sun60i_serdes_driver);

MODULE_DESCRIPTION("Allwinner A733 SerDes subsystem driver");
MODULE_AUTHOR("Jernej Skrabec <jernej.skrabec@gmail.com>");
MODULE_LICENSE("GPL");
