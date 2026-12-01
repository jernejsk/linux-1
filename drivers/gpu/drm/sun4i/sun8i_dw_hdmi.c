// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2018 Jernej Skrabec <jernej.skrabec@siol.net>
 */

#include <linux/component.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_bridge_connector.h>
#include <drm/drm_edid.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_encoder.h>
#include <drm/drm_of.h>

#include <media/cec-notifier.h>

#include "sun8i_dw_hdmi.h"
#include "sun8i_tcon_top.h"

#define bridge_to_sun8i_dw_hdmi(x) \
	container_of(x, struct sun8i_dw_hdmi, bridge)

static int sun8i_hdmi_enc_attach(struct drm_bridge *bridge,
				 struct drm_encoder *encoder,
				 enum drm_bridge_attach_flags flags)
{
	struct sun8i_dw_hdmi *hdmi = bridge_to_sun8i_dw_hdmi(bridge);

	return drm_bridge_attach(encoder, hdmi->next_bridge,
				 &hdmi->bridge, flags);
}

static void sun8i_hdmi_enc_detach(struct drm_bridge *bridge)
{
	struct sun8i_dw_hdmi *hdmi = bridge_to_sun8i_dw_hdmi(bridge);

	cec_notifier_conn_unregister(hdmi->cec_notifier);
	hdmi->cec_notifier = NULL;
}

static void sun8i_hdmi_enc_hpd_notify(struct drm_bridge *bridge,
				      struct drm_connector *connector,
				      enum drm_connector_status status)
{
	struct sun8i_dw_hdmi *hdmi = bridge_to_sun8i_dw_hdmi(bridge);

	if (!hdmi->cec_notifier)
		return;

	if (status == connector_status_connected) {
		const struct drm_edid *drm_edid;

		drm_edid = drm_bridge_edid_read(hdmi->next_bridge,
						hdmi->connector);
		if (!drm_edid)
			return;

		cec_notifier_set_phys_addr_from_edid(hdmi->cec_notifier,
						     drm_edid_raw(drm_edid));
		drm_edid_free(drm_edid);
	} else {
		cec_notifier_phys_addr_invalidate(hdmi->cec_notifier);
	}
}

static int sun8i_hdmi_enc_atomic_check(struct drm_bridge *bridge,
				       struct drm_bridge_state *bridge_state,
				       struct drm_crtc_state *crtc_state,
				       struct drm_connector_state *conn_state)
{
	struct drm_connector_state *old_conn_state =
		drm_atomic_get_old_connector_state(conn_state->state,
						   conn_state->connector);

	if (!drm_connector_atomic_hdr_metadata_equal(old_conn_state, conn_state))
		crtc_state->mode_changed = true;

	return 0;
}

static const struct drm_bridge_funcs sun8i_hdmi_enc_bridge_funcs = {
	.attach = sun8i_hdmi_enc_attach,
	.detach = sun8i_hdmi_enc_detach,
	.hpd_notify = sun8i_hdmi_enc_hpd_notify,
	.atomic_check = sun8i_hdmi_enc_atomic_check,
	.atomic_duplicate_state = drm_atomic_helper_bridge_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_bridge_destroy_state,
	.atomic_create_state = drm_atomic_helper_bridge_create_state,
};

static void sun8i_dw_hdmi_encoder_mode_set(struct drm_encoder *encoder,
					   struct drm_display_mode *mode,
					   struct drm_display_mode *adj_mode)
{
	struct sun8i_dw_hdmi *hdmi = encoder_to_sun8i_dw_hdmi(encoder);

	clk_set_rate(hdmi->clk_tmds, mode->crtc_clock * 1000);
}
static const struct drm_encoder_helper_funcs
sun8i_dw_hdmi_encoder_helper_funcs = {
	.mode_set = sun8i_dw_hdmi_encoder_mode_set,
};

static enum drm_mode_status
sun8i_dw_hdmi_mode_valid_a83t(struct dw_hdmi *hdmi, void *data,
			      const struct drm_display_info *info,
			      const struct drm_display_mode *mode)
{
	if (mode->clock > 297000)
		return MODE_CLOCK_HIGH;

	return MODE_OK;
}

