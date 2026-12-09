// SPDX-License-Identifier: GPL-2.0
/*
 * Voice processing (CVP) calibration from vendor ACDB files.
 *
 * The vendor audio calibration database (*.acdb, "QCMSNDDB") holds the
 * tuning of the voice processing chain: echo canceller, noise suppression,
 * gains, filters. Android's acdb loader converts the tables of a tx/rx
 * device pair into the column-indexed format the CVD expects and registers
 * them with the vocproc, which then picks the matching row for the current
 * network, sample rates, vocoder and volume step itself.
 *
 * This builds the same tables from the ACDB files directly.
 */

#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include "q6voice-cal.h"

#define ACDB_MAGIC		"QCMSNDDB"
#define ACDB_FIRST_SECTION	0x20

#define ACDB_DEV_PROP_VOC_TOPO	0x000113af

#define CVD_MID_DEV_INFO	0x000130b0
#define CVD_PID_RX_DEV_ID	0x000130b1
#define CVD_PID_TX_DEV_ID	0x000130b5

#define CVD_FEATURE_SET_DEFAULT	0

#define CVD_COL_TYPE_U32	0x0001135c

/*
 * Column info: number of columns, then { column id, type, value meaning
 * "not applicable" } in the order the columns appear in the tables.
 */
const u32 q6voice_cal_stat_cols[] = {
	7,
	0x00011350, CVD_COL_TYPE_U32, 0x0001135e,	/* network */
	0x00011352, CVD_COL_TYPE_U32, 0,		/* rx sampling rate */
	0x00011351, CVD_COL_TYPE_U32, 0,		/* tx sampling rate */
	0x00013082, CVD_COL_TYPE_U32, 0x00013085,	/* tx vocoder operating mode */
	0x00013083, CVD_COL_TYPE_U32, 0x00013085,	/* rx vocoder operating mode */
	0x00013081, CVD_COL_TYPE_U32, 0x00010fc0,	/* media id */
	0x00013084, CVD_COL_TYPE_U32, 0x0001308a,	/* feature */
};

const u32 q6voice_cal_dyn_cols[] = {
	8,
	0x00011350, CVD_COL_TYPE_U32, 0x0001135e,	/* network */
	0x00011352, CVD_COL_TYPE_U32, 0,		/* rx sampling rate */
	0x00011351, CVD_COL_TYPE_U32, 0,		/* tx sampling rate */
	0x00011358, CVD_COL_TYPE_U32, 0xffffffff,	/* rx volume index */
	0x00013082, CVD_COL_TYPE_U32, 0x00013085,	/* tx vocoder operating mode */
	0x00013083, CVD_COL_TYPE_U32, 0x00013085,	/* rx vocoder operating mode */
	0x00013081, CVD_COL_TYPE_U32, 0x00010fc0,	/* media id */
	0x00013084, CVD_COL_TYPE_U32, 0x0001308a,	/* feature */
};

EXPORT_SYMBOL_GPL(q6voice_cal_stat_cols);
EXPORT_SYMBOL_GPL(q6voice_cal_dyn_cols);

const size_t q6voice_cal_stat_cols_size = sizeof(q6voice_cal_stat_cols);
EXPORT_SYMBOL_GPL(q6voice_cal_stat_cols_size);
const size_t q6voice_cal_dyn_cols_size = sizeof(q6voice_cal_dyn_cols);
EXPORT_SYMBOL_GPL(q6voice_cal_dyn_cols_size);

struct acdb_sect {
	const u8 *data;
	u32 size;
};

static bool rd32(const struct acdb_sect *s, u32 off, u32 *val)
{
	if (off > s->size || s->size - off < 4)
		return false;

	*val = get_unaligned_le32(s->data + off);
	return true;
}

static int acdb_sect(const struct firmware *fw, const char *tag,
		     struct acdb_sect *s)
{
	size_t off = ACDB_FIRST_SECTION;
	u32 size;

