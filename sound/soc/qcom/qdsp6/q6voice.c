// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2020, Stephan Gerhold

#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include "q6afe.h"
#include "q6cvp.h"
#include "q6cvs.h"
#include "q6mvm.h"
#include "q6voice-cal.h"
#include "q6voice-common.h"

#define VSS_IVOCPROC_TOPOLOGY_ID_TX_SM_ECNS		0x00010F71
#define VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT		0x00010F77

#define Q6VOICE_AFE_RATE				48000
#define Q6VOICE_RX_VOL_STEP_DEFAULT			3
#define Q6VOICE_SID_MASK					0xf

struct q6voice_path_runtime {
	struct q6voice_session *sessions[Q6VOICE_SERVICE_COUNT];
	unsigned int started;
	/* The ports the vocproc was created with */
	int tx_port, rx_port;

	struct q6voice_cal cal;
	u32 cal_mem_handle;
	unsigned long cal_registered;	/* BIT(enum q6cvp_cal) */
};

struct q6voice_path {
	struct q6voice *v;

	enum q6voice_path_type type;
	int tx_port, rx_port;
	u32 tx_topo, rx_topo;
	u32 tx_acdb_id, rx_acdb_id;
	u32 rx_vol_step;
	/* Serialize access to voice path session */
	struct mutex lock;
	struct q6voice_path_runtime *runtime;
};

struct q6voice {
	struct device *dev;
	bool cvd_v2_3;
	const char **acdb_names;
	int num_acdb;
	/* SMMU stream of the DSP, part of every address it is given */
	u64 sid_bits;
	/* The DSP refused the ACDB topologies: don't ask it again */
	bool cal_unsupported;
	struct q6voice_path paths[Q6VOICE_PATH_COUNT];
};

static inline struct q6voice_session *session_create(enum q6voice_path_type type,
						     int tx_port, int rx_port,
						     u32 tx_topo, u32 rx_topo)
{
	return q6cvp_session_create(type, tx_port, rx_port, tx_topo, rx_topo);
}

/* @strict: fail if the topology commit fails (ACDB topologies) */
static struct q6voice_session *session_create_v3(enum q6voice_path_type type,
						 int tx_port, int rx_port,
						 u32 tx_topo, u32 rx_topo,
						 bool strict)
{
	struct q6voice_session *cvp;
	int ret;

	cvp = q6cvp_session_create_v3(type, tx_port, rx_port, tx_topo, rx_topo);
	if (IS_ERR(cvp))
		return cvp;

	q6cvp_send_channel_info(cvp, false);
	q6cvp_send_channel_info(cvp, true);

	q6cvp_send_media_format(cvp, rx_port, false);
	q6cvp_send_media_format(cvp, tx_port, true);

	ret = q6cvp_topology_commit(cvp);
	if (ret && strict) {
		q6voice_session_release(cvp);
		return ERR_PTR(ret);
	}

	return cvp;
}

static void q6voice_cal_release(struct q6voice_path *p)
{
	struct q6voice_path_runtime *rt = p->runtime;
	struct q6voice_session *mvm = rt->sessions[Q6VOICE_SERVICE_MVM];
	struct q6voice_session *cvp = rt->sessions[Q6VOICE_SERVICE_CVP];
	struct device *dev = p->v->dev;
	int cal;

	for (cal = Q6CVP_CAL_DYNAMIC; cal >= Q6CVP_CAL_DEV_CFG; cal--) {
		if (!(rt->cal_registered & BIT(cal)))
			continue;
		if (cvp && q6cvp_deregister_cal(cvp, cal))
			dev_warn(dev, "failed to deregister voice cal %d\n", cal);
	}
	rt->cal_registered = 0;

	if (rt->cal_mem_handle && mvm &&
	    q6mvm_unmap_memory(mvm, rt->cal_mem_handle))
		dev_warn(dev, "failed to unmap voice cal\n");
	rt->cal_mem_handle = 0;

	q6voice_cal_free(dev, &rt->cal);
}

/*
 * The DSP addresses memory behind the SMMU with the stream ID in the upper
 * 32 bits, as with the q6asm buffers.
 */
static u64 q6voice_cal_addr(struct q6voice_path *p, u32 offset)
{
	return (p->runtime->cal.dma + offset) | p->v->sid_bits;
}

