// SPDX-License-Identifier: GPL-2.0
/*
 * Qualcomm PMI8998/PM660 Type-C port backend
 *
 * PMI8998 and PM660 predate the standalone Type-C register block found on
 * PM8150B and later PMICs. Their CC/role controls live in the USBIN
 * peripheral, while the PD PHY is a separate PMIC peripheral.
 */

#include <linux/bits.h>
#include <linux/dev_printk.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/usb/tcpm.h>

#include "qcom_pmic_typec.h"
#include "qcom_pmic_typec_port.h"
#include "qcom_pmic_typec_port_pmi8998.h"

/* USBIN Type-C status */
#define TYPEC_SNK_STATUS_REG				0x0b
#define  UFP_TYPEC_MASK					GENMASK(7, 5)
#define  UFP_TYPEC_RDSTD				BIT(7)
#define  UFP_TYPEC_RD1P5				BIT(6)
#define  UFP_TYPEC_RD3P0				BIT(5)

#define TYPEC_SRC_STATUS_REG				0x0c
#define  DETECTED_SRC_TYPE_MASK				GENMASK(3, 0)
#define  SRC_RD_OPEN					BIT(3)
#define  SRC_RD_RA_VCONN				BIT(2)
#define  SRC_DEBUG_ACCESS				BIT(1)
#define  AUDIO_ACCESS_RA_RA				BIT(0)

#define TYPEC_MISC_STATUS_REG				0x0e
#define  SNK_SRC_MODE					BIT(7)
#define  TYPEC_VBUS_DETECT				BIT(6)
#define  TYPEC_VBUS_ERROR				BIT(5)
#define  TYPEC_DEBOUNCE_DONE				BIT(4)
#define  CC_ORIENTATION					BIT(1)
#define  CC_ATTACHED					BIT(0)

/* USBIN Type-C configuration */
#define TYPEC_CFG_REG					0x58
#define  TYPEC_OR_U_USB					BIT(0)

#define TYPEC_CFG_2_REG					0x59
#define  EN_TRY_SOURCE_MODE				BIT(3)
#define  EN_80UA_180UA_CUR_SOURCE			BIT(0)

#define TYPEC_CFG_3_REG					0x5a
#define  EN_TRYSINK_MODE				BIT(2)

#define TYPEC_INTRPT_ENB_REG				0x67
#define  VBUS_ERROR_INT_EN				BIT(5)
#define  DEBOUNCE_DONE_INT_EN				BIT(3)
#define  CCSTATE_CHANGE_INT_EN				BIT(2)
#define  VBUS_DEASSERT_INT_EN				BIT(1)
#define  VBUS_ASSERT_INT_EN				BIT(0)

#define TYPEC_SW_CTRL_REG				0x68
#define  VCONN_EN_ORIENTATION				BIT(6)
#define  VCONN_EN_SRC					BIT(4)
#define  VCONN_EN_VALUE					BIT(3)
#define  POWER_ROLE_CMD_MASK				GENMASK(2, 0)
#define  UFP_EN_CMD					BIT(2)
#define  DFP_EN_CMD					BIT(1)
#define  TYPEC_DISABLE_CMD				BIT(0)

/* Interrupt numbers */
#define PMIC_TYPEC_CHANGE_IRQ				0x0

const struct pmic_typec_port_resources pmi8998_port_res = {
	.nr_irqs = 1,
	.irq_params = {
		{
			.irq_name = "type-c-change",
			.virq = PMIC_TYPEC_CHANGE_IRQ,
		},
	},
};

static int pmi8998_typec_set_power_role(struct pmic_typec_port *port,
					unsigned int role)
{
	int ret;

	ret = regmap_update_bits(port->regmap,
				 port->base + TYPEC_SW_CTRL_REG,
				 POWER_ROLE_CMD_MASK, role);
	if (ret)
		dev_err(port->dev, "failed to set Type-C power role: %d\n", ret);

	return ret;
}

