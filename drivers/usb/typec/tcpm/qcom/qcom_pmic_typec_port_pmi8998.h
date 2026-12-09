/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __QCOM_PMIC_TYPEC_PORT_PMI8998_H__
#define __QCOM_PMIC_TYPEC_PORT_PMI8998_H__

#include "qcom_pmic_typec_port.h"

extern const struct pmic_typec_port_resources pmi8998_port_res;

int qcom_pmic_typec_pmi8998_port_probe(struct platform_device *pdev,
				       struct pmic_typec *tcpm,
				       const struct pmic_typec_port_resources *res,
				       struct regmap *regmap,
				       u32 base);

#endif /* __QCOM_PMIC_TYPEC_PORT_PMI8998_H__ */
