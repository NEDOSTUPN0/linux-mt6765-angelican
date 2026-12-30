// SPDX-License-Identifier: GPL-2.0
/*
 * BC1.2 charger detection of the MediaTek MT6357 PMIC.
 *
 * Reports what kind of port VBUS comes from. It never programs the charger;
 * charger drivers read the USB type and choose their limits. The detection
 * sequence follows MediaTek's downstream mt6357-charger-type.c.
 */
#include <linux/bitfield.h>
#include <linux/interrupt.h>
#include <linux/mfd/mt6357/registers.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/mtk-tphy.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/usb/role.h>

/* MT6357_CHR_TOP_CON0 */
#define RGS_CHRDET		BIT(4)

/* MT6357_CHR_CON8. The two-bit fields select the line, see BC11_DP and BC11_DM. */
#define BC11_VREF_VTH		GENMASK(1, 0)
#define BC11_CMP_EN		GENMASK(3, 2)
#define BC11_IPD_EN		GENMASK(5, 4)
#define BC11_IPU_EN		GENMASK(7, 6)
#define BC11_BIAS_EN		BIT(8)
#define BC11_BB_CTRL		BIT(9)
#define BC11_RST		BIT(10)
#define BC11_VSRC_EN		GENMASK(12, 11)
#define BC11_CMP_OUT		BIT(14)

#define BC11_DM			1
#define BC11_DP			2

/* Everything a detection step sets, so that a write leaves no leftovers */
#define BC11_STEP		(BC11_VREF_VTH | BC11_CMP_EN | BC11_IPD_EN | \
				 BC11_IPU_EN | BC11_VSRC_EN)

#define POLL_MS			5000
#define DETECT_TRIES		3

struct mt6357_chrtype {
	struct device *dev;
	struct regmap *regmap;
	struct phy *phy;
	struct usb_role_switch *role_sw;
	struct power_supply *psy;
	struct delayed_work work;
	enum power_supply_usb_type type;
	bool online;
};

static int mt6357_chrtype_step(struct mt6357_chrtype *ct, u32 val)
{
	unsigned int out;
	int ret;

	ret = regmap_update_bits(ct->regmap, MT6357_CHR_CON8, BC11_STEP, val);
	if (ret)
		return ret;
	msleep(80);
	ret = regmap_read(ct->regmap, MT6357_CHR_CON8, &out);
	if (ret)
		return ret;
	ret = regmap_update_bits(ct->regmap, MT6357_CHR_CON8, BC11_STEP, 0);

	return ret ?: !!(out & BC11_CMP_OUT);
}

static int mt6357_chrtype_measure(struct mt6357_chrtype *ct)
{
	int ret;

	/* Data contact: a connected port pulls D+ low against a weak pull-up */
	ret = mt6357_chrtype_step(ct, FIELD_PREP(BC11_IPU_EN, BC11_DP) |
				  FIELD_PREP(BC11_IPD_EN, BC11_DM) |
				  FIELD_PREP(BC11_VREF_VTH, 1) |
				  FIELD_PREP(BC11_CMP_EN, BC11_DP));
	if (ret)	/* floating lines, not a BC1.2 port */
		return ret < 0 ? ret : POWER_SUPPLY_USB_TYPE_UNKNOWN;

	/* Primary: a charging port returns the voltage driven on D+ on D- */
	ret = mt6357_chrtype_step(ct, FIELD_PREP(BC11_VSRC_EN, BC11_DP) |
				  FIELD_PREP(BC11_IPD_EN, BC11_DM) |
				  FIELD_PREP(BC11_CMP_EN, BC11_DM));
	if (ret <= 0)
		return ret ?: POWER_SUPPLY_USB_TYPE_SDP;

	/* Secondary: only a dedicated charger shorts D- to D+ */
	ret = mt6357_chrtype_step(ct, FIELD_PREP(BC11_VSRC_EN, BC11_DM) |
				  FIELD_PREP(BC11_IPD_EN, BC11_DP) |
				  FIELD_PREP(BC11_CMP_EN, BC11_DP));
	if (ret < 0)
		return ret;

	return ret ? POWER_SUPPLY_USB_TYPE_DCP : POWER_SUPPLY_USB_TYPE_CDP;
}