static enum drm_mode_status
sun8i_dw_hdmi_mode_valid_h6(struct dw_hdmi *hdmi, void *data,
			    const struct drm_display_info *info,
			    const struct drm_display_mode *mode)
{
	/*
	 * Controller support maximum of 594 MHz, which correlates to
	 * 4K@60Hz 4:4:4 or RGB.
	 */
	if (mode->clock > 594000)
		return MODE_CLOCK_HIGH;

	return MODE_OK;
}

static bool sun8i_dw_hdmi_node_is_tcon_top(struct device_node *node)
{
	return IS_ENABLED(CONFIG_DRM_SUN8I_TCON_TOP) &&
		!!of_match_node(sun8i_tcon_top_of_table, node);
}

static u32 sun8i_dw_hdmi_find_possible_crtcs(struct drm_device *drm,
					     struct device_node *node)
{
	struct device_node *port, *ep, *remote, *remote_port;
	u32 crtcs = 0;

	remote = of_graph_get_remote_node(node, 0, -1);
	if (!remote)
		return 0;

	if (sun8i_dw_hdmi_node_is_tcon_top(remote)) {
		port = of_graph_get_port_by_id(remote, 4);
		if (!port)
			goto crtcs_exit;

		for_each_child_of_node(port, ep) {
			remote_port = of_graph_get_remote_port(ep);
			if (remote_port) {
				crtcs |= drm_of_crtc_port_mask(drm, remote_port);
				of_node_put(remote_port);
			}
		}

		of_node_put(port);
	} else {
		crtcs = drm_of_find_possible_crtcs(drm, node);
	}

crtcs_exit:
	of_node_put(remote);

	return crtcs;
}