/* Build the calibration of the selected ACDB devices and map it for the DSP */
static void q6voice_cal_prepare(struct q6voice_path *p)
{
	struct q6voice_path_runtime *rt = p->runtime;
	struct q6voice_session *mvm = rt->sessions[Q6VOICE_SERVICE_MVM];
	struct q6voice_cal *cal = &rt->cal;
	struct device *dev = p->v->dev;
	u32 *table;
	int ret;

	if (cal->cpu || !p->v->num_acdb || !p->tx_acdb_id || !p->rx_acdb_id ||
	    p->v->cal_unsupported)
		return;

	ret = q6voice_cal_build(dev, p->v->acdb_names, p->v->num_acdb,
				p->tx_acdb_id, p->rx_acdb_id, Q6VOICE_AFE_RATE,
				cal);
	if (ret)
		return;

	/* One memory block: everything after the table itself */
	table = cal->cpu;
	table[0] = 0;	/* no next table */
	table[1] = 0;
	table[2] = 0;
	table[3] = lower_32_bits(q6voice_cal_addr(p, Q6VOICE_CAL_DATA_OFFSET));
	table[4] = upper_32_bits(q6voice_cal_addr(p, Q6VOICE_CAL_DATA_OFFSET));
	table[5] = cal->size - Q6VOICE_CAL_DATA_OFFSET;

	ret = q6mvm_map_memory(mvm, q6voice_cal_addr(p, 0), 6 * sizeof(u32),
			       &rt->cal_mem_handle);
	if (ret || !rt->cal_mem_handle) {
		dev_err(dev, "failed to map voice cal: %d\n", ret);
		rt->cal_mem_handle = 0;
		q6voice_cal_free(dev, cal);
	}
}

static void q6voice_cal_register(struct q6voice_path *p)
{
	struct q6voice_path_runtime *rt = p->runtime;
	struct q6voice_session *cvp = rt->sessions[Q6VOICE_SERVICE_CVP];
	struct q6voice_cal *cal = &rt->cal;
	struct device *dev = p->v->dev;
	u32 h = rt->cal_mem_handle;
	int ret;

	if (!h)
		return;

	if (cal->dev_cfg.size && !(rt->cal_registered & BIT(Q6CVP_CAL_DEV_CFG))) {
		ret = q6cvp_register_dev_cfg(cvp, h,
					     q6voice_cal_addr(p, cal->dev_cfg.offset),
					     cal->dev_cfg.size);
		if (ret)
			dev_err(dev, "failed to register voice device config: %d\n", ret);
		else
			rt->cal_registered |= BIT(Q6CVP_CAL_DEV_CFG);
	}

	if (cal->stat.size && !(rt->cal_registered & BIT(Q6CVP_CAL_STATIC))) {
		ret = q6cvp_register_cal(cvp, false, h,
					 q6voice_cal_addr(p, cal->stat.offset),
					 cal->stat.size, q6voice_cal_stat_cols,
					 q6voice_cal_stat_cols_size);
		if (ret)
			dev_err(dev, "failed to register voice static cal: %d\n", ret);
		else
			rt->cal_registered |= BIT(Q6CVP_CAL_STATIC);
	}

	if (cal->dyn.size && !(rt->cal_registered & BIT(Q6CVP_CAL_DYNAMIC))) {
		ret = q6cvp_register_cal(cvp, true, h,
					 q6voice_cal_addr(p, cal->dyn.offset),
					 cal->dyn.size, q6voice_cal_dyn_cols,
					 q6voice_cal_dyn_cols_size);
		if (ret)
			dev_err(dev, "failed to register voice dynamic cal: %d\n", ret);
		else
			rt->cal_registered |= BIT(Q6CVP_CAL_DYNAMIC);
	}

	if (rt->cal_registered & BIT(Q6CVP_CAL_DYNAMIC)) {
		ret = q6cvp_set_rx_vol_step(cvp, p->rx_vol_step);
		if (ret)
			dev_warn(dev, "failed to set rx volume step: %d\n", ret);
	}
}