	if (fw->size < ACDB_FIRST_SECTION ||
	    memcmp(fw->data, ACDB_MAGIC, 8))
		return -EINVAL;

	while (fw->size - off >= 12) {
		size = get_unaligned_le32(fw->data + off + 8);
		if (fw->size - off - 12 < size)
			return -EINVAL;

		if (!memcmp(fw->data + off, tag, 8)) {
			s->data = fw->data + off + 12;
			s->size = size;
			return 0;
		}

		off += 12 + size;
	}

	return -ENOENT;
}

/* Find the LUT row starting with @key; rows have @nkeys keys + 2 words */
static int acdb_lut_find(const struct acdb_sect *lut, const u32 *key,
			 int nkeys, int match, u32 *row)
{
	u32 rw = nkeys + 2, n, i, k;

	if (!rd32(lut, 0, &n) || n > (lut->size - 4) / (4 * rw))
		return -EINVAL;

	for (i = 0; i < n; i++) {
		for (k = 0; k < rw; k++)
			if (!rd32(lut, 4 + 4 * (i * rw + k), &row[k]))
				return -EINVAL;

		for (k = 0; k < match; k++)
			if (row[k] != key[k])
				break;
		if (k == match)
			return 0;
	}

	return -ENOENT;
}

struct u32_set {
	u32 *val;
	u32 *pos;
	u32 count, max;
};

static int set_find(const struct u32_set *s, u32 val)
{
	int i;

	for (i = 0; i < s->count; i++)
		if (s->val[i] == val)
			return i;

	return -1;
}

static int set_add(struct u32_set *s, u32 val, u32 pos)
{
	int i = set_find(s, val);

	if (i >= 0)
		return i;
	if (s->count == s->max)
		return -ENOSPC;

	s->val[s->count] = val;
	s->pos[s->count] = pos;
	return s->count++;
}

static int set_alloc(struct u32_set *s, u32 max)
{
	s->count = 0;
	s->max = max;
	s->val = kvcalloc(max, sizeof(u32), GFP_KERNEL);
	s->pos = kvcalloc(max, sizeof(u32), GFP_KERNEL);
	return (s->val && s->pos) ? 0 : -ENOMEM;
}

static void set_free(struct u32_set *s)
{
	kvfree(s->val);
	kvfree(s->pos);
}

struct out_buf {
	u8 *data;
	u32 len, max;
};

static int out_put(struct out_buf *o, const void *src, u32 len)
{
	u32 padded = ALIGN(len, 4);

	if (o->max - o->len < padded)
		return -ENOSPC;

	memcpy(o->data + o->len, src, len);
	memset(o->data + o->len + len, 0, padded - len);
	o->len += padded;
	return 0;
}

static int out_u32(struct out_buf *o, u32 val)
{
	__le32 v = cpu_to_le32(val);

	return out_put(o, &v, 4);
}

static void out_set_u32(struct out_buf *o, u32 off, u32 val)
{
	put_unaligned_le32(val, o->data + off);
}

struct acdb_tbl {
	struct acdb_sect lut, cdft, cdot, cvd, ofst, pool;
};

static int acdb_tbl_get(const struct firmware *fw, const char *pfx,
			struct acdb_tbl *t)
{
	char tag[9];
	int ret;

	snprintf(tag, sizeof(tag), "%sLUT0", pfx);
	ret = acdb_sect(fw, tag, &t->lut);
	if (ret)
		return ret;
	snprintf(tag, sizeof(tag), "%sCDFT", pfx);
	ret = acdb_sect(fw, tag, &t->cdft);
	if (ret)
		return ret;
	snprintf(tag, sizeof(tag), "%sCDOT", pfx);
	ret = acdb_sect(fw, tag, &t->cdot);
	if (ret)
		return ret;
	snprintf(tag, sizeof(tag), "%sCVD0", pfx);
	ret = acdb_sect(fw, tag, &t->cvd);
	if (ret)
		return ret;
	snprintf(tag, sizeof(tag), "%sOFST", pfx);
	ret = acdb_sect(fw, tag, &t->ofst);
	if (ret)
		return ret;