static int pmi8998_typec_get_vbus(struct tcpc_dev *tcpc)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port *port = tcpm->pmic_typec_port;
	unsigned int misc;
	int ret;

	mutex_lock(&port->vbus_lock);
	ret = regmap_read(port->regmap,
			  port->base + TYPEC_MISC_STATUS_REG, &misc);
	if (ret)
		ret = port->vbus_enabled;
	else
		ret = port->vbus_enabled || !!(misc & TYPEC_VBUS_DETECT);
	mutex_unlock(&port->vbus_lock);

	return ret;
}

static int pmi8998_typec_set_vbus(struct tcpc_dev *tcpc, bool on, bool sink)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port *port = tcpm->pmic_typec_port;
	int ret = 0;

	if (!port->vdd_vbus)
		return 0;

	/*
	 * Hold vbus_lock across the regulator toggle and TCPM notification.
	 * vbus_lock also guards port->tcpm_port (assigned in port_start() and
	 * cleared in port_stop()), preventing races during tcpm_register_port()
	 * and tcpm_unregister_port().
	 */
	mutex_lock(&port->vbus_lock);
	if (port->vbus_enabled == on)
		goto done;

	if (on)
		ret = regulator_enable(port->vdd_vbus);
	else
		ret = regulator_disable(port->vdd_vbus);
	if (ret)
		goto done;

	port->vbus_enabled = on;
	if (port->tcpm_port)
		tcpm_vbus_change(port->tcpm_port);

done:
	dev_dbg(port->dev, "set_vbus set: %d result %d\n", on, ret);
	mutex_unlock(&port->vbus_lock);

	return ret;
}

static int pmi8998_typec_get_cc(struct tcpc_dev *tcpc,
				enum typec_cc_status *cc1,
				enum typec_cc_status *cc2)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port *port = tcpm->pmic_typec_port;
	enum typec_cc_status active = TYPEC_CC_OPEN;
	unsigned int snk_stat, src_stat, misc;
	int ret;

	*cc1 = TYPEC_CC_OPEN;
	*cc2 = TYPEC_CC_OPEN;

	ret = regmap_read(port->regmap,
			  port->base + TYPEC_MISC_STATUS_REG, &misc);
	if (ret)
		return ret;

	if (!(misc & CC_ATTACHED))
		return 0;

	/*
	 * CC is not stable until tCCDebounce has elapsed. TCPM ignores
	 * -EBUSY and the DEBOUNCE_DONE interrupt triggers a new read.
	 */
	if (!(misc & TYPEC_DEBOUNCE_DONE))
		return -EBUSY;

	if (misc & SNK_SRC_MODE) {
		ret = regmap_read(port->regmap,
				  port->base + TYPEC_SRC_STATUS_REG, &src_stat);
		if (ret)
			return ret;

		/* Local port is DFP/source; decode the partner's Rd/Ra. */
		switch (src_stat & DETECTED_SRC_TYPE_MASK) {
		case AUDIO_ACCESS_RA_RA:
			*cc1 = TYPEC_CC_RA;
			*cc2 = TYPEC_CC_RA;
			return 0;
		case SRC_DEBUG_ACCESS:
			*cc1 = TYPEC_CC_RD;
			*cc2 = TYPEC_CC_RD;
			return 0;
		case SRC_RD_OPEN:
			active = TYPEC_CC_RD;
			break;
		case SRC_RD_RA_VCONN:
			active = TYPEC_CC_RD;
			*cc1 = TYPEC_CC_RA;
			*cc2 = TYPEC_CC_RA;
			break;
		default:
			dev_warn(port->dev, "unhandled DFP status %#x\n",
				 src_stat);
			return 0;
		}
	} else {
		ret = regmap_read(port->regmap,
				  port->base + TYPEC_SNK_STATUS_REG, &snk_stat);
		if (ret)
			return ret;

		/* Local port is UFP/sink; decode the partner's advertised Rp. */
		switch (snk_stat & UFP_TYPEC_MASK) {
		case UFP_TYPEC_RDSTD:
			active = TYPEC_CC_RP_DEF;
			break;
		case UFP_TYPEC_RD1P5:
			active = TYPEC_CC_RP_1_5;
			break;
		case UFP_TYPEC_RD3P0:
			active = TYPEC_CC_RP_3_0;
			break;
		default:
			dev_warn(port->dev, "unhandled UFP status %#x\n",
				 snk_stat);
			return 0;
		}
	}

	if (misc & CC_ORIENTATION)
		*cc2 = active;
	else
		*cc1 = active;

	return 0;
}

