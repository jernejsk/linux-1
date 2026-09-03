// SPDX-License-Identifier: GPL-2.0-only
/*
 * PCIe host controller driver for the Allwinner A733
 *
 * Copyright (C) 2026 Jernej Skrabec <jernej.skrabec@gmail.com>
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/pci-pwrctrl.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>

#include "../../pci.h"
#include "../pci-host-common.h"
#include "pcie-designware.h"

/* Application registers */
#define PCIE_LTSSM_CTRL			0xc00
#define   DEVICE_TYPE			GENMASK(7, 4)
#define   DEVICE_TYPE_RC		4
#define   LTSSM_ENABLE			BIT(0)
#define PCIE_SII_INT_MASK0		0xe00
#define PCIE_SII_INT0			0xe08
#define   SII_BW_MGT_INT		BIT(18)
#define   SII_LINK_AUTO_BW_INT		BIT(16)
#define   SII_HP_INT			BIT(14)
#define   SII_INTX_DEASSERTED		GENMASK(12, 9)
#define   SII_INTX_ASSERTED		GENMASK(8, 5)
#define   SII_PME_INT			BIT(3)
#define   SII_AER_RC_ERR_INT		BIT(1)

/* The events of the Root Port itself, which it signals on INTA */
#define SII_RP_INT	(SII_BW_MGT_INT | SII_LINK_AUTO_BW_INT | SII_HP_INT | \
			 SII_PME_INT | SII_AER_RC_ERR_INT)

static const char * const sun60i_pcie_clk_names[] = {
	"dbi", "mstr", "slv", "aux", "pcie_inbound_axi",
};

struct sun60i_pcie {
	struct dw_pcie pci;
	void __iomem *app;
	struct clk_bulk_data clks[ARRAY_SIZE(sun60i_pcie_clk_names)];
	struct clk *ref_clk;
	struct reset_control *rsts;
	struct phy *phy;
	struct irq_domain *intx_domain;
	int app_irq;
	/* Protects the INTx state and the SII interrupt mask */
	raw_spinlock_t intx_lock;
	unsigned long intx_level;
	unsigned long intx_masked;
	u32 sii_mask;
};

#define to_sun60i_pcie(x) dev_get_drvdata((x)->dev)

static int sun60i_pcie_start_link(struct dw_pcie *pci)
{
	struct sun60i_pcie *pcie = to_sun60i_pcie(pci);

	writel(readl(pcie->app + PCIE_LTSSM_CTRL) | LTSSM_ENABLE,
	       pcie->app + PCIE_LTSSM_CTRL);

	return 0;
}

static void sun60i_pcie_stop_link(struct dw_pcie *pci)
{
	struct sun60i_pcie *pcie = to_sun60i_pcie(pci);

	writel(readl(pcie->app + PCIE_LTSSM_CTRL) & ~LTSSM_ENABLE,
	       pcie->app + PCIE_LTSSM_CTRL);
}

static const struct dw_pcie_ops sun60i_pcie_ops = {
	.start_link	= sun60i_pcie_start_link,
	.stop_link	= sun60i_pcie_stop_link,
};

/*
 * The controller only latches the Assert_INTx and Deassert_INTx messages,
 * so the level of each virtual wire is tracked here. A wire which is still
 * asserted when it is unmasked sends no new message, so the interrupt is
 * injected again. The Root Port events stay latched until they are handled,
 * so they are masked in the hardware together with INTA.
 */
static void sun60i_pcie_write_sii_mask(struct sun60i_pcie *pcie)
{
	pcie->sii_mask = SII_INTX_ASSERTED | SII_INTX_DEASSERTED;
	if (!test_bit(0, &pcie->intx_masked))
		pcie->sii_mask |= SII_RP_INT;

	writel(pcie->sii_mask, pcie->app + PCIE_SII_INT_MASK0);
}

