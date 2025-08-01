/*
 * imx568.c - imx568 sensor driver
 *
 * Copyright (c) 2022-2023, Leopard CORPORATION.  All rights reserved.
 * Base on Copyright (c) 2018-2022, NVIDIA CORPORATION.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#define DEBUG 1
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/gpio.h>
#include <linux/module.h>
#include <linux/debugfs.h>

#include <linux/seq_file.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_gpio.h>
#include <media/li-max9295.h>
#include <media/li-max9296.h>
#include <media/tegracam_core.h>
#include "li_imx568_mode_tbls.h"

#define IMX568_DEFAULT_FRAME_LENGTH		(2176)
#define IMX568_MIN_FRAME_LENGTH			(2176)
#define IMX568_MAX_FRAME_LENGTH			(0x1FFFF)
#define IMX568_FRAME_LENGTH_ADDR_MSB		0x30D6
#define IMX568_FRAME_LENGTH_ADDR_MID		0x30D5
#define IMX568_FRAME_LENGTH_ADDR_LSB		0x30D4

#define IMX568_COARSE_TIME_SHS1_ADDR_MSB	0x3242
#define IMX568_COARSE_TIME_SHS1_ADDR_MID	0x3241
#define IMX568_COARSE_TIME_SHS1_ADDR_LSB	0x3240

#define IMX568_GAIN_ADDR_MSB				0x3515
#define IMX568_GAIN_ADDR_LSB				0x3514

#define IMX568_GROUP_HOLD_ADDR				0x3034
#define CHANNEL_N	13


static const struct of_device_id imx568_of_match[] = {
	{ .compatible = "sony,li-imx568",},
	{ },
};
MODULE_DEVICE_TABLE(of, imx568_of_match);

static const u32 ctrl_cid_list[] = {
	TEGRA_CAMERA_CID_GAIN,
	TEGRA_CAMERA_CID_EXPOSURE,
	TEGRA_CAMERA_CID_FRAME_RATE,
	TEGRA_CAMERA_CID_HDR_EN,
	TEGRA_CAMERA_CID_SENSOR_MODE_ID,
};

struct imx568 {
	struct i2c_client	*i2c_client;
	const struct i2c_device_id *id;
	struct v4l2_subdev	*subdev;
        struct device       *ser_dev;
    struct device       *dser_dev;
    struct gmsl_link_ctx    g_ctx;
	u32			frame_length;
	struct dentry			*debugfs_dir;
	s64				last_wdr_et_val;
	struct camera_common_data	*s_data;
	struct tegracam_device		*tc_dev;
};

static const struct regmap_config sensor_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.cache_type = REGCACHE_RBTREE,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 4, 0)
	.use_single_rw = true,
#else
	.use_single_read = true,
	.use_single_write = true,
#endif
};

static inline void imx568_get_frame_length_regs(imx568_reg *regs,
				u32 frame_length)
{
	regs->addr = IMX568_FRAME_LENGTH_ADDR_MSB;
	regs->val = (frame_length >> 16) & 0x01;

	(regs + 1)->addr = IMX568_FRAME_LENGTH_ADDR_MID;
	(regs + 1)->val = (frame_length >> 8) & 0xff;

	(regs + 2)->addr = IMX568_FRAME_LENGTH_ADDR_LSB;
	(regs + 2)->val = (frame_length) & 0xff;
}

static inline void imx568_get_coarse_time_regs_shs1(imx568_reg *regs,
				u32 coarse_time)
{
	regs->addr = IMX568_COARSE_TIME_SHS1_ADDR_MSB;
	regs->val = (coarse_time >> 16) & 0x0f;

	(regs + 1)->addr = IMX568_COARSE_TIME_SHS1_ADDR_MID;
	(regs + 1)->val = (coarse_time >> 8) & 0xff;

	(regs + 2)->addr = IMX568_COARSE_TIME_SHS1_ADDR_LSB;
	(regs + 2)->val = (coarse_time) & 0xff;
}

static inline void imx568_get_gain_reg(imx568_reg *regs,
				u16 gain)
{
	regs->addr = IMX568_GAIN_ADDR_MSB;
	regs->val = (gain >> 8) & 0x1;
	(regs + 1)->addr = IMX568_GAIN_ADDR_LSB;
	(regs + 1)->val = (gain) & 0xff;


}

static inline int imx568_read_reg(struct camera_common_data *s_data,
				u16 addr, u8 *val)
{
	int err = 0;
	u32 reg_val = 0;
	err = regmap_read(s_data->regmap, addr, &reg_val);
	*val = reg_val & 0xFF;

	return err;
}

static int imx568_write_reg(struct camera_common_data *s_data,
				u16 addr, u8 val)
{
	int err;
	struct device *dev = s_data->dev;
	err = regmap_write(s_data->regmap, addr, val);
	if (err)
		dev_err(dev, "%s:i2c write failed, 0x%x = %x\n",
			__func__, addr, val);

	return err;
}

static int imx568_write_table(struct imx568 *priv,
				const struct index_reg_8 table[])
{
	struct tegracam_device *tc_dev = priv->tc_dev;
	struct device *dev = tc_dev->dev;
	int i = 0;
	int ret = 0;
	int retry;


	while (table[i].source != 0x00) {
		if (table[i].source == 0x06) {
			retry = 1;

			if (table[i].addr == IMX568_TABLE_WAIT_MS)
			{
				dev_dbg(dev, "%s: sleep 500\n", __func__);
				msleep(table[i].val);
				i++;
				continue;
			}
retry_sensor:
			ret = imx568_write_reg(priv->s_data, table[i].addr, table[i].val);
			if (ret) {
				retry--;
				if (retry > 0) {
					dev_warn(dev, "imx568_write_reg: try %d\n", retry);
					msleep(4);
					goto retry_sensor;
				}
				return -1;
			}
		} else {
			retry = 5;


		}
		i++;
	}
	return 0;
}

static int imx568_power_on(struct camera_common_data *s_data)
{
	int err = 0;
	struct camera_common_power_rail *pw = s_data->power;
	struct camera_common_pdata *pdata = s_data->pdata;
	struct device *dev = s_data->dev;

	dev_dbg(dev, "%s: power on\n", __func__);
	if (pdata && pdata->power_on) {
		err = pdata->power_on(pw);
		if (err)
			dev_err(dev, "%s failed.\n", __func__);
		else
			pw->state = SWITCH_ON;
		return err;
	}

	pw->state = SWITCH_ON;
	return 0;
}

static int imx568_power_off(struct camera_common_data *s_data)
{
	int err = 0;
	struct camera_common_power_rail *pw = s_data->power;
	struct camera_common_pdata *pdata = s_data->pdata;
	struct device *dev = s_data->dev;

	dev_dbg(dev, "%s:\n", __func__);

	if (pdata && pdata->power_off) {
		err = pdata->power_off(pw);
		if (!err)
			goto power_off_done;
		else
			dev_err(dev, "%s failed.\n", __func__);
		return err;
	}

power_off_done:
	pw->state = SWITCH_OFF;

	return 0;
}

static int imx568_power_get(struct tegracam_device *tc_dev)
{
	struct device *dev = tc_dev->dev;
	struct camera_common_data *s_data = tc_dev->s_data;
	struct camera_common_power_rail *pw = s_data->power;
	struct camera_common_pdata *pdata = s_data->pdata;
	const char *mclk_name;
	const char *parentclk_name;
	struct clk *parent;
	int err = 0;

	mclk_name = pdata->mclk_name ?
		    pdata->mclk_name : "cam_mclk1";
	pw->mclk = devm_clk_get(dev, mclk_name);
	if (IS_ERR(pw->mclk)) {
		dev_err(dev, "unable to get clock %s\n", mclk_name);
		return PTR_ERR(pw->mclk);
	}

	parentclk_name = pdata->parentclk_name;
	if (parentclk_name) {
		parent = devm_clk_get(dev, parentclk_name);
		if (IS_ERR(parent)) {
			dev_err(dev, "unable to get parent clcok %s",
				parentclk_name);
		} else
			clk_set_parent(pw->mclk, parent);
	}

	pw->state = SWITCH_OFF;

	return err;
}

static int imx568_power_put(struct tegracam_device *tc_dev)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct camera_common_power_rail *pw = s_data->power;

	if (unlikely(!pw))
		return -EFAULT;

	return 0;
}

static int imx568_set_group_hold(struct tegracam_device *tc_dev, bool val)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct device *dev = tc_dev->dev;
	int err;

	return 0;
	err = imx568_write_reg(s_data,
			       IMX568_GROUP_HOLD_ADDR, val);
	if (err) {
		dev_dbg(dev,
			"%s: Group hold control error\n", __func__);
		return err;
	}

	return 0;
}

static int imx568_set_gain(struct tegracam_device *tc_dev, s64 val)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct device *dev = tc_dev->dev;
	imx568_reg reg_list[2];
	int err;
	int i =0;
	u16 gain;

	gain = (u16)val;

	dev_dbg(dev, "%s: gain reg: %d\n",  __func__, gain);

	imx568_get_gain_reg(reg_list, gain);


	for (i = 0; i < 2; i++) {
		err = imx568_write_reg(s_data, reg_list[i].addr,
			 reg_list[i].val);
		if (err)
			goto fail;

	}

	return 0;

fail:
	dev_dbg(dev, "%s: GAIN control error\n", __func__);
	return err;
}

static int imx568_set_coarse_time(struct imx568 *priv, s64 val)
{
	struct camera_common_data *s_data = priv->s_data;
	const struct sensor_mode_properties *mode =
		&s_data->sensor_props.sensor_modes[s_data->mode];
	struct device *dev = &priv->i2c_client->dev;
	imx568_reg reg_list[3];
	int err = 0;
	u32 coarse_time_shs1;
	u32 reg_shs1;
	int i = 0;

	coarse_time_shs1 = mode->signal_properties.pixel_clock.val *
		val / mode->image_properties.line_length /
		mode->control_properties.exposure_factor;

	if (priv->frame_length == 0)
		priv->frame_length = IMX568_MIN_FRAME_LENGTH;

	reg_shs1 = priv->frame_length - coarse_time_shs1 - 1;

	dev_dbg(dev, "%s: coarse1:%d, shs1:%d, FL:%d\n", __func__,
		 coarse_time_shs1, reg_shs1, priv->frame_length);

	imx568_get_coarse_time_regs_shs1(reg_list, reg_shs1);

	for (i = 0; i < 3; i++) {
		err = imx568_write_reg(priv->s_data, reg_list[i].addr,
			 reg_list[i].val);
		if (err)
			goto fail;
	}

	return 0;

fail:
	dev_dbg(dev, "%s: set coarse time error\n", __func__);
	return err;
}

static int imx568_set_coarse_time_hdr(struct imx568 *priv, s64 val)
{
	struct device *dev = &priv->i2c_client->dev;

	dev_dbg(dev, "%s: \n", __func__);
	return 0;
}

static int imx568_set_frame_rate(struct tegracam_device *tc_dev, s64 val)
{
	struct imx568 *priv = (struct imx568 *)tc_dev->priv;
	/* fixed 15fps */
	priv->frame_length = IMX568_DEFAULT_FRAME_LENGTH;
	return 0;
}

