// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S5K5E8 image sensor driver
 *
 * Register settings and power sequence taken from the Xiaomi vendor
 * camera module data for the Poco F1 rear depth camera.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define S5K5E8_LINK_FREQ_418MHZ		(418 * HZ_PER_MHZ)
#define S5K5E8_MCLK_FREQ		(24 * HZ_PER_MHZ)
#define S5K5E8_PIXEL_RATE		(168 * HZ_PER_MHZ)
#define S5K5E8_DATA_LANES		2

#define S5K5E8_REG_CHIP_ID		CCI_REG16(0x0000)
#define S5K5E8_CHIP_ID			0x5e80

#define S5K5E8_REG_CTRL_MODE		CCI_REG8(0x0100)

#define S5K5E8_REG_EXPOSURE		CCI_REG16(0x0202)
#define S5K5E8_EXPOSURE_MIN		4
#define S5K5E8_EXPOSURE_STEP		1
#define S5K5E8_EXPOSURE_MARGIN		4

/* Gain code 32 is 1x, 512 is 16x */
#define S5K5E8_REG_AGAIN		CCI_REG16(0x0204)
#define S5K5E8_AGAIN_MIN		32
#define S5K5E8_AGAIN_MAX		512
#define S5K5E8_AGAIN_STEP		1
#define S5K5E8_AGAIN_DEFAULT		32

#define S5K5E8_REG_VTS			CCI_REG16(0x0340)
#define S5K5E8_VTS_MAX			0xffff

#define S5K5E8_REG_TEST_PATTERN		CCI_REG16(0x0600)

#define S5K5E8_NATIVE_WIDTH		2600
#define S5K5E8_NATIVE_HEIGHT		1952

#define S5K5E8_DEFAULT_WIDTH		2592
#define S5K5E8_DEFAULT_HEIGHT		1944

#define to_s5k5e8(_sd)			container_of(_sd, struct s5k5e8, sd)

static const s64 s5k5e8_link_freq_menu[] = {
	S5K5E8_LINK_FREQ_418MHZ,
};

struct s5k5e8_reg_list {
	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
};

struct s5k5e8_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts;
	u32 exposure;
	unsigned int link_freq_index;
	struct v4l2_rect crop;
	const struct s5k5e8_reg_list reg_list;
};

static const char * const s5k5e8_test_pattern_menu[] = {
	"Disabled",
	"Solid colour",
	"Colour bars",
	"Fade to grey colour bars",
	"PN9",
};

/* In power-up order */
static const char * const s5k5e8_supply_names[] = {
	"vdda",
	"vddd",
	"vddio",
};

#define S5K5E8_NUM_SUPPLIES	ARRAY_SIZE(s5k5e8_supply_names)

struct s5k5e8 {
	struct device *dev;
	struct regmap *regmap;
	struct clk *mclk;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[S5K5E8_NUM_SUPPLIES];

	struct v4l2_subdev sd;
	struct media_pad pad;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;

	const struct s5k5e8_mode *mode;
	unsigned long link_freq_bitmap;
};

static const struct cci_reg_sequence s5k5e8_init_setting[] = {
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x3201), 0x18 },
	{ CCI_REG8(0x3906), 0x7e },
	{ CCI_REG8(0x3c01), 0x0f },
	{ CCI_REG8(0x3c14), 0x00 },
	{ CCI_REG8(0x3235), 0x08 },
	{ CCI_REG8(0x3063), 0x2e },
	{ CCI_REG8(0x307a), 0x10 },
	{ CCI_REG8(0x307b), 0x0e },
	{ CCI_REG8(0x3079), 0x20 },
	{ CCI_REG8(0x3070), 0x05 },
	{ CCI_REG8(0x3067), 0x06 },
	{ CCI_REG8(0x3071), 0x62 },
	{ CCI_REG8(0x3203), 0x43 },
	{ CCI_REG8(0x3205), 0x43 },
	{ CCI_REG8(0x320b), 0x42 },
	{ CCI_REG8(0x3007), 0x00 },
	{ CCI_REG8(0x3008), 0x14 },
	{ CCI_REG8(0x3020), 0x58 },
	{ CCI_REG8(0x300d), 0x34 },
	{ CCI_REG8(0x300e), 0x17 },
	{ CCI_REG8(0x3021), 0x02 },
	{ CCI_REG8(0x3010), 0x59 },
	{ CCI_REG8(0x3002), 0x01 },
	{ CCI_REG8(0x3005), 0x01 },
	{ CCI_REG8(0x3008), 0x04 },
	{ CCI_REG8(0x300f), 0x70 },
	{ CCI_REG8(0x3010), 0x69 },
	{ CCI_REG8(0x3017), 0x10 },
	{ CCI_REG8(0x3019), 0x19 },
	{ CCI_REG8(0x300c), 0x62 },
	{ CCI_REG8(0x3064), 0x10 },
	{ CCI_REG8(0x3c08), 0x0e },
	{ CCI_REG8(0x3c09), 0x10 },
	{ CCI_REG8(0x3c31), 0x0d },
	{ CCI_REG8(0x3c32), 0xac },
	{ CCI_REG8(0x3929), 0x07 },
	{ CCI_REG8(0x3c02), 0x0f },
};