static int q6voice_path_start(struct q6voice_path *p)
{
	struct device *dev = p->v->dev;
	struct q6voice_session *mvm, *cvp;
	int ret;

	dev_dbg(dev, "start path %d\n", p->type);

	mvm = p->runtime->sessions[Q6VOICE_SERVICE_MVM];
	if (!mvm) {
		mvm = q6mvm_session_create(p->type);
		if (IS_ERR(mvm))
			return PTR_ERR(mvm);
		p->runtime->sessions[Q6VOICE_SERVICE_MVM] = mvm;
	}

	q6voice_cal_prepare(p);

	cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	if (!cvp) {
		struct q6voice_cal *cal = &p->runtime->cal;
		u32 tx_topo = cal->tx_topo ?: p->tx_topo;
		u32 rx_topo = cal->rx_topo ?: p->rx_topo;

		if (p->v->cvd_v2_3)
			cvp = session_create_v3(p->type,
						q6afe_get_port_id(p->tx_port),
						q6afe_get_port_id(p->rx_port),
						tx_topo, rx_topo,
						cal->tx_topo || cal->rx_topo);
		else
			cvp = session_create(p->type,
					     q6afe_get_port_id(p->tx_port),
					     q6afe_get_port_id(p->rx_port),
					     tx_topo, rx_topo);

		/*
		 * The ACDB topologies may be custom ones the DSP does not
		 * know (q6core could not register them): go without the
		 * calibration then.
		 */
		if (IS_ERR(cvp) && (cal->tx_topo || cal->rx_topo)) {
			dev_warn(dev, "vocproc with topologies %#x/%#x failed (%ld), using the defaults\n",
				 tx_topo, rx_topo, PTR_ERR(cvp));
			q6voice_cal_release(p);
			p->v->cal_unsupported = true;
			if (p->v->cvd_v2_3)
				cvp = session_create_v3(p->type,
							q6afe_get_port_id(p->tx_port),
							q6afe_get_port_id(p->rx_port),
							p->tx_topo, p->rx_topo, false);
			else
				cvp = session_create(p->type,
						     q6afe_get_port_id(p->tx_port),
						     q6afe_get_port_id(p->rx_port),
						     p->tx_topo, p->rx_topo);
		}

		if (IS_ERR(cvp))
			return PTR_ERR(cvp);
		p->runtime->sessions[Q6VOICE_SERVICE_CVP] = cvp;
		p->runtime->tx_port = p->tx_port;
		p->runtime->rx_port = p->rx_port;
	}

	q6voice_cal_register(p);

	ret = q6cvp_enable(cvp, true);
	if (ret) {
		dev_err(dev, "failed to enable cvp: %d\n", ret);
		goto cvp_err;
	}

	ret = q6mvm_attach(mvm, cvp, true);
	if (ret) {
		dev_err(dev, "failed to attach cvp to mvm: %d\n", ret);
		goto attach_err;
	}

	ret = q6mvm_start(mvm, true);
	if (ret) {
		dev_err(dev, "failed to start voice: %d\n", ret);
		goto start_err;
	}

	return ret;

start_err:
	q6mvm_start(mvm, false);
attach_err:
	q6mvm_attach(mvm, cvp, false);
cvp_err:
	q6cvp_enable(cvp, false);
	return ret;
}

int q6voice_start(struct q6voice *v, enum q6voice_path_type path, bool capture)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->runtime) {
		p->runtime = kzalloc_obj(*p->runtime, GFP_KERNEL);
		if (!p->runtime) {
			ret = -ENOMEM;
			goto out;
		}
	}

	if (p->runtime->started & BIT(capture)) {
		ret = -EALREADY;
		goto out;
	}

	p->runtime->started |= BIT(capture);

	/* FIXME: For now we only start if both RX/TX are active */
	if (p->runtime->started != 3)
		goto out;

	ret = q6voice_path_start(p);
	if (ret) {
		p->runtime->started &= ~BIT(capture);
		dev_err(v->dev, "failed to start path %d: %d\n", path, ret);
		goto out;
	}

out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_start);