	return acdb_sect(fw, "DATAPOOL", &t->pool);
}

/*
 * Build a column-indexed vocproc table (static: VPST, dynamic: VPDY):
 *
 *   u32 version (1), u32 reserved, u32 lut_size, u32 num_rows
 *   num_rows * { u32 column[ncols], u32 cdft_offset, u32 cdot_offset }
 *   u32 cdft_size, { u32 n, n * { u32 module_id, u32 param_id } } ...
 *   u32 cdot_size, { u32 n, n * { u32 data_offset } } ...
 *   u32 data_size, { u32 size, u8 data[size] } ...
 *
 * Offsets are relative to the section following the size word.
 */
static int build_vocproc_table(const struct firmware *fw, const char *pfx,
			       const u32 *key, int nkeys, int match, int ncols,
			       struct out_buf *o)
{
	struct u32_set cdfts = {}, cdots = {}, pool = {};
	u32 row[8], nrows, ofs_off, cvd_off, fo, dof, n, p, len, i, j, k;
	u32 sect_start, lut_start;
	struct acdb_tbl t;
	int ret, idx;

	ret = acdb_tbl_get(fw, pfx, &t);
	if (ret)
		return ret;

	ret = acdb_lut_find(&t.lut, key, nkeys, match, row);
	if (ret)
		return ret;

	ofs_off = row[nkeys];
	cvd_off = row[nkeys + 1];
	if (!rd32(&t.ofst, ofs_off, &nrows) || !nrows ||
	    nrows > (t.ofst.size - ofs_off - 4) / 8 ||
	    cvd_off > t.cvd.size ||
	    nrows > (t.cvd.size - cvd_off) / (4 * ncols))
		return -EINVAL;

	if (set_alloc(&cdfts, nrows) || set_alloc(&cdots, nrows) ||
	    set_alloc(&pool, t.pool.size / 4 + 1)) {
		ret = -ENOMEM;
		goto out;
	}

	/* Header and rows; offsets are filled in below */
	ret = out_u32(o, 1);
	ret = ret ?: out_u32(o, 0);
	ret = ret ?: out_u32(o, 4 + nrows * (ncols + 2) * 4);
	ret = ret ?: out_u32(o, nrows);
	if (ret)
		goto out;

	lut_start = o->len;
	for (i = 0; i < nrows; i++) {
		for (k = 0; k < ncols; k++) {
			if (!rd32(&t.cvd, cvd_off + 4 + 4 * (i * ncols + k), &n)) {
				ret = -EINVAL;
				goto out;
			}
			ret = out_u32(o, n);
			if (ret)
				goto out;
		}
		ret = out_u32(o, 0);
		ret = ret ?: out_u32(o, 0);
		if (ret)
			goto out;
	}

	/* Calibration data definition tables: module and parameter ids */
	sect_start = o->len;
	ret = out_u32(o, 0);
	if (ret)
		goto out;

	for (i = 0; i < nrows; i++) {
		if (!rd32(&t.ofst, ofs_off + 4 + 8 * i, &fo) ||
		    !rd32(&t.cdft, fo, &n) || t.cdft.size - fo - 4 < 8ULL * n) {
			ret = -EINVAL;
			goto out;
		}

		idx = set_find(&cdfts, fo);
		if (idx < 0) {
			idx = set_add(&cdfts, fo, o->len - sect_start - 4);
			ret = idx < 0 ? idx : out_put(o, t.cdft.data + fo, 4 + 8 * n);
			if (ret)
				goto out;
		}
		out_set_u32(o, lut_start + 4 * (i * (ncols + 2) + ncols),
			    cdfts.pos[idx]);
	}
	out_set_u32(o, sect_start, o->len - sect_start - 4);