static const struct cci_reg_sequence s5k5e8_2592x1944_mode[] = {
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x0136), 0x18 },
	{ CCI_REG8(0x0137), 0x00 },
	{ CCI_REG8(0x0305), 0x06 },
	{ CCI_REG8(0x0306), 0x18 },
	{ CCI_REG8(0x0307), 0xa8 },
	{ CCI_REG8(0x0308), 0x34 },
	{ CCI_REG8(0x0309), 0x42 },
	{ CCI_REG8(0x3c1f), 0x00 },
	{ CCI_REG8(0x3c17), 0x00 },
	{ CCI_REG8(0x3c0b), 0x04 },
	{ CCI_REG8(0x3c1c), 0x47 },
	{ CCI_REG8(0x3c1d), 0x15 },
	{ CCI_REG8(0x3c14), 0x04 },
	{ CCI_REG8(0x3c16), 0x00 },
	{ CCI_REG8(0x0820), 0x03 },
	{ CCI_REG8(0x0821), 0x44 },
	{ CCI_REG8(0x0114), 0x01 },
	{ CCI_REG8(0x0344), 0x00 },
	{ CCI_REG8(0x0345), 0x08 },
	{ CCI_REG8(0x0346), 0x00 },
	{ CCI_REG8(0x0347), 0x08 },
	{ CCI_REG8(0x0348), 0x0a },
	{ CCI_REG8(0x0349), 0x27 },
	{ CCI_REG8(0x034a), 0x07 },
	{ CCI_REG8(0x034b), 0x9f },
	{ CCI_REG8(0x034c), 0x0a },
	{ CCI_REG8(0x034d), 0x20 },
	{ CCI_REG8(0x034e), 0x07 },
	{ CCI_REG8(0x034f), 0x98 },
	{ CCI_REG8(0x0900), 0x00 },
	{ CCI_REG8(0x0901), 0x00 },
	{ CCI_REG8(0x0381), 0x01 },
	{ CCI_REG8(0x0383), 0x01 },
	{ CCI_REG8(0x0385), 0x01 },
	{ CCI_REG8(0x0387), 0x01 },
	{ CCI_REG8(0x0340), 0x07 },
	{ CCI_REG8(0x0341), 0xb0 },
	{ CCI_REG8(0x0342), 0x0b },
	{ CCI_REG8(0x0343), 0x28 },
	{ CCI_REG8(0x0200), 0x00 },
	{ CCI_REG8(0x0201), 0x00 },
	{ CCI_REG8(0x0202), 0x03 },
	{ CCI_REG8(0x0203), 0xde },
	{ CCI_REG8(0x3303), 0x02 },
	{ CCI_REG8(0x3400), 0x01 },
	{ CCI_REG8(0x323b), 0x02 },
	{ CCI_REG8(0x3301), 0x00 },
	{ CCI_REG8(0x3321), 0x04 },
	{ CCI_REG8(0x3306), 0x00 },
	{ CCI_REG8(0x3307), 0x08 },
	{ CCI_REG8(0x3308), 0x0a },
	{ CCI_REG8(0x3309), 0x27 },
	{ CCI_REG8(0x330a), 0x01 },
	{ CCI_REG8(0x330b), 0x01 },
	{ CCI_REG8(0x330e), 0x00 },
	{ CCI_REG8(0x330f), 0x08 },
	{ CCI_REG8(0x3310), 0x07 },
	{ CCI_REG8(0x3311), 0x9f },
	{ CCI_REG8(0x3312), 0x01 },
	{ CCI_REG8(0x3313), 0x01 },
};