static int imx568_set_exposure(struct tegracam_device *tc_dev, s64 val)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct imx568 *priv = (struct imx568 *)tc_dev->priv;
	struct device *dev = tc_dev->dev;
	int err = 0;
	struct v4l2_control control;
	int hdr_en;

	dev_dbg(dev, "%s: val: %lld\n", __func__, val);

	/* check hdr enable ctrl */
	control.id = TEGRA_CAMERA_CID_HDR_EN;
	err = camera_common_g_ctrl(s_data, &control);
	if (err < 0) {
		dev_err(dev, "could not find device ctrl.\n");
		return err;
	}

	hdr_en = switch_ctrl_qmenu[control.value];
	if (hdr_en == SWITCH_ON) {
		err = imx568_set_coarse_time_hdr(priv, val);
		if (err)
			dev_dbg(dev,
			"%s: error coarse time SHS1 SHS2 override\n", __func__);
	} else {
		err = imx568_set_coarse_time(priv, val);
		if (err)
			dev_dbg(dev,
			"%s: error coarse time SHS1 override\n", __func__);
	}

	return err;
}

static struct tegracam_ctrl_ops imx568_ctrl_ops = {
	.numctrls = ARRAY_SIZE(ctrl_cid_list),
	.ctrl_cid_list = ctrl_cid_list,
	.set_gain = imx568_set_gain,
	.set_exposure = imx568_set_exposure,
	.set_frame_rate = imx568_set_frame_rate,
	.set_group_hold = imx568_set_group_hold,
};