static void q6voice_path_stop(struct q6voice_path *p)
{
	struct device *dev = p->v->dev;
	struct q6voice_session *mvm = p->runtime->sessions[Q6VOICE_SERVICE_MVM];
	struct q6voice_session *cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	int ret;

	dev_dbg(dev, "stop path %d\n", p->type);

	/* Nothing runs after a failed restart */
	if (!cvp) {
		q6voice_cal_release(p);
		return;
	}

	ret = q6mvm_start(mvm, false);
	if (ret)
		dev_err(dev, "failed to stop voice: %d\n", ret);

	ret = q6mvm_attach(mvm, cvp, false);
	if (ret)
		dev_err(dev, "failed to detach cvp from mvm: %d\n", ret);

	ret = q6cvp_enable(cvp, false);
	if (ret)
		dev_err(dev, "failed to disable cvp: %d\n", ret);

	q6voice_cal_release(p);
}

static void q6voice_path_destroy(struct q6voice_path *p)
{
	struct q6voice_path_runtime *runtime = p->runtime;
	enum q6voice_service_type svc;

	q6voice_cal_release(p);

	for (svc = 0; svc < Q6VOICE_SERVICE_COUNT; ++svc) {
		if (runtime->sessions[svc])
			q6voice_session_release(runtime->sessions[svc]);
	}

	p->runtime = NULL;
	kfree(runtime);
}

int q6voice_stop(struct q6voice *v, enum q6voice_path_type path, bool capture)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->runtime || !(p->runtime->started & BIT(capture)))
		goto out;

	if (p->runtime->started == 3)
		q6voice_path_stop(p);

	p->runtime->started &= ~BIT(capture);

	if (p->runtime->started == 0)
		q6voice_path_destroy(p);

out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_stop);

static void q6voice_free(void *data)
{
	struct q6voice *v = data;
	enum q6voice_path_type path;

	for (path = 0; path < Q6VOICE_PATH_COUNT; ++path) {
		struct q6voice_path *p = &v->paths[path];

		mutex_lock(&p->lock);
		if (p->runtime) {
			dev_warn(v->dev,
				 "q6voice_remove() called while path %d is active\n",
				 path);

			if (p->runtime->started == 3)
				q6voice_path_stop(p);
			q6voice_path_destroy(p);
		}
		mutex_unlock(&p->lock);
		mutex_destroy(&p->lock);
	}
}

struct q6voice *q6voice_create(struct device *dev, bool cvd_v2_3)
{
	struct q6voice *v;
	enum q6voice_path_type path;
	struct of_phandle_args args;
	u32 tx_acdb = 0, rx_acdb = 0;
	int ret;

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return ERR_PTR(-ENOMEM);

	v->dev = dev;
	v->cvd_v2_3 = cvd_v2_3;

	if (!of_parse_phandle_with_fixed_args(dev->of_node, "iommus", 1, 0, &args)) {
		v->sid_bits = (u64)(args.args[0] & Q6VOICE_SID_MASK) << 32;
		of_node_put(args.np);
	}

	/* Vendor ACDB files with the voice calibration, e.g. Handset_cal.acdb */
	ret = of_property_count_strings(dev->of_node, "qcom,acdb-voice-names");
	if (ret > 0) {
		v->acdb_names = devm_kcalloc(dev, ret, sizeof(*v->acdb_names),
					     GFP_KERNEL);
		if (!v->acdb_names)
			return ERR_PTR(-ENOMEM);
		v->num_acdb = of_property_read_string_array(dev->of_node,
							    "qcom,acdb-voice-names",
							    v->acdb_names, ret);
		if (v->num_acdb < 0)
			v->num_acdb = 0;
	}

	/* Default tx and rx ACDB device, changeable with the mixer controls */
	of_property_read_u32_index(dev->of_node, "qcom,acdb-voice-ids", 0, &tx_acdb);
	of_property_read_u32_index(dev->of_node, "qcom,acdb-voice-ids", 1, &rx_acdb);

	for (path = 0; path < Q6VOICE_PATH_COUNT; ++path) {
		struct q6voice_path *p = &v->paths[path];

		p->v = v;
		p->tx_acdb_id = tx_acdb;
		p->rx_acdb_id = rx_acdb;
		p->type = path;
		p->tx_topo = VSS_IVOCPROC_TOPOLOGY_ID_TX_SM_ECNS;
		p->rx_topo = VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT;
		p->rx_vol_step = Q6VOICE_RX_VOL_STEP_DEFAULT;
		mutex_init(&p->lock);
	}