static const struct cci_reg_sequence s5k5e8_stream_on[] = {
	{ CCI_REG8(0x3c16), 0x00 },
	{ CCI_REG8(0x3c0d), 0x04 },
	{ CCI_REG8(0x0100), 0x01 },
	{ CCI_REG8(0x3c0d), 0x00 },
};

static const struct s5k5e8_mode s5k5e8_supported_modes[] = {
	{
		.width = 2592,
		.height = 1944,
		.hts = 2856,
		.vts = 1968,
		.exposure = 990,
		.link_freq_index = 0,
		.crop = {
			.left = 8,
			.top = 8,
			.width = 2592,
			.height = 1944,
		},
		.reg_list = {
			.regs = s5k5e8_2592x1944_mode,
			.num_regs = ARRAY_SIZE(s5k5e8_2592x1944_mode),
		},
	},
};

static int s5k5e8_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k5e8 *s5k5e8 = container_of(ctrl->handler, struct s5k5e8,
					     ctrl_handler);
	const struct s5k5e8_mode *mode = s5k5e8->mode;
	s64 exposure_max;
	int ret;

	if (ctrl->id == V4L2_CID_VBLANK) {
		exposure_max = mode->height + ctrl->val - S5K5E8_EXPOSURE_MARGIN;
		__v4l2_ctrl_modify_range(s5k5e8->exposure,
					 s5k5e8->exposure->minimum,
					 exposure_max,
					 s5k5e8->exposure->step,
					 s5k5e8->exposure->default_value);
	}

	if (!pm_runtime_get_if_active(s5k5e8->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(s5k5e8->regmap, S5K5E8_REG_AGAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(s5k5e8->regmap, S5K5E8_REG_EXPOSURE,
				ctrl->val, NULL);
		break;
	case V4L2_CID_VBLANK:
		ret = cci_write(s5k5e8->regmap, S5K5E8_REG_VTS,
				ctrl->val + mode->height, NULL);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = cci_write(s5k5e8->regmap, S5K5E8_REG_TEST_PATTERN,
				ctrl->val, NULL);
		break;
	default:
		ret = 0;
		break;
	}

	pm_runtime_put(s5k5e8->dev);

	return ret;
}

static const struct v4l2_ctrl_ops s5k5e8_ctrl_ops = {
	.s_ctrl = s5k5e8_set_ctrl,
};

static int s5k5e8_init_controls(struct s5k5e8 *s5k5e8)
{
	struct v4l2_ctrl_handler *ctrl_hdlr = &s5k5e8->ctrl_handler;
	const struct s5k5e8_mode *mode = s5k5e8->mode;
	struct v4l2_fwnode_device_properties props;
	s64 hblank, vblank, exposure_max;
	int ret;

	v4l2_ctrl_handler_init(ctrl_hdlr, 9);

	s5k5e8->link_freq =
		v4l2_ctrl_new_int_menu(ctrl_hdlr, &s5k5e8_ctrl_ops,
				       V4L2_CID_LINK_FREQ,
				       ARRAY_SIZE(s5k5e8_link_freq_menu) - 1,
				       mode->link_freq_index,
				       s5k5e8_link_freq_menu);
	if (s5k5e8->link_freq)
		s5k5e8->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s5k5e8->pixel_rate = v4l2_ctrl_new_std(ctrl_hdlr, &s5k5e8_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       S5K5E8_PIXEL_RATE,
					       S5K5E8_PIXEL_RATE, 1,
					       S5K5E8_PIXEL_RATE);

	hblank = mode->hts - mode->width;
	s5k5e8->hblank = v4l2_ctrl_new_std(ctrl_hdlr, &s5k5e8_ctrl_ops,
					   V4L2_CID_HBLANK, hblank,
					   hblank, 1, hblank);
	if (s5k5e8->hblank)
		s5k5e8->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank = mode->vts - mode->height;
	s5k5e8->vblank = v4l2_ctrl_new_std(ctrl_hdlr, &s5k5e8_ctrl_ops,
					   V4L2_CID_VBLANK, vblank,
					   S5K5E8_VTS_MAX - mode->height, 1,
					   vblank);

	v4l2_ctrl_new_std(ctrl_hdlr, &s5k5e8_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  S5K5E8_AGAIN_MIN, S5K5E8_AGAIN_MAX,
			  S5K5E8_AGAIN_STEP, S5K5E8_AGAIN_DEFAULT);

	exposure_max = mode->vts - S5K5E8_EXPOSURE_MARGIN;
	s5k5e8->exposure = v4l2_ctrl_new_std(ctrl_hdlr, &s5k5e8_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     S5K5E8_EXPOSURE_MIN,
					     exposure_max,
					     S5K5E8_EXPOSURE_STEP,
					     mode->exposure);

	v4l2_ctrl_new_std_menu_items(ctrl_hdlr, &s5k5e8_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(s5k5e8_test_pattern_menu) - 1,
				     0, 0, s5k5e8_test_pattern_menu);

	ret = v4l2_fwnode_device_parse(s5k5e8->dev, &props);
	if (ret)
		goto error_free_hdlr;

	ret = v4l2_ctrl_new_fwnode_properties(ctrl_hdlr, &s5k5e8_ctrl_ops,
					      &props);
	if (ret)
		goto error_free_hdlr;

	if (ctrl_hdlr->error) {
		ret = ctrl_hdlr->error;
		goto error_free_hdlr;
	}

	s5k5e8->sd.ctrl_handler = ctrl_hdlr;

	return 0;

error_free_hdlr:
	v4l2_ctrl_handler_free(ctrl_hdlr);

	return ret;
}

static int s5k5e8_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	const struct s5k5e8_reg_list *reg_list = &s5k5e8->mode->reg_list;
	int ret;

	ret = pm_runtime_resume_and_get(s5k5e8->dev);
	if (ret)
		return ret;

	cci_multi_reg_write(s5k5e8->regmap, s5k5e8_init_setting,
			    ARRAY_SIZE(s5k5e8_init_setting), &ret);
	cci_multi_reg_write(s5k5e8->regmap, reg_list->regs,
			    reg_list->num_regs, &ret);
	if (ret)
		goto error;

	ret = __v4l2_ctrl_handler_setup(s5k5e8->sd.ctrl_handler);
	if (ret)
		goto error;

	ret = cci_multi_reg_write(s5k5e8->regmap, s5k5e8_stream_on,
				  ARRAY_SIZE(s5k5e8_stream_on), NULL);
	if (ret)
		goto error;

	return 0;

error:
	dev_err(s5k5e8->dev, "failed to start streaming: %d\n", ret);
	pm_runtime_put_autosuspend(s5k5e8->dev);

	return ret;
}