static struct camera_common_pdata
*imx568_parse_dt(struct tegracam_device *tc_dev)
{
	struct device *dev = tc_dev->dev;
	struct device_node *node = dev->of_node;
	struct camera_common_pdata *board_priv_pdata;
	const struct of_device_id *match;
	int err;

	if (!node)
		return NULL;

	match = of_match_device(imx568_of_match, dev);
	if (!match) {
		dev_err(dev, "Failed to find matching dt id\n");
		return NULL;
	}

	board_priv_pdata = devm_kzalloc(dev,
		sizeof(*board_priv_pdata), GFP_KERNEL);

	err = of_property_read_string(node, "mclk",
				      &board_priv_pdata->mclk_name);
	if (err)
		dev_err(dev, "mclk not in DT\n");

	return board_priv_pdata;
}

static int imx568_set_mode(struct tegracam_device *tc_dev)
{
	struct imx568 *priv = (struct imx568 *)tegracam_get_privdata(tc_dev);
	struct camera_common_data *s_data = tc_dev->s_data;
	struct device *dev = tc_dev->dev;
	const struct of_device_id *match;
	int err;

	match = of_match_device(imx568_of_match, dev);
	if (!match) {
		dev_err(dev, "Failed to find matching dt id\n");
		return -EINVAL;
	}

	if (s_data->mode_prop_idx < 0)
		return -EINVAL;
	dev_err(dev, "%s: mode index:%d\n", __func__, s_data->mode_prop_idx);
	err = imx568_write_table(priv, mode_table[s_data->mode_prop_idx]);
	
	return 0;
}