	ret = devm_add_action(dev, q6voice_free, v);
	if (ret)
		return ERR_PTR(ret);

	return v;
}
EXPORT_SYMBOL_GPL(q6voice_create);

int q6voice_get_port(struct q6voice *v, enum q6voice_path_type path,
		     bool capture)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		return p->tx_port;
	else
		return p->rx_port;
}
EXPORT_SYMBOL_GPL(q6voice_get_port);

/*
 * A vocproc keeps the ports it was created with. To move a running call to
 * other ports, e.g. from the earpiece to a speaker on another interface, it
 * is replaced by a new one.
 */
static void q6voice_path_restart(struct q6voice_path *p)
{
	struct q6voice_path_runtime *rt = p->runtime;
	int ret;

	dev_dbg(p->v->dev, "restart path %d\n", p->type);

	q6voice_path_stop(p);
	q6voice_session_release(rt->sessions[Q6VOICE_SERVICE_CVP]);
	rt->sessions[Q6VOICE_SERVICE_CVP] = NULL;

	ret = q6voice_path_start(p);
	if (ret)
		dev_err(p->v->dev, "failed to restart path %d: %d\n",
			p->type, ret);
}

void q6voice_set_port(struct q6voice *v, enum q6voice_path_type path,
		      bool capture, int index)
{
	struct q6voice_path *p = &v->paths[path];
	struct q6voice_path_runtime *rt;

	mutex_lock(&p->lock);
	if (capture)
		p->tx_port = index;
	else
		p->rx_port = index;

	/*
	 * A route that is switched off leaves the running vocproc alone:
	 * the route that replaces it follows.
	 */
	rt = p->runtime;
	if (index && rt && rt->started == 3 && p->tx_port && p->rx_port &&
	    (rt->tx_port != p->tx_port || rt->rx_port != p->rx_port))
		q6voice_path_restart(p);
	mutex_unlock(&p->lock);
}
EXPORT_SYMBOL_GPL(q6voice_set_port);

u32 q6voice_get_topology(struct q6voice *v, enum q6voice_path_type path,
			 bool capture)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		return p->tx_topo;
	else
		return p->rx_topo;
}
EXPORT_SYMBOL_GPL(q6voice_get_topology);

void q6voice_set_topology(struct q6voice *v, enum q6voice_path_type path,
			  bool capture, u32 topo)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		p->tx_topo = topo;
	else
		p->rx_topo = topo;
}
EXPORT_SYMBOL_GPL(q6voice_set_topology);

u32 q6voice_get_acdb_id(struct q6voice *v, enum q6voice_path_type path,
			bool capture)
{
	struct q6voice_path *p = &v->paths[path];

	return capture ? p->tx_acdb_id : p->rx_acdb_id;
}
EXPORT_SYMBOL_GPL(q6voice_get_acdb_id);

/* Select the ACDB device whose calibration is used from the next call on */
void q6voice_set_acdb_id(struct q6voice *v, enum q6voice_path_type path,
			 bool capture, u32 id)
{
	struct q6voice_path *p = &v->paths[path];

	mutex_lock(&p->lock);
	if (capture)
		p->tx_acdb_id = id;
	else
		p->rx_acdb_id = id;
	mutex_unlock(&p->lock);
}
EXPORT_SYMBOL_GPL(q6voice_set_acdb_id);

u32 q6voice_get_rx_vol_step(struct q6voice *v, enum q6voice_path_type path)
{
	return v->paths[path].rx_vol_step;
}
EXPORT_SYMBOL_GPL(q6voice_get_rx_vol_step);

int q6voice_set_rx_vol_step(struct q6voice *v, enum q6voice_path_type path,
			    u32 step)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	p->rx_vol_step = step;
	if (p->runtime && p->runtime->started == 3 &&
	    (p->runtime->cal_registered & BIT(Q6CVP_CAL_DYNAMIC)))
		ret = q6cvp_set_rx_vol_step(p->runtime->sessions[Q6VOICE_SERVICE_CVP],
					    step);
	mutex_unlock(&p->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_set_rx_vol_step);

MODULE_AUTHOR("Stephan Gerhold <stephan@gerhold.net>");
MODULE_DESCRIPTION("Q6Voice driver");
MODULE_LICENSE("GPL");