static int s5k5e8_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	int ret;

	ret = cci_write(s5k5e8->regmap, S5K5E8_REG_CTRL_MODE, 0, NULL);
	if (ret)
		dev_err(s5k5e8->dev, "failed to stop streaming: %d\n", ret);

	pm_runtime_put_autosuspend(s5k5e8->dev);

	return ret;
}

static void s5k5e8_update_pad_format(const struct s5k5e8_mode *mode,
				     struct v4l2_mbus_framefmt *fmt)
{
	fmt->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static bool s5k5e8_filter_by_link_freq(const void *array, size_t index,
				       const void *context)
{
	const struct s5k5e8_mode *mode = array;
	const struct s5k5e8 *s5k5e8 = context;

	return s5k5e8->link_freq_bitmap & BIT(mode->link_freq_index);
}

static int s5k5e8_set_pad_format(struct v4l2_subdev *sd,
				 const struct v4l2_subdev_client_info *ci,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_format *fmt)
{
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	s64 hblank, vblank, exposure_max;
	const struct s5k5e8_mode *mode;

	mode = v4l2_find_nearest_size_conditional(s5k5e8_supported_modes,
						  ARRAY_SIZE(s5k5e8_supported_modes),
						  width, height,
						  fmt->format.width,
						  fmt->format.height,
						  s5k5e8_filter_by_link_freq,
						  s5k5e8);

	s5k5e8_update_pad_format(mode, &fmt->format);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY || s5k5e8->mode == mode)
		goto set_format;

	s5k5e8->mode = mode;

	__v4l2_ctrl_s_ctrl(s5k5e8->link_freq, mode->link_freq_index);

	hblank = mode->hts - mode->width;
	__v4l2_ctrl_modify_range(s5k5e8->hblank, hblank, hblank, 1, hblank);

	vblank = mode->vts - mode->height;
	__v4l2_ctrl_modify_range(s5k5e8->vblank, vblank,
				 S5K5E8_VTS_MAX - mode->height, 1, vblank);
	__v4l2_ctrl_s_ctrl(s5k5e8->vblank, vblank);