static int imx568_start_streaming(struct tegracam_device *tc_dev)
{
	struct imx568 *priv = (struct imx568 *)tegracam_get_privdata(tc_dev);
	struct i2c_client *client = priv->i2c_client;
    struct device *dev = tc_dev->dev;
	int err;
	dev_err(&client->dev, "imx568_start_streaming\n");

    /* enable serdes streaming */
    err = li_max9295_setup_streaming(priv->ser_dev);
    if (err)
        goto exit;
    err = li_max9296_setup_streaming(priv->dser_dev, dev);
    if (err)
        goto exit;
    err = li_max9296_start_streaming(priv->dser_dev, dev);
    if (err)
        goto exit;
    printk(">>>>>>>>>568start_stream\n");
    err = imx568_write_table(priv,
        mode_table[IMX568_MODE_START_STREAM]);
    if (err)
        return err;

    msleep(20);

    return 0;

exit:
    dev_err(dev, "%s: error setting stream\n", __func__);


	return 0;
}

static int imx568_stop_streaming(struct tegracam_device *tc_dev)
{

	struct imx568 *priv = (struct imx568 *)tegracam_get_privdata(tc_dev);
	struct i2c_client *client = priv->i2c_client;
	int err;
	dev_err(&client->dev, "imx568_stop_streaming\n");
	err = imx568_write_table(priv, mode_table[IMX568_MODE_STOP_STREAM]);
	if (err)
		return err;

	usleep_range(priv->frame_length * 10, priv->frame_length * 10 + 1000);
	return 0;
}