static int pmi8998_typec_set_cc(struct tcpc_dev *tcpc,
				enum typec_cc_status cc)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port *port = tcpm->pmic_typec_port;
	unsigned int role;
	unsigned int rp_current = 0;
	unsigned long flags;
	int ret;

	switch (cc) {
	case TYPEC_CC_OPEN:
		role = TYPEC_DISABLE_CMD;
		break;
	case TYPEC_CC_RD:
		role = UFP_EN_CMD;
		break;
	case TYPEC_CC_RP_DEF:
		role = DFP_EN_CMD;
		rp_current = 0;
		break;
	case TYPEC_CC_RP_1_5:
	case TYPEC_CC_RP_3_0:
		/*
		 * PMI8998/PM660 can only source 80 uA (default) or 180 uA
		 * (1.5 A). Advertise 1.5 A for 3.0 A requests; TCPM ignores
		 * set_cc() errors and would otherwise keep a stale Rp.
		 */
		role = DFP_EN_CMD;
		rp_current = EN_80UA_180UA_CUR_SOURCE;
		break;
	default:
		return -EINVAL;
	}

	spin_lock_irqsave(&port->lock, flags);

	if (role == DFP_EN_CMD) {
		ret = regmap_update_bits(port->regmap,
					 port->base + TYPEC_CFG_2_REG,
					 EN_80UA_180UA_CUR_SOURCE,
					 rp_current);
		if (ret)
			goto out;
	}

	ret = pmi8998_typec_set_power_role(port, role);

out:
	spin_unlock_irqrestore(&port->lock, flags);
	return ret;
}

static int pmi8998_typec_set_polarity(struct tcpc_dev *tcpc,
				      enum typec_cc_polarity polarity)
{
	/* USB PHY orientation is handled outside this PMIC Type-C block. */
	return 0;
}

static int pmi8998_typec_set_vconn(struct tcpc_dev *tcpc, bool on)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port *port = tcpm->pmic_typec_port;
	unsigned int misc, orientation, mask, val;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&port->lock, flags);

	ret = regmap_read(port->regmap,
			  port->base + TYPEC_MISC_STATUS_REG, &misc);
	if (ret)
		goto out;

	/* VCONN is driven on the inactive CC pin. */
	orientation = (misc & CC_ORIENTATION) ? 0 : VCONN_EN_ORIENTATION;

	if (on) {
		mask = VCONN_EN_ORIENTATION | VCONN_EN_VALUE;
		val = orientation | VCONN_EN_VALUE;
	} else {
		mask = VCONN_EN_VALUE;
		val = 0;
	}

	ret = regmap_update_bits(port->regmap,
				 port->base + TYPEC_SW_CTRL_REG,
				 mask, val);

out:
	spin_unlock_irqrestore(&port->lock, flags);
	return ret;
}

/*
 * Restarting the state machine doesn't raise an interrupt if it stays
 * attached, and TCPM doesn't look at CC by itself when it starts toggling.
 */
static void pmi8998_typec_report_attached(struct pmic_typec_port *port)
{
	struct tcpm_port *tcpm_port;
	unsigned int misc;

	/* port_stop() may clear it while TCPM is still running */
	mutex_lock(&port->vbus_lock);
	tcpm_port = port->tcpm_port;
	mutex_unlock(&port->vbus_lock);

	if (!tcpm_port)
		return;

	if (regmap_read(port->regmap, port->base + TYPEC_MISC_STATUS_REG, &misc))
		return;

	if (!(misc & CC_ATTACHED))
		return;

	tcpm_vbus_change(tcpm_port);
	tcpm_cc_change(tcpm_port);
}