	exposure_max = mode->vts - S5K5E8_EXPOSURE_MARGIN;
	__v4l2_ctrl_modify_range(s5k5e8->exposure, S5K5E8_EXPOSURE_MIN,
				 exposure_max, S5K5E8_EXPOSURE_STEP,
				 mode->exposure);
	__v4l2_ctrl_s_ctrl(s5k5e8->exposure, mode->exposure);

	if (s5k5e8->sd.ctrl_handler->error)
		return s5k5e8->sd.ctrl_handler->error;

set_format:
	*v4l2_subdev_state_get_format(state, 0) = fmt->format;

	return 0;
}

static int s5k5e8_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SGRBG10_1X10;

	return 0;
}

static int s5k5e8_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	unsigned int i, index = fse->index;

	if (fse->code != MEDIA_BUS_FMT_SGRBG10_1X10)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(s5k5e8_supported_modes); i++) {
		const struct s5k5e8_mode *mode = &s5k5e8_supported_modes[i];

		if (!(s5k5e8->link_freq_bitmap & BIT(mode->link_freq_index)))
			continue;

		if (index--)
			continue;

		fse->min_width = mode->width;
		fse->max_width = fse->min_width;
		fse->min_height = mode->height;
		fse->max_height = fse->min_height;

		return 0;
	}

	return -EINVAL;
}

static int s5k5e8_get_selection(struct v4l2_subdev *sd,
				const struct v4l2_subdev_client_info *ci,
				struct v4l2_subdev_state *sd_state,
				struct v4l2_subdev_selection *sel)
{
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	const struct s5k5e8_mode *mode = s5k5e8->mode;
	const struct v4l2_mbus_framefmt *fmt;

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		if (sel->which == V4L2_SUBDEV_FORMAT_TRY) {
			fmt = v4l2_subdev_state_get_format(sd_state, 0);
			mode = v4l2_find_nearest_size(s5k5e8_supported_modes,
						      ARRAY_SIZE(s5k5e8_supported_modes),
						      width, height,
						      fmt->width, fmt->height);
		}
		sel->r = mode->crop;
		return 0;
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = S5K5E8_NATIVE_WIDTH;
		sel->r.height = S5K5E8_NATIVE_HEIGHT;
		return 0;
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r.left = 8;
		sel->r.top = 8;
		sel->r.width = 2592;
		sel->r.height = 1944;
		return 0;
	default:
		return -EINVAL;
	}
}

static int s5k5e8_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
		.format = {
			.width = s5k5e8->mode->width,
			.height = s5k5e8->mode->height,
		},
	};

	return s5k5e8_set_pad_format(sd, NULL, state, &fmt);
}

static const struct v4l2_subdev_video_ops s5k5e8_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops s5k5e8_pad_ops = {
	.set_fmt = s5k5e8_set_pad_format,
	.get_fmt = v4l2_subdev_get_fmt,
	.get_selection = s5k5e8_get_selection,
	.enum_mbus_code = s5k5e8_enum_mbus_code,
	.enum_frame_size = s5k5e8_enum_frame_size,
	.enable_streams = s5k5e8_enable_streams,
	.disable_streams = s5k5e8_disable_streams,
};

static const struct v4l2_subdev_ops s5k5e8_subdev_ops = {
	.video = &s5k5e8_video_ops,
	.pad = &s5k5e8_pad_ops,
};

static const struct v4l2_subdev_internal_ops s5k5e8_internal_ops = {
	.init_state = s5k5e8_init_state,
};

static const struct media_entity_operations s5k5e8_subdev_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int s5k5e8_identify_sensor(struct s5k5e8 *s5k5e8)
{
	u64 val;
	int ret;

	ret = cci_read(s5k5e8->regmap, S5K5E8_REG_CHIP_ID, &val, NULL);
	if (ret)
		return dev_err_probe(s5k5e8->dev, ret,
				     "failed to read chip id\n");

	if (val != S5K5E8_CHIP_ID)
		return dev_err_probe(s5k5e8->dev, -ENODEV,
				     "chip id mismatch: %x != %llx\n",
				     S5K5E8_CHIP_ID, val);

	return 0;
}