	/* Collect the data pool entries in first use order */
	len = 0;
	for (i = 0; i < nrows; i++) {
		if (!rd32(&t.ofst, ofs_off + 4 + 8 * i + 4, &dof) ||
		    !rd32(&t.cdot, dof, &n)) {
			ret = -EINVAL;
			goto out;
		}

		for (j = 0; j < n; j++) {
			if (!rd32(&t.cdot, dof + 4 + 4 * j, &p) ||
			    !rd32(&t.pool, p, &k) || t.pool.size - p - 4 < k) {
				ret = -EINVAL;
				goto out;
			}
			if (set_find(&pool, p) >= 0)
				continue;
			ret = set_add(&pool, p, len);
			if (ret < 0)
				goto out;
			len += 4 + ALIGN(k, 4);
		}
	}

	/* Calibration data offset tables: offsets into the data pool */
	sect_start = o->len;
	ret = out_u32(o, 0);
	if (ret)
		goto out;

	for (i = 0; i < nrows; i++) {
		rd32(&t.ofst, ofs_off + 4 + 8 * i + 4, &dof);
		rd32(&t.cdot, dof, &n);

		idx = set_find(&cdots, dof);
		if (idx < 0) {
			idx = set_add(&cdots, dof, o->len - sect_start - 4);
			ret = idx < 0 ? idx : out_u32(o, n);
			if (ret)
				goto out;
			for (j = 0; j < n; j++) {
				rd32(&t.cdot, dof + 4 + 4 * j, &p);
				ret = out_u32(o, pool.pos[set_find(&pool, p)]);
				if (ret)
					goto out;
			}
		}
		out_set_u32(o, lut_start + 4 * (i * (ncols + 2) + ncols + 1),
			    cdots.pos[idx]);
	}
	out_set_u32(o, sect_start, o->len - sect_start - 4);

	/* Data pool */
	ret = out_u32(o, len);
	for (i = 0; !ret && i < pool.count; i++) {
		rd32(&t.pool, pool.val[i], &k);
		ret = out_u32(o, ALIGN(k, 4));
		ret = ret ?: out_put(o, t.pool.data + pool.val[i] + 4, k);
	}

out:
	set_free(&cdfts);
	set_free(&cdots);
	set_free(&pool);
	return ret;
}

/*
 * Device config: { u32 module_id, u32 param_id, u32 size, u8 data[size] }
 * entries for the device pair, followed by the tx and rx device ids.
 */
static int build_dev_cfg(const struct firmware *fw, u32 tx_id, u32 rx_id,
			 struct out_buf *o)
{
	struct acdb_sect lut, cdft, cdot, pool;
	u32 key[2] = { tx_id, rx_id }, row[4], n, n2, mid, pid, p, len, i;
	int ret;

	ret = acdb_sect(fw, "VDPILUT0", &lut);
	ret = ret ?: acdb_sect(fw, "VDPICDFT", &cdft);
	ret = ret ?: acdb_sect(fw, "VDPICDOT", &cdot);
	ret = ret ?: acdb_sect(fw, "DATAPOOL", &pool);
	ret = ret ?: acdb_lut_find(&lut, key, 2, 2, row);
	if (ret)
		return ret;

	if (!rd32(&cdft, row[2], &n) || !rd32(&cdot, row[3], &n2) || n != n2)
		return -EINVAL;

	for (i = 0; i < n; i++) {
		if (!rd32(&cdft, row[2] + 4 + 8 * i, &mid) ||
		    !rd32(&cdft, row[2] + 8 + 8 * i, &pid) ||
		    !rd32(&cdot, row[3] + 4 + 4 * i, &p) ||
		    !rd32(&pool, p, &len) || pool.size - p - 4 < len ||
		    len > U16_MAX - 3)
			return -EINVAL;

		ret = out_u32(o, mid);
		ret = ret ?: out_u32(o, pid);
		ret = ret ?: out_u32(o, ALIGN(len, 4));
		ret = ret ?: out_put(o, pool.data + p + 4, len);
		if (ret)
			return ret;
	}