static int pmi8998_typec_start_toggling(struct tcpc_dev *tcpc,
					enum typec_port_type port_type,
					enum typec_cc_status cc)
{
	struct pmic_typec *tcpm = tcpc_to_tcpm(tcpc);
	struct pmic_typec_port *port = tcpm->pmic_typec_port;
	unsigned int role;
	unsigned int try_src = 0;
	unsigned int try_snk = 0;
	unsigned long flags;
	int ret;

	switch (port_type) {
	case TYPEC_PORT_SRC:
		role = DFP_EN_CMD;
		break;
	case TYPEC_PORT_SNK:
		role = UFP_EN_CMD;
		break;
	case TYPEC_PORT_DRP:
		role = 0;
		/*
		 * Keep hardware Try.SNK enabled while TCPM owns the policy
		 * state machine.
		 */
		try_snk = EN_TRYSINK_MODE;
		break;
	default:
		return -EINVAL;
	}

	spin_lock_irqsave(&port->lock, flags);

	ret = regmap_update_bits(port->regmap,
				 port->base + TYPEC_CFG_2_REG,
				 EN_TRY_SOURCE_MODE, try_src);
	if (ret)
		goto out;

	ret = regmap_update_bits(port->regmap,
				 port->base + TYPEC_CFG_3_REG,
				 EN_TRYSINK_MODE, try_snk);
	if (ret)
		goto out;

	/* Disable first so the state machine restarts toggling. */
	ret = pmi8998_typec_set_power_role(port, TYPEC_DISABLE_CMD);
	if (ret)
		goto out;

	ret = pmi8998_typec_set_power_role(port, role);

out:
	spin_unlock_irqrestore(&port->lock, flags);

	if (!ret)
		pmi8998_typec_report_attached(port);

	return ret;
}

static irqreturn_t pmi8998_typec_isr(int irq, void *dev_id)
{
	struct pmic_typec_port_irq_data *irq_data = dev_id;
	struct pmic_typec_port *port = irq_data->pmic_typec_port;
	unsigned int misc;
	bool vbus;
	bool vbus_change = false;
	bool cc_change = false;
	int ret;

	/*
	 * PMI8998/PM660 expose a single aggregate Type-C change interrupt.
	 * Always notify TCPM of CC changes. Only generate a VBUS event when
	 * the hardware VBUS state changes, or on the first observation so
	 * TCPM can establish the initial vSafe0V state.
	 */
	mutex_lock(&port->vbus_lock);

	ret = regmap_read(port->regmap,
			  port->base + TYPEC_MISC_STATUS_REG, &misc);
	if (ret)
		goto done;

	if (misc & TYPEC_VBUS_ERROR)
		dev_warn_ratelimited(port->dev, "Type-C VBUS error\n");

	vbus = !!(misc & TYPEC_VBUS_DETECT);
	if (!port->vbus_valid || vbus != port->vbus_present) {
		port->vbus_present = vbus;
		port->vbus_valid = true;
		vbus_change = true;
	}

	cc_change = true;

done:
	mutex_unlock(&port->vbus_lock);

	if (vbus_change)
		tcpm_vbus_change(port->tcpm_port);

	if (cc_change)
		tcpm_cc_change(port->tcpm_port);

	return IRQ_HANDLED;
}

static int pmi8998_typec_port_start(struct pmic_typec *tcpm,
				    struct tcpm_port *tcpm_port)
{
	struct pmic_typec_port *port = tcpm->pmic_typec_port;
	unsigned int irq_mask;
	int ret;

	/* TYPE_C_OR_U_USB == 0 selects the Type-C state machine. */
	ret = regmap_update_bits(port->regmap,
				 port->base + TYPEC_CFG_REG,
				 TYPEC_OR_U_USB, 0);
	if (ret)
		return ret;

	/*
	 * PMI8998/PM660 expose a single aggregate type-c-change interrupt;
	 * the handler re-reads TYPEC_MISC_STATUS_REG to see what changed.
	 */
	irq_mask = CCSTATE_CHANGE_INT_EN | DEBOUNCE_DONE_INT_EN |
		   VBUS_ASSERT_INT_EN | VBUS_DEASSERT_INT_EN |
		   VBUS_ERROR_INT_EN;