static int s5k5e8_check_hwcfg(struct s5k5e8 *s5k5e8)
{
	struct fwnode_handle *fwnode = dev_fwnode(s5k5e8->dev), *ep;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	int ret;

	if (!fwnode)
		return -ENODEV;

	ep = fwnode_graph_get_next_endpoint(fwnode, NULL);
	if (!ep)
		return -EINVAL;

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return ret;

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != S5K5E8_DATA_LANES) {
		dev_err(s5k5e8->dev, "invalid number of data lanes: %u\n",
			bus_cfg.bus.mipi_csi2.num_data_lanes);
		ret = -EINVAL;
		goto endpoint_free;
	}

	ret = v4l2_link_freq_to_bitmap(s5k5e8->dev, bus_cfg.link_frequencies,
				       bus_cfg.nr_of_link_frequencies,
				       s5k5e8_link_freq_menu,
				       ARRAY_SIZE(s5k5e8_link_freq_menu),
				       &s5k5e8->link_freq_bitmap);

endpoint_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);

	return ret;
}

static int s5k5e8_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	int i, ret;

	/* vendor sequence: VANA, VDIG, VIO 1 ms apart, reset, then MCLK */
	for (i = 0; i < S5K5E8_NUM_SUPPLIES; i++) {
		ret = regulator_enable(s5k5e8->supplies[i].consumer);
		if (ret)
			goto disable_regulators;
		usleep_range(USEC_PER_MSEC, 2 * USEC_PER_MSEC);
	}

	gpiod_set_value_cansleep(s5k5e8->reset_gpio, 0);
	usleep_range(12 * USEC_PER_MSEC, 13 * USEC_PER_MSEC);

	ret = clk_prepare_enable(s5k5e8->mclk);
	if (ret)
		goto assert_reset;

	usleep_range(10 * USEC_PER_MSEC, 11 * USEC_PER_MSEC);

	return 0;

assert_reset:
	gpiod_set_value_cansleep(s5k5e8->reset_gpio, 1);
disable_regulators:
	while (--i >= 0)
		regulator_disable(s5k5e8->supplies[i].consumer);

	return ret;
}

static int s5k5e8_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);
	int i;

	clk_disable_unprepare(s5k5e8->mclk);
	usleep_range(USEC_PER_MSEC, 2 * USEC_PER_MSEC);

	gpiod_set_value_cansleep(s5k5e8->reset_gpio, 1);
	usleep_range(USEC_PER_MSEC, 2 * USEC_PER_MSEC);

	for (i = S5K5E8_NUM_SUPPLIES - 1; i >= 0; i--)
		regulator_disable(s5k5e8->supplies[i].consumer);

	return 0;
}