	ret = out_u32(o, CVD_MID_DEV_INFO);
	ret = ret ?: out_u32(o, CVD_PID_TX_DEV_ID);
	ret = ret ?: out_u32(o, 4);
	ret = ret ?: out_u32(o, tx_id);
	ret = ret ?: out_u32(o, CVD_MID_DEV_INFO);
	ret = ret ?: out_u32(o, CVD_PID_RX_DEV_ID);
	ret = ret ?: out_u32(o, 4);
	return ret ?: out_u32(o, rx_id);
}

static int acdb_dev_prop(const struct firmware *fw, u32 dev_id, u32 prop,
			 u32 *val)
{
	struct acdb_sect lut, pool;
	u32 n, d, pr, p, len, i;
	int ret;

	ret = acdb_sect(fw, "DPROPLUT", &lut);
	ret = ret ?: acdb_sect(fw, "DATAPOOL", &pool);
	if (ret)
		return ret;
	if (!rd32(&lut, 0, &n))
		return -EINVAL;

	for (i = 0; i < n; i++) {
		if (!rd32(&lut, 4 + 12 * i, &d) ||
		    !rd32(&lut, 8 + 12 * i, &pr) ||
		    !rd32(&lut, 12 + 12 * i, &p))
			return -EINVAL;
		if (d != dev_id || pr != prop)
			continue;
		if (!rd32(&pool, p, &len) || len < 4 || !rd32(&pool, p + 4, val))
			return -EINVAL;
		return 0;
	}

	return -ENOENT;
}

static int out_table(struct out_buf *o, struct q6voice_cal_table *t,
		     int (*build)(struct out_buf *o, void *arg), void *arg)
{
	u32 start = ALIGN(o->len, SZ_4K);
	int ret;

	if (start > o->max)
		return -ENOSPC;
	memset(o->data + o->len, 0, start - o->len);
	o->len = start;

	ret = build(o, arg);
	if (ret) {
		o->len = start;
		t->offset = t->size = 0;
		return ret;
	}

	t->offset = start;
	t->size = o->len - start;
	return 0;
}

struct build_args {
	const struct firmware *fw;
	u32 tx_id, rx_id, afe_rate;
};

static int build_dev_cfg_cb(struct out_buf *o, void *arg)
{
	struct build_args *a = arg;

	return build_dev_cfg(a->fw, a->tx_id, a->rx_id, o);
}

static int build_stat_cb(struct out_buf *o, void *arg)
{
	struct build_args *a = arg;
	u32 key[4] = { a->tx_id, a->rx_id, a->afe_rate, a->afe_rate };
	int ret;

	ret = build_vocproc_table(a->fw, "VPST", key, 4, 4, 7, o);
	if (ret == -ENOENT)	/* no exact AFE rate match, take any */
		ret = build_vocproc_table(a->fw, "VPST", key, 4, 2, 7, o);
	return ret;
}

static int build_dyn_cb(struct out_buf *o, void *arg)
{
	struct build_args *a = arg;
	u32 key[3] = { a->tx_id, a->rx_id, CVD_FEATURE_SET_DEFAULT };

	return build_vocproc_table(a->fw, "VPDY", key, 3, 3, 8, o);
}

static bool acdb_has_pair(const struct firmware *fw, u32 tx_id, u32 rx_id)
{
	u32 key[2] = { tx_id, rx_id }, row[6];
	struct acdb_sect lut;

	return !acdb_sect(fw, "VPSTLUT0", &lut) &&
	       !acdb_lut_find(&lut, key, 4, 2, row);
}