static int sun8i_dw_hdmi_bind(struct device *dev, struct device *master,
			      void *data)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct dw_hdmi_plat_data *plat_data;
	struct cec_connector_info conn_info;
	struct drm_connector *connector;
	struct drm_device *drm = data;
	struct device_node *phy_node, *remote;
	struct drm_bridge *next_bridge;
	struct sun8i_dw_hdmi_encoder *hdmi_encoder;
	struct drm_encoder *encoder;
	struct sun8i_dw_hdmi *hdmi;
	u32 possible_crtcs;
	int ret;

	if (!pdev->dev.of_node)
		return -ENODEV;

	/*
	 * DW HDMI attaches to the bridge on its output port. Wait for it
	 * here, before anything is registered.
	 */
	remote = of_graph_get_remote_node(dev->of_node, 1, -1);
	if (!remote)
		return -ENODEV;

	next_bridge = of_drm_find_and_get_bridge(remote);
	of_node_put(remote);
	if (!next_bridge)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "Next bridge not ready\n");
	drm_bridge_put(next_bridge);

	hdmi = devm_drm_bridge_alloc(&pdev->dev, struct sun8i_dw_hdmi,
				     bridge, &sun8i_hdmi_enc_bridge_funcs);
	if (IS_ERR(hdmi))
		return PTR_ERR(hdmi);

	plat_data = &hdmi->plat_data;
	hdmi->dev = &pdev->dev;

	hdmi->quirks = of_device_get_match_data(dev);

	possible_crtcs = sun8i_dw_hdmi_find_possible_crtcs(drm, dev->of_node);
	/*
	 * If we failed to find the CRTC(s) which this encoder is
	 * supposed to be connected to, it's because the CRTC has
	 * not been registered yet.  Defer probing, and hope that
	 * the required CRTC is added later.
	 */
	if (possible_crtcs == 0)
		return -EPROBE_DEFER;

	hdmi->rst_ctrl = devm_reset_control_get(dev, "ctrl");
	if (IS_ERR(hdmi->rst_ctrl))
		return dev_err_probe(dev, PTR_ERR(hdmi->rst_ctrl),
				     "Could not get ctrl reset control\n");

	hdmi->clk_tmds = devm_clk_get(dev, "tmds");
	if (IS_ERR(hdmi->clk_tmds))
		return dev_err_probe(dev, PTR_ERR(hdmi->clk_tmds),
				     "Couldn't get the tmds clock\n");

	hdmi->regulator = devm_regulator_get(dev, "hvcc");
	if (IS_ERR(hdmi->regulator))
		return dev_err_probe(dev, PTR_ERR(hdmi->regulator),
				     "Couldn't get regulator\n");

	ret = regulator_enable(hdmi->regulator);
	if (ret) {
		dev_err(dev, "Failed to enable regulator\n");
		return ret;
	}

	ret = reset_control_deassert(hdmi->rst_ctrl);
	if (ret) {
		dev_err(dev, "Could not deassert ctrl reset control\n");
		goto err_disable_regulator;
	}

	ret = clk_prepare_enable(hdmi->clk_tmds);
	if (ret) {
		dev_err(dev, "Could not enable tmds clock\n");
		goto err_assert_ctrl_reset;
	}

	phy_node = of_parse_phandle(dev->of_node, "phys", 0);
	if (!phy_node) {
		dev_err(dev, "Can't found PHY phandle\n");
		ret = -EINVAL;
		goto err_disable_clk_tmds;
	}

	ret = sun8i_hdmi_phy_get(hdmi, phy_node);
	of_node_put(phy_node);
	if (ret) {
		dev_err(dev, "Couldn't get the HDMI PHY\n");
		goto err_disable_clk_tmds;
	}

	ret = sun8i_hdmi_phy_init(hdmi->phy);
	if (ret)
		goto err_disable_clk_tmds;

	hdmi_encoder = drmm_encoder_alloc(drm, struct sun8i_dw_hdmi_encoder,
					  encoder, NULL, DRM_MODE_ENCODER_TMDS,
					  NULL);
	if (IS_ERR(hdmi_encoder)) {
		ret = PTR_ERR(hdmi_encoder);
		goto err_deinit_phy;
	}

	hdmi_encoder->hdmi = hdmi;
	encoder = &hdmi_encoder->encoder;
	encoder->possible_crtcs = possible_crtcs;
	drm_encoder_helper_add(encoder, &sun8i_dw_hdmi_encoder_helper_funcs);

	plat_data->mode_valid = hdmi->quirks->mode_valid;
	plat_data->use_drm_infoframe = hdmi->quirks->use_drm_infoframe;
	plat_data->output_port = 1;
	sun8i_hdmi_phy_set_ops(hdmi->phy, plat_data);

	platform_set_drvdata(pdev, hdmi);

	hdmi->hdmi = dw_hdmi_probe(pdev, plat_data);
	if (IS_ERR(hdmi->hdmi)) {
		ret = PTR_ERR(hdmi->hdmi);
		goto err_deinit_phy;
	}

	hdmi->next_bridge = of_drm_find_and_get_bridge(dev->of_node);
	if (!hdmi->next_bridge) {
		ret = -ENODEV;
		goto err_remove_dw_hdmi;
	}

	hdmi->bridge.type = DRM_MODE_CONNECTOR_HDMIA;
	hdmi->bridge.interlace_allowed = true;

	drm_bridge_add(&hdmi->bridge);

	ret = drm_bridge_attach(encoder, &hdmi->bridge, NULL,
				DRM_BRIDGE_ATTACH_NO_CONNECTOR);
	if (ret)
		goto err_remove_bridge;

	connector = drm_bridge_connector_init(drm, encoder);
	if (IS_ERR(connector)) {
		dev_err(dev, "Unable to create HDMI bridge connector\n");
		ret = PTR_ERR(connector);
		goto err_remove_bridge;
	}

	hdmi->connector = connector;
	drm_connector_attach_encoder(connector, encoder);

	/*
	 * drm_connector_attach_max_bpc_property() requires the
	 * connector to have a state.
	 */
	if (!connector->state) {
		struct drm_connector_state *conn_state;

		conn_state = drm_atomic_helper_connector_create_state(connector);
		if (IS_ERR(conn_state)) {
			ret = PTR_ERR(conn_state);
			goto err_remove_bridge;
		}

		connector->state = conn_state;
	}

	drm_connector_attach_max_bpc_property(connector, 8, 16);

	if (hdmi->quirks->use_drm_infoframe)
		drm_connector_attach_hdr_output_metadata_property(connector);

	cec_fill_conn_info_from_drm(&conn_info, connector);

	hdmi->cec_notifier = cec_notifier_conn_register(&pdev->dev, NULL,
							&conn_info);
	if (!hdmi->cec_notifier) {
		ret = -ENOMEM;
		goto err_remove_bridge;
	}

	return 0;