static int s5k5e8_probe(struct i2c_client *client)
{
	struct s5k5e8 *s5k5e8;
	unsigned long freq;
	unsigned int i;
	int ret;

	s5k5e8 = devm_kzalloc(&client->dev, sizeof(*s5k5e8), GFP_KERNEL);
	if (!s5k5e8)
		return -ENOMEM;

	s5k5e8->dev = &client->dev;
	v4l2_i2c_subdev_init(&s5k5e8->sd, client, &s5k5e8_subdev_ops);

	s5k5e8->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(s5k5e8->regmap))
		return dev_err_probe(s5k5e8->dev, PTR_ERR(s5k5e8->regmap),
				     "failed to init CCI\n");

	s5k5e8->mclk = devm_v4l2_sensor_clk_get(s5k5e8->dev, NULL);
	if (IS_ERR(s5k5e8->mclk))
		return dev_err_probe(s5k5e8->dev, PTR_ERR(s5k5e8->mclk),
				     "failed to get MCLK clock\n");

	freq = clk_get_rate(s5k5e8->mclk);
	if (freq != S5K5E8_MCLK_FREQ)
		return dev_err_probe(s5k5e8->dev, -EINVAL,
				     "MCLK clock frequency %lu is not supported\n",
				     freq);

	ret = s5k5e8_check_hwcfg(s5k5e8);
	if (ret)
		return dev_err_probe(s5k5e8->dev, ret,
				     "failed to check HW configuration\n");

	s5k5e8->reset_gpio = devm_gpiod_get_optional(s5k5e8->dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(s5k5e8->reset_gpio))
		return dev_err_probe(s5k5e8->dev, PTR_ERR(s5k5e8->reset_gpio),
				     "cannot get reset GPIO\n");

	for (i = 0; i < S5K5E8_NUM_SUPPLIES; i++)
		s5k5e8->supplies[i].supply = s5k5e8_supply_names[i];

	ret = devm_regulator_bulk_get(s5k5e8->dev, S5K5E8_NUM_SUPPLIES,
				      s5k5e8->supplies);
	if (ret)
		return dev_err_probe(s5k5e8->dev, ret,
				     "failed to get supply regulators\n");

	ret = s5k5e8_power_on(s5k5e8->dev);
	if (ret)
		return ret;

	ret = s5k5e8_identify_sensor(s5k5e8);
	if (ret)
		goto power_off;

	s5k5e8->mode =
		v4l2_find_nearest_size_conditional(s5k5e8_supported_modes,
						   ARRAY_SIZE(s5k5e8_supported_modes),
						   width, height,
						   S5K5E8_DEFAULT_WIDTH,
						   S5K5E8_DEFAULT_HEIGHT,
						   s5k5e8_filter_by_link_freq,
						   s5k5e8);

	ret = s5k5e8_init_controls(s5k5e8);
	if (ret) {
		dev_err_probe(s5k5e8->dev, ret, "failed to init controls\n");
		goto power_off;
	}

	s5k5e8->sd.state_lock = s5k5e8->ctrl_handler.lock;
	s5k5e8->sd.internal_ops = &s5k5e8_internal_ops;
	s5k5e8->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s5k5e8->sd.entity.ops = &s5k5e8_subdev_entity_ops;
	s5k5e8->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s5k5e8->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&s5k5e8->sd.entity, 1, &s5k5e8->pad);
	if (ret) {
		dev_err_probe(s5k5e8->dev, ret,
			      "failed to init media entity pads\n");
		goto v4l2_ctrl_handler_free;
	}

	ret = v4l2_subdev_init_finalize(&s5k5e8->sd);
	if (ret < 0) {
		dev_err_probe(s5k5e8->dev, ret,
			      "failed to finalize subdev init\n");
		goto media_entity_cleanup;
	}

	pm_runtime_set_active(s5k5e8->dev);
	pm_runtime_enable(s5k5e8->dev);

	ret = v4l2_async_register_subdev_sensor(&s5k5e8->sd);
	if (ret < 0) {
		dev_err_probe(s5k5e8->dev, ret,
			      "failed to register V4L2 subdev\n");
		goto subdev_cleanup;
	}

	pm_runtime_set_autosuspend_delay(s5k5e8->dev, 1000);
	pm_runtime_use_autosuspend(s5k5e8->dev);
	pm_runtime_idle(s5k5e8->dev);

	return 0;

subdev_cleanup:
	v4l2_subdev_cleanup(&s5k5e8->sd);
	pm_runtime_disable(s5k5e8->dev);
	pm_runtime_set_suspended(s5k5e8->dev);

media_entity_cleanup:
	media_entity_cleanup(&s5k5e8->sd.entity);

v4l2_ctrl_handler_free:
	v4l2_ctrl_handler_free(s5k5e8->sd.ctrl_handler);

power_off:
	s5k5e8_power_off(s5k5e8->dev);

	return ret;
}

static void s5k5e8_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k5e8 *s5k5e8 = to_s5k5e8(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
	pm_runtime_disable(s5k5e8->dev);

	if (!pm_runtime_status_suspended(s5k5e8->dev)) {
		s5k5e8_power_off(s5k5e8->dev);
		pm_runtime_set_suspended(s5k5e8->dev);
	}
}

static const struct dev_pm_ops s5k5e8_pm_ops = {
	RUNTIME_PM_OPS(s5k5e8_power_off, s5k5e8_power_on, NULL)
};

static const struct of_device_id s5k5e8_of_match[] = {
	{ .compatible = "samsung,s5k5e8" },
	{ }
};
MODULE_DEVICE_TABLE(of, s5k5e8_of_match);

static struct i2c_driver s5k5e8_i2c_driver = {
	.driver = {
		.name = "s5k5e8",
		.pm = pm_ptr(&s5k5e8_pm_ops),
		.of_match_table = s5k5e8_of_match,
	},
	.probe = s5k5e8_probe,
	.remove = s5k5e8_remove,
};

module_i2c_driver(s5k5e8_i2c_driver);

MODULE_DESCRIPTION("Samsung S5K5E8 image sensor driver");
MODULE_LICENSE("GPL");