/* The gadget's own D+ pull-up would spoil the result, so it is off the bus here. */
static int mt6357_chrtype_detect(struct mt6357_chrtype *ct)
{
	enum usb_role role = usb_role_switch_get_role(ct->role_sw);
	int type, ret;

	if (role == USB_ROLE_HOST)	/* VBUS is our own */
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	if (role == USB_ROLE_DEVICE) {
		ret = usb_role_switch_set_role(ct->role_sw, USB_ROLE_NONE);
		if (ret)
			return ret;
	}
	ret = phy_set_mode_ext(ct->phy, PHY_MODE_USB_DEVICE, MTK_TPHY_SUBMODE_BC11_ON);
	if (ret) {
		type = ret;
		goto restore_role;
	}

	type = regmap_update_bits(ct->regmap, MT6357_CHR_CON8, BC11_STEP |
				  BC11_BIAS_EN | BC11_BB_CTRL | BC11_RST,
				  FIELD_PREP(BC11_IPD_EN, BC11_DM) |
				  BC11_BIAS_EN | BC11_BB_CTRL | BC11_RST);
	msleep(50);
	if (!type)
		type = mt6357_chrtype_measure(ct);

	regmap_update_bits(ct->regmap, MT6357_CHR_CON8, BC11_STEP | BC11_BIAS_EN, 0);
	phy_set_mode_ext(ct->phy, PHY_MODE_USB_DEVICE, MTK_TPHY_SUBMODE_BC11_OFF);

restore_role:
	if (role == USB_ROLE_DEVICE)
		usb_role_switch_set_role(ct->role_sw, USB_ROLE_DEVICE);
	else if (usb_role_switch_get_role(ct->role_sw) != role)
		type = -EAGAIN;	/* someone took the port while it was measured */

	return type;
}

static void mt6357_chrtype_work(struct work_struct *work)
{
	struct mt6357_chrtype *ct = container_of(work, struct mt6357_chrtype, work.work);
	int type = POWER_SUPPLY_USB_TYPE_UNKNOWN, i;
	unsigned int val;
	bool online;

	if (regmap_read(ct->regmap, MT6357_CHR_TOP_CON0, &val))
		goto again;
	online = val & RGS_CHRDET;
	if (online == ct->online)
		goto again;

	if (online) {
		msleep(200);	/* the plug's data pins make contact last */
		for (i = 0; i < DETECT_TRIES; i++) {
			type = mt6357_chrtype_detect(ct);
			if (type != -EAGAIN)
				break;
		}
		if (type < 0) {
			dev_warn(ct->dev, "charger detection failed: %d\n", type);
			type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		}
	}

	WRITE_ONCE(ct->type, type);
	WRITE_ONCE(ct->online, online);
	dev_info(ct->dev, "%s\n", !online ? "unplugged" :
		 type == POWER_SUPPLY_USB_TYPE_SDP ? "USB host (SDP)" :
		 type == POWER_SUPPLY_USB_TYPE_CDP ? "charging USB host (CDP)" :
		 type == POWER_SUPPLY_USB_TYPE_DCP ? "charger (DCP)" : "unknown port");
	power_supply_changed(ct->psy);
again:
	/* The interrupt is what counts; this only catches a missed one. */
	queue_delayed_work(system_freezable_power_efficient_wq, &ct->work,
			   msecs_to_jiffies(POLL_MS));
}

static irqreturn_t mt6357_chrtype_irq(int irq, void *data)
{
	struct mt6357_chrtype *ct = data;

	/* Long enough for userspace to notice the charger after a resume */
	pm_wakeup_event(ct->dev, 3000);
	mod_delayed_work(system_freezable_power_efficient_wq, &ct->work, 0);

	return IRQ_HANDLED;
}