err_remove_bridge:
	drm_bridge_remove(&hdmi->bridge);
	drm_bridge_put(hdmi->next_bridge);
err_remove_dw_hdmi:
	dw_hdmi_remove(hdmi->hdmi);
err_deinit_phy:
	sun8i_hdmi_phy_deinit(hdmi->phy);
err_disable_clk_tmds:
	clk_disable_unprepare(hdmi->clk_tmds);
err_assert_ctrl_reset:
	reset_control_assert(hdmi->rst_ctrl);
err_disable_regulator:
	regulator_disable(hdmi->regulator);

	return ret;
}

static void sun8i_dw_hdmi_unbind(struct device *dev, struct device *master,
				 void *data)
{
	struct sun8i_dw_hdmi *hdmi = dev_get_drvdata(dev);

	drm_bridge_remove(&hdmi->bridge);
	drm_bridge_put(hdmi->next_bridge);
	dw_hdmi_remove(hdmi->hdmi);
	sun8i_hdmi_phy_deinit(hdmi->phy);
	clk_disable_unprepare(hdmi->clk_tmds);
	reset_control_assert(hdmi->rst_ctrl);
	regulator_disable(hdmi->regulator);
}

static const struct component_ops sun8i_dw_hdmi_ops = {
	.bind	= sun8i_dw_hdmi_bind,
	.unbind	= sun8i_dw_hdmi_unbind,
};

static int sun8i_dw_hdmi_probe(struct platform_device *pdev)
{
	return component_add(&pdev->dev, &sun8i_dw_hdmi_ops);
}

static void sun8i_dw_hdmi_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &sun8i_dw_hdmi_ops);
}

static const struct sun8i_dw_hdmi_quirks sun8i_a83t_quirks = {
	.mode_valid = sun8i_dw_hdmi_mode_valid_a83t,
};

static const struct sun8i_dw_hdmi_quirks sun50i_h6_quirks = {
	.mode_valid = sun8i_dw_hdmi_mode_valid_h6,
	.use_drm_infoframe = true,
};

static const struct of_device_id sun8i_dw_hdmi_dt_ids[] = {
	{
		.compatible = "allwinner,sun8i-a83t-dw-hdmi",
		.data = &sun8i_a83t_quirks,
	},
	{
		.compatible = "allwinner,sun50i-h6-dw-hdmi",
		.data = &sun50i_h6_quirks,
	},
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, sun8i_dw_hdmi_dt_ids);

static struct platform_driver sun8i_dw_hdmi_pltfm_driver = {
	.probe  = sun8i_dw_hdmi_probe,
	.remove = sun8i_dw_hdmi_remove,
	.driver = {
		.name = "sun8i-dw-hdmi",
		.of_match_table = sun8i_dw_hdmi_dt_ids,
	},
};

static int __init sun8i_dw_hdmi_init(void)
{
	int ret;

	ret = platform_driver_register(&sun8i_dw_hdmi_pltfm_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&sun8i_hdmi_phy_driver);
	if (ret) {
		platform_driver_unregister(&sun8i_dw_hdmi_pltfm_driver);
		return ret;
	}

	return ret;
}

static void __exit sun8i_dw_hdmi_exit(void)
{
	platform_driver_unregister(&sun8i_dw_hdmi_pltfm_driver);
	platform_driver_unregister(&sun8i_hdmi_phy_driver);
}

module_init(sun8i_dw_hdmi_init);
module_exit(sun8i_dw_hdmi_exit);

MODULE_AUTHOR("Jernej Skrabec <jernej.skrabec@siol.net>");
MODULE_DESCRIPTION("Allwinner DW HDMI bridge");
MODULE_LICENSE("GPL");