static void sun60i_pcie_app_irq_handler(struct irq_desc *desc)
{
	struct irq_chip *chip = irq_desc_get_chip(desc);
	struct sun60i_pcie *pcie = irq_desc_get_handler_data(desc);
	unsigned long asserted, deasserted, pending, hwirq;
	u32 status;

	chained_irq_enter(chip, desc);

	raw_spin_lock(&pcie->intx_lock);
	status = readl(pcie->app + PCIE_SII_INT0) & pcie->sii_mask;
	writel(status, pcie->app + PCIE_SII_INT0);

	asserted = FIELD_GET(SII_INTX_ASSERTED, status);
	deasserted = FIELD_GET(SII_INTX_DEASSERTED, status);

	/* Both events latched means that the wire went back to its level */
	pcie->intx_level |= asserted & ~deasserted;
	pcie->intx_level &= ~(deasserted & ~asserted);
	pending = (asserted | pcie->intx_level) & ~pcie->intx_masked;

	/* The Root Port services clear these in their handlers */
	if (status & SII_RP_INT)
		pending |= BIT(0);
	raw_spin_unlock(&pcie->intx_lock);

	for_each_set_bit(hwirq, &pending, PCI_NUM_INTX)
		generic_handle_domain_irq(pcie->intx_domain, hwirq);

	chained_irq_exit(chip, desc);
}

static void sun60i_pcie_intx_mask(struct irq_data *data)
{
	struct sun60i_pcie *pcie = irq_data_get_irq_chip_data(data);
	unsigned long flags;

	raw_spin_lock_irqsave(&pcie->intx_lock, flags);
	__set_bit(data->hwirq, &pcie->intx_masked);
	if (!data->hwirq)
		sun60i_pcie_write_sii_mask(pcie);
	raw_spin_unlock_irqrestore(&pcie->intx_lock, flags);
}

static void sun60i_pcie_intx_unmask(struct irq_data *data)
{
	struct sun60i_pcie *pcie = irq_data_get_irq_chip_data(data);
	unsigned long flags;
	bool asserted;

	raw_spin_lock_irqsave(&pcie->intx_lock, flags);
	__clear_bit(data->hwirq, &pcie->intx_masked);
	if (!data->hwirq)
		sun60i_pcie_write_sii_mask(pcie);
	asserted = test_bit(data->hwirq, &pcie->intx_level);
	raw_spin_unlock_irqrestore(&pcie->intx_lock, flags);

	if (asserted)
		irq_set_irqchip_state(pcie->app_irq, IRQCHIP_STATE_PENDING, true);
}

static const struct irq_chip sun60i_pcie_intx_chip = {
	.name		= "INTx",
	.irq_mask	= sun60i_pcie_intx_mask,
	.irq_unmask	= sun60i_pcie_intx_unmask,
	.flags		= IRQCHIP_SKIP_SET_WAKE | IRQCHIP_MASK_ON_SUSPEND,
};

/* The unmask callback takes the descriptor lock of the parent interrupt */
static struct lock_class_key sun60i_pcie_intx_lock_class;
static struct lock_class_key sun60i_pcie_intx_request_class;

static int sun60i_pcie_intx_map(struct irq_domain *domain, unsigned int irq,
				irq_hw_number_t hwirq)
{
	irq_set_lockdep_class(irq, &sun60i_pcie_intx_lock_class,
			      &sun60i_pcie_intx_request_class);
	irq_set_chip_and_handler(irq, &sun60i_pcie_intx_chip, handle_level_irq);
	irq_set_chip_data(irq, domain->host_data);

	return 0;
}

static const struct irq_domain_ops sun60i_pcie_intx_domain_ops = {
	.map = sun60i_pcie_intx_map,
};

static void sun60i_pcie_remove_intx_domain(void *data)
{
	struct sun60i_pcie *pcie = data;

	irq_domain_remove(pcie->intx_domain);
}

static int sun60i_pcie_init_intx(struct sun60i_pcie *pcie)
{
	struct device *dev = pcie->pci.dev;
	struct device_node *intc __free(device_node) =
		of_get_child_by_name(dev->of_node, "legacy-interrupt-controller");

	if (!intc)
		return dev_err_probe(dev, -EINVAL, "missing the INTx controller node\n");

	raw_spin_lock_init(&pcie->intx_lock);
	pcie->intx_masked = GENMASK(PCI_NUM_INTX - 1, 0);

	pcie->intx_domain = irq_domain_create_linear(of_fwnode_handle(intc),
						     PCI_NUM_INTX,
						     &sun60i_pcie_intx_domain_ops,
						     pcie);
	if (!pcie->intx_domain)
		return dev_err_probe(dev, -ENOMEM, "failed to create the INTx domain\n");

	return devm_add_action_or_reset(dev, sun60i_pcie_remove_intx_domain, pcie);
}