int q6voice_cal_build(struct device *dev, const char * const *fw_names,
		      int num_fw, u32 tx_id, u32 rx_id, u32 afe_rate,
		      struct q6voice_cal *cal)
{
	const struct firmware **fws;
	struct build_args args = {
		.tx_id = tx_id, .rx_id = rx_id, .afe_rate = afe_rate,
	};
	struct out_buf o = {};
	int i, ret;

	memset(cal, 0, sizeof(*cal));

	fws = kcalloc(num_fw, sizeof(*fws), GFP_KERNEL);
	if (!fws)
		return -ENOMEM;

	for (i = 0; i < num_fw; i++) {
		ret = request_firmware(&fws[i], fw_names[i], dev);
		if (ret) {
			dev_warn(dev, "failed to load %s: %d\n", fw_names[i], ret);
			continue;
		}

		if (!args.fw && acdb_has_pair(fws[i], tx_id, rx_id))
			args.fw = fws[i];
		if (!cal->tx_topo)
			acdb_dev_prop(fws[i], tx_id, ACDB_DEV_PROP_VOC_TOPO,
				      &cal->tx_topo);
		if (!cal->rx_topo)
			acdb_dev_prop(fws[i], rx_id, ACDB_DEV_PROP_VOC_TOPO,
				      &cal->rx_topo);
	}

	if (!args.fw) {
		dev_err(dev, "no voice calibration for devices %u/%u\n",
			tx_id, rx_id);
		ret = -ENOENT;
		goto out;
	}

	/* Each table is at most as large as the whole file plus padding */
	o.max = Q6VOICE_CAL_DATA_OFFSET + 3 * (SZ_4K + 2 * args.fw->size);
	o.data = kvzalloc(o.max, GFP_KERNEL);
	if (!o.data) {
		ret = -ENOMEM;
		goto out;
	}
	o.len = Q6VOICE_CAL_DATA_OFFSET;

	ret = out_table(&o, &cal->dev_cfg, build_dev_cfg_cb, &args);
	if (ret)
		dev_warn(dev, "no device config for %u/%u: %d\n", tx_id, rx_id, ret);
	ret = out_table(&o, &cal->stat, build_stat_cb, &args);
	if (ret)
		dev_warn(dev, "no static cal for %u/%u: %d\n", tx_id, rx_id, ret);
	ret = out_table(&o, &cal->dyn, build_dyn_cb, &args);
	if (ret)
		dev_warn(dev, "no dynamic cal for %u/%u: %d\n", tx_id, rx_id, ret);

	if (!cal->stat.size && !cal->dyn.size) {
		ret = -ENOENT;
		goto out_free;
	}

	cal->size = ALIGN(o.len, SZ_4K);
	cal->cpu = dma_alloc_coherent(dev, cal->size, &cal->dma, GFP_KERNEL);
	if (!cal->cpu) {
		ret = -ENOMEM;
		goto out_free;
	}
	memcpy(cal->cpu, o.data, o.len);
	memset(cal->cpu + o.len, 0, cal->size - o.len);

	dev_info(dev, "voice cal %u/%u: topology %#x/%#x, cfg %u, static %u, dynamic %u bytes\n",
		 tx_id, rx_id, cal->tx_topo, cal->rx_topo, cal->dev_cfg.size,
		 cal->stat.size, cal->dyn.size);
	ret = 0;

out_free:
	kvfree(o.data);
out:
	for (i = 0; i < num_fw; i++)
		release_firmware(fws[i]);
	kfree(fws);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_cal_build);

void q6voice_cal_free(struct device *dev, struct q6voice_cal *cal)
{
	if (cal->cpu)
		dma_free_coherent(dev, cal->size, cal->cpu, cal->dma);
	memset(cal, 0, sizeof(*cal));
}
EXPORT_SYMBOL_GPL(q6voice_cal_free);

MODULE_DESCRIPTION("Q6Voice calibration from vendor ACDB files");
MODULE_LICENSE("GPL");