	ret = regmap_write(port->regmap,
			   port->base + TYPEC_INTRPT_ENB_REG,
			   irq_mask);
	if (ret)
		return ret;

	/* Select software control for VCONN, initially disabled. */
	ret = regmap_update_bits(port->regmap,
				 port->base + TYPEC_SW_CTRL_REG,
				 VCONN_EN_SRC | VCONN_EN_VALUE,
				 VCONN_EN_SRC);
	if (ret)
		return ret;

	mutex_lock(&port->vbus_lock);
	port->tcpm_port = tcpm_port;
	mutex_unlock(&port->vbus_lock);

	enable_irq(port->irq_data[0].irq);

	/* TCPM may have started toggling before it could be notified */
	pmi8998_typec_report_attached(port);

	return 0;
}

static void pmi8998_typec_port_stop(struct pmic_typec *tcpm)
{
	struct pmic_typec_port *port = tcpm->pmic_typec_port;

	disable_irq(port->irq_data[0].irq);

	mutex_lock(&port->vbus_lock);
	port->tcpm_port = NULL;
	mutex_unlock(&port->vbus_lock);
}

int qcom_pmic_typec_pmi8998_port_probe(struct platform_device *pdev,
				       struct pmic_typec *tcpm,
				       const struct pmic_typec_port_resources *res,
				       struct regmap *regmap,
				       u32 base)
{
	struct device *dev = &pdev->dev;
	struct pmic_typec_port *port;
	struct pmic_typec_port_irq_data *irq_data;
	struct fwnode_handle *connector;
	int irq;
	int ret;

	if (!res->nr_irqs || res->nr_irqs > PMIC_TYPEC_MAX_IRQS)
		return -EINVAL;

	port = devm_kzalloc_obj(dev, *port);
	if (!port)
		return -ENOMEM;

	irq_data = devm_kzalloc_objs(dev, *irq_data, res->nr_irqs);
	if (!irq_data)
		return -ENOMEM;

	connector = device_get_named_child_node(dev, "connector");
	if (!connector)
		return -EINVAL;

	port->vdd_vbus = devm_of_regulator_get_optional(dev,
							to_of_node(connector),
							"vbus");
	fwnode_handle_put(connector);
	if (IS_ERR(port->vdd_vbus)) {
		if (PTR_ERR(port->vdd_vbus) != -ENODEV)
			return PTR_ERR(port->vdd_vbus);
		port->vdd_vbus = NULL;
	}

	irq = platform_get_irq_byname(pdev, res->irq_params[0].irq_name);
	if (irq < 0)
		return irq;

	irq_data->pmic_typec_port = port;
	irq_data->irq = irq;
	irq_data->virq = res->irq_params[0].virq;

	port->dev = dev;
	port->regmap = regmap;
	port->base = base;
	port->nr_irqs = res->nr_irqs;
	port->irq_data = irq_data;
	mutex_init(&port->vbus_lock);
	spin_lock_init(&port->lock);

	ret = devm_request_threaded_irq(dev, irq, NULL,
					pmi8998_typec_isr,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					res->irq_params[0].irq_name, irq_data);
	if (ret)
		return ret;

	tcpm->pmic_typec_port = port;

	tcpm->tcpc.get_vbus = pmi8998_typec_get_vbus;
	tcpm->tcpc.set_vbus = pmi8998_typec_set_vbus;
	tcpm->tcpc.get_cc = pmi8998_typec_get_cc;
	tcpm->tcpc.set_cc = pmi8998_typec_set_cc;
	tcpm->tcpc.set_polarity = pmi8998_typec_set_polarity;
	tcpm->tcpc.set_vconn = pmi8998_typec_set_vconn;
	tcpm->tcpc.start_toggling = pmi8998_typec_start_toggling;

	tcpm->port_start = pmi8998_typec_port_start;
	tcpm->port_stop = pmi8998_typec_port_stop;

	return 0;
}