static void sun60i_pcie_set_perst(struct sun60i_pcie *pcie, bool assert)
{
	struct pci_host_bridge *bridge = pcie->pci.pp.bridge;
	struct pci_host_perst *perst;
	struct pci_host_port *port;

	list_for_each_entry(port, &bridge->ports, list) {
		list_for_each_entry(perst, &port->perst, list)
			gpiod_direction_output(perst->desc, assert);
	}
}

static int sun60i_pcie_power_on(struct sun60i_pcie *pcie)
{
	struct device *dev = pcie->pci.dev;
	int ret;

	ret = clk_bulk_prepare_enable(ARRAY_SIZE(pcie->clks), pcie->clks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable the clocks\n");

	ret = reset_control_deassert(pcie->rsts);
	if (ret) {
		dev_err_probe(dev, ret, "failed to deassert the resets\n");
		goto err_disable_clks;
	}

	/* The PHY only becomes ready with the power-up reset and AUX clock */
	ret = phy_init(pcie->phy);
	if (ret) {
		dev_err_probe(dev, ret, "failed to initialize the PHY\n");
		goto err_assert_rsts;
	}

	ret = phy_power_on(pcie->phy);
	if (ret) {
		dev_err_probe(dev, ret, "failed to power on the PHY\n");
		goto err_exit_phy;
	}

	/* The PHY derives the slot reference clock from its PLL */
	ret = clk_prepare_enable(pcie->ref_clk);
	if (ret) {
		dev_err_probe(dev, ret, "failed to enable the reference clock\n");
		goto err_power_off_phy;
	}

	return 0;

err_power_off_phy:
	phy_power_off(pcie->phy);
err_exit_phy:
	phy_exit(pcie->phy);
err_assert_rsts:
	reset_control_assert(pcie->rsts);
err_disable_clks:
	clk_bulk_disable_unprepare(ARRAY_SIZE(pcie->clks), pcie->clks);
	return ret;
}

static void sun60i_pcie_power_off(struct sun60i_pcie *pcie)
{
	clk_disable_unprepare(pcie->ref_clk);
	phy_power_off(pcie->phy);
	phy_exit(pcie->phy);
	reset_control_assert(pcie->rsts);
	clk_bulk_disable_unprepare(ARRAY_SIZE(pcie->clks), pcie->clks);
}

static int sun60i_pcie_host_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct sun60i_pcie *pcie = to_sun60i_pcie(pci);
	struct device *dev = pci->dev;
	int ret;

	if (list_empty(&pp->bridge->ports)) {
		ret = pci_host_common_parse_ports(dev, pp->bridge);
		if (ret)
			return dev_err_probe(dev, ret, "failed to parse the Root Port\n");
	}

	sun60i_pcie_set_perst(pcie, true);

	if (!pp->skip_pwrctrl_off) {
		ret = pci_pwrctrl_power_on_devices(dev);
		if (ret)
			return dev_err_probe(dev, ret, "failed to power on the slot\n");
	}

	ret = sun60i_pcie_power_on(pcie);
	if (ret)
		goto err_power_off_slot;

	/* Root Complex mode, with the link training held until it is set up */
	writel(FIELD_PREP(DEVICE_TYPE, DEVICE_TYPE_RC), pcie->app + PCIE_LTSSM_CTRL);

	/* The VPD capability has no storage behind it, reads never complete */
	dw_pcie_remove_capability(pci, PCI_CAP_ID_VPD);

	raw_spin_lock_irq(&pcie->intx_lock);
	pcie->intx_level = 0;
	sun60i_pcie_write_sii_mask(pcie);
	writel(~0, pcie->app + PCIE_SII_INT0);
	raw_spin_unlock_irq(&pcie->intx_lock);
	irq_set_chained_handler_and_data(pcie->app_irq, sun60i_pcie_app_irq_handler,
					 pcie);

	/* The reference clock runs, so only the power has to settle */
	msleep(PCIE_T_PVPERL_MS);
	sun60i_pcie_set_perst(pcie, false);

	return 0;

err_power_off_slot:
	if (!pp->skip_pwrctrl_off)
		pci_pwrctrl_power_off_devices(dev);
	return ret;
}