static const enum power_supply_property mt6357_chrtype_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static int mt6357_chrtype_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct mt6357_chrtype *ct = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = READ_ONCE(ct->online);
		return 0;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = READ_ONCE(ct->type);
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct power_supply_desc mt6357_chrtype_desc = {
	.name = "mt6357-charger-type",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.properties = mt6357_chrtype_props,
	.num_properties = ARRAY_SIZE(mt6357_chrtype_props),
	.get_property = mt6357_chrtype_get_property,
};

static void mt6357_chrtype_put_role(void *role_sw)
{
	usb_role_switch_put(role_sw);
}

static void mt6357_chrtype_stop(void *data)
{
	struct mt6357_chrtype *ct = data;

	cancel_delayed_work_sync(&ct->work);
}

static int mt6357_chrtype_probe(struct platform_device *pdev)
{
	struct mt6397_chip *pmic = dev_get_drvdata(pdev->dev.parent);
	struct power_supply_config cfg = { };
	struct device *dev = &pdev->dev;
	struct mt6357_chrtype *ct;
	struct device_node *usb;
	int irq, ret;

	ct = devm_kzalloc_obj(dev, *ct);
	if (!ct)
		return -ENOMEM;
	ct->dev = dev;
	ct->regmap = pmic->regmap;
	ct->type = POWER_SUPPLY_USB_TYPE_UNKNOWN;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	ct->phy = devm_phy_get(dev, NULL);
	if (IS_ERR(ct->phy))
		return dev_err_probe(dev, PTR_ERR(ct->phy), "no USB PHY\n");

	usb = of_parse_phandle(dev->of_node, "mediatek,usb-controller", 0);
	if (!usb)
		return dev_err_probe(dev, -EINVAL, "no USB controller\n");
	ct->role_sw = usb_role_switch_find_by_fwnode(of_fwnode_handle(usb));
	of_node_put(usb);
	if (IS_ERR_OR_NULL(ct->role_sw))
		return dev_err_probe(dev, -EPROBE_DEFER, "waiting for the USB role switch\n");
	ret = devm_add_action_or_reset(dev, mt6357_chrtype_put_role, ct->role_sw);
	if (ret)
		return ret;

	cfg.drv_data = ct;
	cfg.fwnode = dev_fwnode(dev);
	ct->psy = devm_power_supply_register(dev, &mt6357_chrtype_desc, &cfg);
	if (IS_ERR(ct->psy))
		return dev_err_probe(dev, PTR_ERR(ct->psy), "no power supply\n");

	INIT_DELAYED_WORK(&ct->work, mt6357_chrtype_work);
	ret = devm_add_action_or_reset(dev, mt6357_chrtype_stop, ct);
	if (ret)
		return ret;

	/*
	 * This is the PMIC's edge interrupt. The other one, "chrdet", stays
	 * asserted for as long as a cable is plugged in.
	 */
	/* A charger plugged into a sleeping phone has to wake it up to be used */
	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, irq, NULL, mt6357_chrtype_irq,
					IRQF_ONESHOT, "mt6357-chrdet", ct);
	if (ret)
		return dev_err_probe(dev, ret, "no charger interrupt\n");
	ret = devm_pm_set_wake_irq(dev, irq);
	if (ret)
		return ret;

	mod_delayed_work(system_freezable_power_efficient_wq, &ct->work, 0);
	return 0;
}

static const struct of_device_id mt6357_chrtype_of_match[] = {
	{ .compatible = "mediatek,mt6357-charger-type" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6357_chrtype_of_match);

static struct platform_driver mt6357_chrtype_driver = {
	.probe = mt6357_chrtype_probe,
	.driver = {
		.name = "mt6357-charger-type",
		.of_match_table = mt6357_chrtype_of_match,
	},
};
module_platform_driver(mt6357_chrtype_driver);

MODULE_DESCRIPTION("MediaTek MT6357 BC1.2 charger detection");
MODULE_LICENSE("GPL");