static int imx568_debugfs_gain_read(void *data, u64 *val)
{
	int err = 0;
	u8 gain = 0;
	struct imx568 *priv = data;
	struct i2c_client *client = priv->i2c_client;

	err = imx568_read_reg(priv->s_data,
				IMX568_GAIN_ADDR_LSB, &gain);
	if (err) {
		dev_err(&client->dev, "%s: error get sensor gain LSB val\n",
			__func__);
		return err;
	}

	*val = gain & 0xff;

	err = imx568_read_reg(priv->s_data,
				IMX568_GAIN_ADDR_MSB, &gain);
	if (err) {
		dev_err(&client->dev, "%s: error get sensor gain MSB val\n",
			__func__);
		return err;
	}

	*val |= (gain & 0x1) << 8;

	return 0;
}

static int imx568_debugfs_gain_write(void *data, u64 val)
{
	int err = 0;
	struct imx568 *priv = data;
	struct i2c_client *client = priv->i2c_client;

	if ((val < 0) || (val > 480)) {
		dev_err(&client->dev, "%s: %lld gain val is not in range,gain range[0, 480]\n", __func__, val);
		return -EFAULT;
	}

	err = imx568_write_reg(priv->s_data,
				IMX568_GAIN_ADDR_MSB, ((val >> 8) & 0x1));
	if (err) {
		dev_err(&client->dev, "%s: error setting sensor MSB gain\n",
			__func__);
		return err;
	}

	err = imx568_write_reg(priv->s_data,
				IMX568_GAIN_ADDR_LSB, (val & 0xff));
	if (err) {
		dev_err(&client->dev, "%s: error setting sensor LSB gain\n",
			__func__);
		return err;
	}

	return err;

}

DEFINE_SIMPLE_ATTRIBUTE(imx568_debugfs_gain_fops,
	imx568_debugfs_gain_read,
	imx568_debugfs_gain_write,
	"%lld\n");


static void imx568_debugfs_remove(struct imx568 *priv)
{
	debugfs_remove_recursive(priv->debugfs_dir);
	priv->debugfs_dir = NULL;
}

static struct camera_common_sensor_ops imx568_common_ops = {
	.numfrmfmts = ARRAY_SIZE(imx568_frmfmt),
	.frmfmt_table = imx568_frmfmt,
	.power_on = imx568_power_on,
	.power_off = imx568_power_off,
	.write_reg = imx568_write_reg,
	.read_reg = imx568_read_reg,
	.parse_dt = imx568_parse_dt,
	.power_get = imx568_power_get,
	.power_put = imx568_power_put,
	.set_mode = imx568_set_mode,
	.start_streaming = imx568_start_streaming,
	.stop_streaming = imx568_stop_streaming,
};

static int imx568_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct i2c_client *client = v4l2_get_subdevdata(sd);

	dev_dbg(&client->dev, "%s:\n", __func__);

	return 0;
}

static const struct v4l2_subdev_internal_ops imx568_subdev_internal_ops = {
	.open = imx568_open,
};