static void sun60i_pcie_host_deinit(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct sun60i_pcie *pcie = to_sun60i_pcie(pci);

	sun60i_pcie_set_perst(pcie, true);
	irq_set_chained_handler_and_data(pcie->app_irq, NULL, NULL);
	writel(0, pcie->app + PCIE_SII_INT_MASK0);
	sun60i_pcie_power_off(pcie);

	if (!pp->skip_pwrctrl_off)
		pci_pwrctrl_power_off_devices(pci->dev);
}

static const struct dw_pcie_host_ops sun60i_pcie_host_ops = {
	.init = sun60i_pcie_host_init,
	.deinit = sun60i_pcie_host_deinit,
};

static int sun60i_pcie_get_phy(struct sun60i_pcie *pcie)
{
	struct device *dev = pcie->pci.dev;
	struct device_node *port __free(device_node) =
		of_get_child_by_name(dev->of_node, "pcie");

	if (!port)
		return dev_err_probe(dev, -EINVAL, "missing the Root Port node\n");

	pcie->phy = devm_of_phy_get(dev, port, NULL);
	if (IS_ERR(pcie->phy))
		return dev_err_probe(dev, PTR_ERR(pcie->phy), "failed to get the PHY\n");

	return 0;
}

static int sun60i_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sun60i_pcie *pcie;
	struct dw_pcie_rp *pp;
	int ret;

	pcie = devm_kzalloc(dev, sizeof(*pcie), GFP_KERNEL);
	if (!pcie)
		return -ENOMEM;

	pcie->pci.dev = dev;
	pcie->pci.ops = &sun60i_pcie_ops;
	pp = &pcie->pci.pp;
	pp->ops = &sun60i_pcie_host_ops;
	platform_set_drvdata(pdev, pcie);

	pcie->app = devm_platform_ioremap_resource_byname(pdev, "app");
	if (IS_ERR(pcie->app))
		return PTR_ERR(pcie->app);

	pcie->app_irq = platform_get_irq_byname(pdev, "app");
	if (pcie->app_irq < 0)
		return pcie->app_irq;

	for (int i = 0; i < ARRAY_SIZE(pcie->clks); i++)
		pcie->clks[i].id = sun60i_pcie_clk_names[i];

	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(pcie->clks), pcie->clks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get the clocks\n");

	pcie->ref_clk = devm_clk_get_optional(dev, "ref");
	if (IS_ERR(pcie->ref_clk))
		return dev_err_probe(dev, PTR_ERR(pcie->ref_clk),
				     "failed to get the reference clock\n");

	pcie->rsts = devm_reset_control_array_get_exclusive(dev);
	if (IS_ERR(pcie->rsts))
		return dev_err_probe(dev, PTR_ERR(pcie->rsts), "failed to get the resets\n");

	ret = sun60i_pcie_get_phy(pcie);
	if (ret)
		return ret;

	ret = sun60i_pcie_init_intx(pcie);
	if (ret)
		return ret;

	ret = pci_pwrctrl_create_devices(dev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to create the pwrctrl devices\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		goto err_destroy_pwrctrl;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		goto err_destroy_pwrctrl;

	ret = dw_pcie_host_init(pp);
	if (ret)
		goto err_put_pm;

	return 0;

err_put_pm:
	pm_runtime_put(dev);
err_destroy_pwrctrl:
	pci_pwrctrl_destroy_devices(dev);
	return ret;
}

static int sun60i_pcie_suspend_noirq(struct device *dev)
{
	struct sun60i_pcie *pcie = dev_get_drvdata(dev);

	return dw_pcie_suspend_noirq(&pcie->pci);
}

static int sun60i_pcie_resume_noirq(struct device *dev)
{
	struct sun60i_pcie *pcie = dev_get_drvdata(dev);

	return dw_pcie_resume_noirq(&pcie->pci);
}

static const struct dev_pm_ops sun60i_pcie_pm_ops = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(sun60i_pcie_suspend_noirq,
				  sun60i_pcie_resume_noirq)
};

static const struct of_device_id sun60i_pcie_of_match[] = {
	{ .compatible = "allwinner,sun60i-a733-pcie" },
	{ }
};

static struct platform_driver sun60i_pcie_driver = {
	.probe	= sun60i_pcie_probe,
	.driver	= {
		.name			= "sun60i-a733-pcie",
		.of_match_table		= sun60i_pcie_of_match,
		.suppress_bind_attrs	= true,
		.pm			= pm_sleep_ptr(&sun60i_pcie_pm_ops),
	},
};
builtin_platform_driver(sun60i_pcie_driver);
