/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _Q6_VOICE_CAL_H
#define _Q6_VOICE_CAL_H

#include <linux/types.h>

struct device;

struct q6voice_cal_table {
	u32 offset;	/* from the start of the cal buffer */
	u32 size;	/* 0 if the table is absent */
};

struct q6voice_cal {
	void *cpu;
	dma_addr_t dma;
	size_t size;

	u32 tx_topo, rx_topo;	/* 0 if the ACDB has none */
	struct q6voice_cal_table dev_cfg;
	struct q6voice_cal_table stat;
	struct q6voice_cal_table dyn;
};

/* Memory map descriptor table, at the start of the cal buffer */
#define Q6VOICE_CAL_DATA_OFFSET		SZ_4K

extern const u32 q6voice_cal_stat_cols[];
extern const size_t q6voice_cal_stat_cols_size;
extern const u32 q6voice_cal_dyn_cols[];
extern const size_t q6voice_cal_dyn_cols_size;

int q6voice_cal_build(struct device *dev, const char * const *fw_names,
		      int num_fw, u32 tx_id, u32 rx_id, u32 afe_rate,
		      struct q6voice_cal *cal);
void q6voice_cal_free(struct device *dev, struct q6voice_cal *cal);

#endif /* _Q6_VOICE_CAL_H */