static int imx568_board_setup(struct imx568 *priv)
{
    struct tegracam_device *tc_dev = priv->tc_dev;
    struct device *dev = tc_dev->dev;
    struct device_node *node = dev->of_node;
    struct device_node *ser_node;
    struct i2c_client *ser_i2c = NULL;
    struct device_node *dser_node;
    struct i2c_client *dser_i2c = NULL;
    struct device_node *gmsl;
    int value = 0xFFFF;
    const char *str_value;
    const char *str_value1[2];
    int  i;
    int err;

    err = of_property_read_u32(node, "reg", &priv->g_ctx.sdev_reg);
    if (err < 0) {
        dev_err(dev, "reg not found\n");
        goto error;
    }

    err = of_property_read_u32(node, "reg_mux", &priv->g_ctx.reg_mux);
    if (err < 0) {
        dev_err(dev, "reg_mux not found\n");
        goto error;
    }

    err = of_property_read_u32(node, "def-addr",
                    &priv->g_ctx.sdev_def);
    if (err < 0) {
        dev_err(dev, "def-addr not found\n");
        goto error;
    }

    ser_node = of_parse_phandle(node, "nvidia,gmsl-ser-device", 0);
    if (ser_node == NULL) {
        dev_err(dev,
            "missing %s handle\n",
                "nvidia,gmsl-ser-device");
        goto error;
    }

    err = of_property_read_u32(ser_node, "reg", &priv->g_ctx.ser_reg);
    if (err < 0) {
        dev_err(dev, "serializer reg not found\n");
        goto error;
    }
    ser_i2c = of_find_i2c_device_by_node(ser_node);
    of_node_put(ser_node);

    if (ser_i2c == NULL) {
        err = -EPROBE_DEFER;
        goto error;
    }
    if (ser_i2c->dev.driver == NULL) {
        dev_err(dev, "missing serializer driver\n");
        goto error;
    }

    priv->ser_dev = &ser_i2c->dev;

    dser_node = of_parse_phandle(node, "nvidia,gmsl-dser-device", 0);
    if (dser_node == NULL) {
        dev_err(dev,
            "missing %s handle\n",
                "nvidia,gmsl-dser-device");
        goto error;
    }

    dser_i2c = of_find_i2c_device_by_node(dser_node);
    of_node_put(dser_node);

    if (dser_i2c == NULL) {
        err = -EPROBE_DEFER;
        goto error;
    }
    if (dser_i2c->dev.driver == NULL) {
        dev_err(dev, "missing deserializer driver\n");
        goto error;
    }

    priv->dser_dev = &dser_i2c->dev;

    /* populate g_ctx from DT */
    gmsl = of_get_child_by_name(node, "gmsl-link");
    if (gmsl == NULL) {
        dev_err(dev, "missing gmsl-link device node\n");
        err = -EINVAL;
        goto error;
    }

    err = of_property_read_string(gmsl, "dst-csi-port", &str_value);
    if (err < 0) {
        dev_err(dev, "No dst-csi-port found\n");
        goto error;
    }
    priv->g_ctx.dst_csi_port =
        (!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A : GMSL_CSI_PORT_B;

    err = of_property_read_string(gmsl, "src-csi-port", &str_value);
    if (err < 0) {
        dev_err(dev, "No src-csi-port found\n");
        goto error;
    }
    priv->g_ctx.src_csi_port =
        (!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A : GMSL_CSI_PORT_B;

    err = of_property_read_string(gmsl, "csi-mode", &str_value);
    if (err < 0) {
        dev_err(dev, "No csi-mode found\n");
        goto error;
    }
    if (!strcmp(str_value, "1x4")) {
        priv->g_ctx.csi_mode = GMSL_CSI_1X4_MODE;
    } else if (!strcmp(str_value, "2x4")) {
        priv->g_ctx.csi_mode = GMSL_CSI_2X4_MODE;
    } else if (!strcmp(str_value, "4x2")) {
        priv->g_ctx.csi_mode = GMSL_CSI_4X2_MODE;
    } else if (!strcmp(str_value, "2x2")) {
        priv->g_ctx.csi_mode = GMSL_CSI_2X2_MODE;
    } else {
        dev_err(dev, "invalid csi mode\n");
        goto error;
    }

    err = of_property_read_string(gmsl, "serdes-csi-link", &str_value);
    if (err < 0) {
        dev_err(dev, "No serdes-csi-link found\n");
        goto error;
    }
    priv->g_ctx.serdes_csi_link =
        (!strcmp(str_value, "a")) ?
            GMSL_SERDES_CSI_LINK_A : GMSL_SERDES_CSI_LINK_B;

    err = of_property_read_u32(gmsl, "st-vc", &value);
    if (err < 0) {
        dev_err(dev, "No st-vc info\n");
        goto error;
    }
    priv->g_ctx.st_vc = value;

    err = of_property_read_u32(gmsl, "vc-id", &value);
    if (err < 0) {
        dev_err(dev, "No vc-id info\n");
        goto error;
    }
    priv->g_ctx.dst_vc = value;

    err = of_property_read_u32(gmsl, "num-lanes", &value);
    if (err < 0) {
        dev_err(dev, "No num-lanes info\n");
        goto error;
    }
    priv->g_ctx.num_csi_lanes = value;

    priv->g_ctx.num_streams =
            of_property_count_strings(gmsl, "streams");
    if (priv->g_ctx.num_streams <= 0) {
        dev_err(dev, "No streams found\n");
        err = -EINVAL;
        goto error;
    }


    for (i = 0; i < priv->g_ctx.num_streams; i++) {
        of_property_read_string_index(gmsl, "streams", i,
                        &str_value1[i]);
        if (!str_value1[i]) {
            dev_err(dev, "invalid stream info\n");
            goto error;
        }
        if (!strcmp(str_value1[i], "raw12")) {
            priv->g_ctx.streams[i].st_data_type =
                            GMSL_CSI_DT_RAW_12;
        } else if (!strcmp(str_value1[i], "embed")) {
            priv->g_ctx.streams[i].st_data_type =
                            GMSL_CSI_DT_EMBED;
        } else if (!strcmp(str_value1[i], "ued-u1")) {
            priv->g_ctx.streams[i].st_data_type =
                            GMSL_CSI_DT_UED_U1;
        } else {
            dev_err(dev, "invalid stream data type\n");
            goto error;
        }
    }

    priv->g_ctx.s_dev = dev;

	return 0;
error:
    return err;
}
static struct mutex serdes_lock__;

static int imx568_gmsl_serdes_setup(struct imx568 *priv)
{
    int err = 0;
    int des_err = 0;
    struct device *dev;

    if (!priv || !priv->ser_dev || !priv->dser_dev || !priv->i2c_client)
        return -EINVAL;

    dev = &priv->i2c_client->dev;

    mutex_lock(&serdes_lock__);

    /* For now no separate power on required for serializer device */
    li_max9296_power_on(priv->dser_dev);

    /* setup serdes addressing and control pipeline */
    err = li_max9296_setup_link(priv->dser_dev, &priv->i2c_client->dev);
    if (err) {
        dev_err(dev, "gmsl deserializer link config failed\n");
        goto error;
    }

    err = li_max9295_setup_control(priv->ser_dev);

    /* proceed even if ser setup failed, to setup deser correctly */
    if (err){
        dev_err(dev, "gmsl serializer setup failed\n");
        goto error;
    }

    des_err = li_max9296_setup_control(priv->dser_dev, &priv->i2c_client->dev);
    if (des_err) {
        dev_err(dev, "gmsl deserializer setup failed\n");
        /* overwrite err only if deser setup also failed */
        err = des_err;
    }

error:
    mutex_unlock(&serdes_lock__);
    return err;
}


static int imx568_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct device_node *node = dev->of_node;
	struct tegracam_device *tc_dev;
	struct imx568 *priv;
	const char *video_name;
	int err;

	dev_info(dev, "probing v4l2 sensor.\n");

	if (!IS_ENABLED(CONFIG_OF) || !node)
		return -EINVAL;

	priv = devm_kzalloc(dev, sizeof(struct imx568), GFP_KERNEL);
	if (!priv) {
		dev_err(dev, "unable to allocate memory!\n");
		return -ENOMEM;
	}
	tc_dev = devm_kzalloc(dev,
			sizeof(struct tegracam_device), GFP_KERNEL);
	if (!tc_dev)
		return -ENOMEM;

	err = of_property_read_string(node, "devnode", &video_name);
	if (err)
		dev_err(dev, "devnode not found\n");

	priv->i2c_client = tc_dev->client = client;
	tc_dev->dev = dev;
	strncpy(tc_dev->name, video_name, sizeof(tc_dev->name));
	tc_dev->dev_regmap_config = &sensor_regmap_config;
	tc_dev->sensor_ops = &imx568_common_ops;
	tc_dev->v4l2sd_internal_ops = &imx568_subdev_internal_ops;
	tc_dev->tcctrl_ops = &imx568_ctrl_ops;

	err = tegracam_device_register(tc_dev);
	if (err) {
		dev_err(dev, "tegra camera driver registration failed\n");
		return err;
	}

	priv->tc_dev = tc_dev;
	priv->s_data = tc_dev->s_data;
	priv->subdev = &tc_dev->s_data->subdev;

	tegracam_set_privdata(tc_dev, (void *)priv);
    err = imx568_board_setup(priv);
    if (err) {
        tegracam_device_unregister(tc_dev);
        dev_err(dev, "board setup failed\n");
        return err;
    }

    /* Pair sensor to serializer dev */
    err = li_max9295_sdev_pair(priv->ser_dev, &priv->g_ctx);
    if (err) {
        dev_err(&client->dev, "gmsl ser pairing failed\n");
        return err;
    }

    /* Register sensor to deserializer dev */
    err = li_max9296_sdev_register(priv->dser_dev, &priv->g_ctx);
    if (err) {
        dev_err(&client->dev, "gmsl deserializer register failed\n");
        return err;
    }

    /*
     * gmsl serdes setup
     *
     * Sensor power on/off should be the right place for serdes
     * setup/reset. But the problem is, the total required delay
     * in serdes setup/reset exceeds the frame wait timeout, looks to
     * be related to multiple channel open and close sequence
     * issue (#BUG 200477330).
     * Once this bug is fixed, these may be moved to power on/off.
     * The delays in serdes is as per guidelines and can't be reduced,
     * so it is placed in probe/remove, though for that, deserializer
     * would be powered on always post boot, until 1.2v is supplied
     * to deserializer from CVB.
     */
    err = imx568_gmsl_serdes_setup(priv);
    if (err) {
        dev_err(&client->dev,
            "%s gmsl serdes setup failed\n", __func__);
        li_max9296_sdev_unregister(priv->dser_dev, priv->g_ctx.s_dev);
        return err;
    }

    err = tegracam_v4l2subdev_register(tc_dev, true);
    if (err) {
        dev_err(dev, "tegra camera subdev registration failed\n");
        li_max9296_sdev_unregister(priv->dser_dev, priv->g_ctx.s_dev);
        return err;
    }



	dev_info(&client->dev, "Detected IMX568 sensor\n");

	return 0;
}

static int imx568_remove(struct i2c_client *client)
{
	struct camera_common_data *s_data = to_camera_common_data(&client->dev);
	struct imx568 *priv = (struct imx568 *)s_data->priv;

	imx568_debugfs_remove(priv);
	tegracam_v4l2subdev_unregister(priv->tc_dev);
	tegracam_device_unregister(priv->tc_dev);

	return 0;
}

static const struct i2c_device_id imx568_id[] = {
	{ "li-imx568", 0 },
	{ }
};

MODULE_DEVICE_TABLE(i2c, imx568_id);

static struct i2c_driver imx568_i2c_driver = {
	.driver = {
		.name = "li-imx568",
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(imx568_of_match),
	},
	.probe = imx568_probe,
	.remove = imx568_remove,
	.id_table = imx568_id,
};

static int __init imx568_init(void)
{
	return i2c_add_driver(&imx568_i2c_driver);
}

static void __exit imx568_exit(void)
{
	i2c_del_driver(&imx568_i2c_driver);
}

module_init(imx568_init);
module_exit(imx568_exit);

MODULE_DESCRIPTION("Media Controller driver for Sony IMX568");
MODULE_AUTHOR("Renjie Cheng<renjiec@leopardimaging.com>");
MODULE_LICENSE("GPL v2");

