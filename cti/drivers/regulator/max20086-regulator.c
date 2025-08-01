/*
 * max20086-regulator.c - MAX2008x camera power regulator driver
 * Authors: Watson Chow, Liam Ewasko
 * Copyright (C) 2024 Connect Tech Inc. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License, 
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 * 
 */

#include <linux/err.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>
#include <linux/slab.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/jiffies.h>


#define MAX20086_REG_MASK		0x00
#define MAX20086_REG_CONFIG		0x01
#define MAX20086_REG_ID			0x02
#define MAX20086_REG_STAT1		0x03
#define MAX20086_REG_STAT2_L		0x04
#define MAX20086_REG_STAT2_H		0x05
#define MAX20086_REG_ADC1		0x06
#define MAX20086_REG_ADC2		0x07
#define MAX20086_REG_ADC3		0x08
#define MAX20086_REG_ADC4		0x09

#define MAX20086_DEVICE_ID_MAX20086	0x40
#define MAX20086_DEVICE_ID_MAX20087	0x20
#define MAX20086_DEVICE_ID_MAX20088	0x10
#define MAX20086_DEVICE_ID_MAX20089	0xf0
#define DEVICE_ID_MASK			0xf0

#define MAX20086_MUX_MASK		0xc0
#define MAX20086_MUX_IVOLT		0x80
#define MAX20086_MUX_OVOLT		0x40

#define MAX20086_CFG_ENC		0x20
#define MAX20086_CFG_CLR		0x10

#define MAX20086_EN_MASK		0x0f
#define MAX20086_EN_OUT1		0x01
#define MAX20086_EN_OUT2		0x02
#define MAX20086_EN_OUT3		0x04
#define MAX20086_EN_OUT4		0x08

#define MAX20086_INT_OVTST		0x80
#define MAX20086_INT_ACCM		0x40
#define MAX20086_INT_TSM		0x20
#define MAX20086_INT_VDDM		0x10
#define MAX20086_INT_VINM		0x08
#define MAX20086_INT_OCM		0x04
#define MAX20086_INT_OVM		0x02
#define MAX20086_INT_UVM		0x01
#define MAX20086_INT_DISABLE_ALL	0x3f
#define MAX20086_INT_ENABLE_ALL		0x80

#define MAX20086_STAT1_ACC		0x10
#define MAX20086_STAT1_OVIN		0x08 
#define MAX20086_STAT1_UVIN		0x04
#define MAX20086_STAT1_OVDD		0x02
#define MAX20086_STAT1_UVDD		0x01

#define MAX20086_STAT2_UV		0x01
#define MAX20086_STAT2_OV		0x02
#define MAX20086_STAT2_OC		0x04
#define MAX20086_STAT2_TS		0x08

#define MAX20086_MAX_REGULATORS		4


struct max20086_chip_info {
	u8 id;
	unsigned int num_outputs;
};

struct max20086_out_stats {
	unsigned int out_current;
	unsigned int out_voltage;
};

struct max20086_in_stats {
	unsigned int vin;
	unsigned int vdd;
	unsigned int v_iset;
};

struct max20086_regulator {
	struct device_node *of_node;
	struct regulator_init_data *init_data;
	const struct regulator_desc *desc;
	struct regulator_dev *rdev;


	struct max20086_out_stats stats;
};

struct max20086 {
	struct device *dev;
	struct device *hwmon_dev;
	struct regmap *regmap;
	struct gpio_desc *ena_gpiod;

	struct mutex lock;

	const struct max20086_chip_info *info;

	bool collect_stats;
	bool extended_stats;
	struct max20086_in_stats stats;
	struct max20086_regulator regulators[MAX20086_MAX_REGULATORS];
};

static const struct regulator_ops max20086_buck_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
};


#define MAX20086_REGULATOR_DESC(n) \
{ \
	.name = "OUT"#n, \
	.supply_name = "in", \
	.id = (n) - 1, \
	.ops = &max20086_buck_ops, \
	.type = REGULATOR_VOLTAGE, \
	.owner = THIS_MODULE, \
	.enable_reg = MAX20086_REG_CONFIG, \
	.enable_mask = 1 << ((n) - 1), \
	.enable_val = 1 << ((n) - 1), \
	.disable_val = 0, \
}


static const char * const max20086_output_names[] = {
	"OUT1",
	"OUT2",
	"OUT3",
	"OUT4",
};

static const struct regulator_desc max20086_regulators[] = {
	MAX20086_REGULATOR_DESC(1),
	MAX20086_REGULATOR_DESC(2),
	MAX20086_REGULATOR_DESC(3),
	MAX20086_REGULATOR_DESC(4),
};


static int max20086_get_volt_value(struct device *dev,int index){
	struct max20086* chip;
	unsigned int val;

	chip = dev_get_drvdata(dev);

	if(!chip)
		return -EINVAL;

	if(!chip->extended_stats)
		return -ENOTSUPP;
	if(index < chip->info->num_outputs){
		if(mutex_lock_interruptible(&chip->lock))
			return -EINTR;
		// Vout = ADCx * 70mV
		val = chip->regulators[index].stats.out_voltage * 70;
		mutex_unlock(&chip->lock);
	}else{
		val = -EINVAL;
	}


	return val;
}

static int max20086_get_current_value(struct device *dev,int index){
	struct max20086* chip;
	unsigned int val;

	chip = dev_get_drvdata(dev);

	if(!chip)
		return -EINVAL;

	if(!chip->extended_stats)
		return -ENOTSUPP;

	if(index < chip->info->num_outputs){
		if(mutex_lock_interruptible(&chip->lock) < 0)
			return -EINTR;
		// Aout = ADCx * 3mA
		val = chip->regulators[index].stats.out_current * 3;
		mutex_unlock(&chip->lock);
	}else{
		val = -EINVAL;
	}

	return val;
}


static ssize_t max20086_volt_show(struct device *dev,
		struct device_attribute *da, char* buf){
	struct sensor_device_attribute *attr = to_sensor_dev_attr(da);

	int value;

	value = max20086_get_volt_value(dev,attr->index);

	if(value < 0)
		return value;

	return snprintf(buf, PAGE_SIZE, "%dmV\n",value);
}

static ssize_t max20086_current_show(struct device *dev,
		struct device_attribute *da, char* buf){
	struct sensor_device_attribute *attr = to_sensor_dev_attr(da);

	int value;

	value = max20086_get_current_value(dev,attr->index);

	if(value < 0)
		return value;

	return snprintf(buf,PAGE_SIZE,"%dmA\n",value);
}

static SENSOR_DEVICE_ATTR_RO(out1_volt,max20086_volt,0);
static SENSOR_DEVICE_ATTR_RO(out2_volt,max20086_volt,1);
static SENSOR_DEVICE_ATTR_RO(out3_volt,max20086_volt,2);
static SENSOR_DEVICE_ATTR_RO(out4_volt,max20086_volt,3);

static SENSOR_DEVICE_ATTR_RO(out1_current,max20086_current,0);
static SENSOR_DEVICE_ATTR_RO(out2_current,max20086_current,1);
static SENSOR_DEVICE_ATTR_RO(out3_current,max20086_current,2);
static SENSOR_DEVICE_ATTR_RO(out4_current,max20086_current,3);

static struct attribute *max20086_attrs[] = {
	&sensor_dev_attr_out1_volt.dev_attr.attr,
	&sensor_dev_attr_out2_volt.dev_attr.attr,
	&sensor_dev_attr_out3_volt.dev_attr.attr,
	&sensor_dev_attr_out4_volt.dev_attr.attr,
	
	&sensor_dev_attr_out1_current.dev_attr.attr,
	&sensor_dev_attr_out2_current.dev_attr.attr,
	&sensor_dev_attr_out3_current.dev_attr.attr,
	&sensor_dev_attr_out4_current.dev_attr.attr,
	NULL,
};

ATTRIBUTE_GROUPS(max20086);


static int max20086_regulators_register(struct max20086 *chip){
	unsigned int i;

	for(i=0; i < chip->info->num_outputs;i++){
		struct max20086_regulator *reg = &chip->regulators[i];
		struct regulator_config config = { };
		struct regulator_dev *rdev;

		config.dev = chip->dev;
		config.init_data = reg->init_data;
		config.driver_data = chip;
		config.of_node = reg->of_node;
		config.regmap = chip->regmap;
		config.ena_gpiod = chip->ena_gpiod;

		rdev = devm_regulator_register(chip->dev,reg->desc,&config);

		if(IS_ERR(rdev)){
			dev_err(chip->dev,
				"Failed to register regulator output %s\n",
				reg->desc->name);
			return PTR_ERR(rdev);
		}

		reg->rdev = rdev;
	}

	return 0;
}


static int max20086_parse_regulators_dt(struct max20086 *chip,bool *boot_on){
	struct of_regulator_match matches[MAX20086_MAX_REGULATORS] = { };
	struct device_node *node;
	unsigned int i;
	int ret;

	node = of_get_child_by_name(chip->dev->of_node, "regulators");

	if(!node){
		dev_err(chip->dev, "regulators node not found\n");
		return PTR_ERR(node);
	}


	for(i=0; i < chip->info->num_outputs; ++i){
		matches[i].name = max20086_output_names[i];
	}

	ret = of_regulator_match(chip->dev, node, matches,
			chip->info->num_outputs);

	of_node_put(node);

	if(ret < 0){
		dev_err(chip->dev, "Failed to match regulators\n");
		return -EINVAL;
	}

	*boot_on = false;

	for(i = 0; i < chip->info->num_outputs; i++){
		struct max20086_regulator *reg = &chip->regulators[i];

		reg->init_data = matches[i].init_data;
		reg->of_node = matches[i].of_node;
		reg->desc = &max20086_regulators[i];

		if(reg->init_data){
			if(reg->init_data->constraints.always_on ||
			   reg->init_data->constraints.boot_on)
				*boot_on = true;
		}
	}

	if(of_property_read_bool(chip->dev->of_node,"cti,collect-stats")){
		chip->collect_stats = true;
		dev_info(chip->dev,"Statistics collection enabled.\n");
	}else{
		chip->collect_stats = false;
	}

	return 0;
}

static int max20086_detect(struct max20086 *chip){
	unsigned int data;
	int ret;

	ret = regmap_read(chip->regmap,MAX20086_REG_ID,&data);

	if(ret < 0){
		dev_err(chip->dev, "Failed to read DEVICE_ID reg: %d\n",ret);
		return ret;
	}

	if((data & DEVICE_ID_MASK) != chip->info->id){
		dev_err(chip->dev, "Invalid device ID 0x%02x\n",data);
		return -ENXIO;
	}

	return 0;
}

static bool max20086_gen_is_writeable_reg(struct device *dev, unsigned int reg){
	switch(reg) {
	case MAX20086_REG_MASK:
	case MAX20086_REG_CONFIG:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config max20086_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.writeable_reg = max20086_gen_is_writeable_reg,
	.max_register = 0x9,
	.cache_type = REGCACHE_NONE,
};

static irqreturn_t max20086_isr(int irq, void *dev_id){
	struct max20086 *chip = dev_id;
	struct device *dev;
	unsigned int event;
	unsigned int i;
	unsigned int stat1,stat2_l,stat2_h;

	u16 stat2;

	if(!dev_id)
		return IRQ_HANDLED;

	dev = chip->dev;


	regmap_read(chip->regmap,MAX20086_REG_STAT1,&stat1);
	regmap_read(chip->regmap,MAX20086_REG_STAT2_L,&stat2_l);
	regmap_read(chip->regmap,MAX20086_REG_STAT2_H,&stat2_h);

	stat2 = (stat2_l & 0xff) | ((stat2_h & 0xff) << 8);

	//Input undervoltage lockout
	if(stat1 & MAX20086_STAT1_UVIN){
		dev_warn(dev,"Input undervoltage lockout.\n");
		event = REGULATOR_EVENT_UNDER_VOLTAGE;
		for(i = 0; i < chip->info->num_outputs;i++){
			regulator_notifier_call_chain(
					chip->regulators[i].rdev,
					event,NULL);
		}
	}
	//output overvoltage lockout
	if(stat1 & MAX20086_STAT1_OVDD){
		dev_warn(dev,"Overvoltage lockout.\n");
		event = REGULATOR_EVENT_REGULATION_OUT;
		for(i = 0; i < chip->info->num_outputs;i++){
			regulator_notifier_call_chain(
					chip->regulators[i].rdev,
					event,NULL);
		}
	}
	//Output undervoltage lockout
	if(stat1 & MAX20086_STAT1_UVDD){
		dev_warn(dev,"Undervoltage lockout.\n");
		event = REGULATOR_EVENT_UNDER_VOLTAGE;
		for(i = 0; i < chip->info->num_outputs;i++){
			regulator_notifier_call_chain(
					chip->regulators[i].rdev,
					event,NULL);
		}
	}

	
	for(i=0; i < chip->info->num_outputs;i++){
		
		if(stat2 & MAX20086_STAT2_UV){ //undervolt
			dev_warn(dev,"Undervoltage on output %d\n",i+1);
			regulator_notifier_call_chain(
					chip->regulators[i].rdev,
					REGULATOR_EVENT_UNDER_VOLTAGE,NULL);
		}

		if(stat2 & MAX20086_STAT2_OV){ //overvolt
			dev_warn(dev, "Overvoltage on output %d\n",i+1);
			regulator_notifier_call_chain(
					chip->regulators[i].rdev,
					REGULATOR_EVENT_REGULATION_OUT,NULL);
		}

		if(stat2 & MAX20086_STAT2_OC){ //over-current
			dev_warn(dev, "Overcurrent on output %d\n",i+1);
			regulator_notifier_call_chain(
					chip->regulators[i].rdev,
					REGULATOR_EVENT_OVER_CURRENT,NULL);

		}

		if(stat2 & MAX20086_STAT2_TS){ //thermal shutdown
			dev_warn(dev, "Thermal shutdown on output %d\n",i+1);
			regulator_notifier_call_chain(
					chip->regulators[i].rdev,
					REGULATOR_EVENT_OVER_TEMP,NULL);
		}
		//each output stati are grouped in nybles
		stat2 = stat2 >> 4;
	}

	//Do stat parsing
	if(stat1 & MAX20086_STAT1_ACC){
		mutex_lock(&chip->lock);
		
		//Put mux in current mode
		regmap_update_bits(chip->regmap,MAX20086_REG_CONFIG,
				MAX20086_MUX_MASK,0x00);
		//give time for mux switch
		udelay(2000);

		for(i=0; i < chip->info->num_outputs;i++){
			regmap_read(chip->regmap,MAX20086_REG_ADC1+i,
				&chip->regulators[i].stats.out_current);
		}
		
		//Check if we are the '87 or '89 chip
		if(chip->extended_stats){	
			regmap_update_bits(chip->regmap,MAX20086_REG_CONFIG,
					MAX20086_MUX_MASK,
					MAX20086_MUX_OVOLT);
			udelay(2000);
			for(i=0; i < chip->info->num_outputs;i++){
				regmap_read(chip->regmap,MAX20086_REG_ADC1+i,
					&chip->regulators[i].stats.out_voltage);
			}

			//TODO: Get input voltage stats
			/*regmap_update_bits(chip->regmap,MAX20086_REG_CONFIG,
					0xc0,
					0x80);
			udelay(1000);
			regmap_read(chip->regmap,MAX20086_REG_ADC1,
				&chip->stats.vin);
			regmap_read(chip->regmap,MAX20086_REG_ADC2,
				&chip->stats.vdd);
			regmap_read(chip->regmap,MAX20086_REG_ADC3,
				&chip->stats.v_iset);*/

			//regmap_update_bits(chip->regmap,MAX20086_REG_CONFIG,
			//		0x20,
			//		0x20);
		}
		mutex_unlock(&chip->lock);

	}

	return IRQ_HANDLED;	
}

static int max20086_i2c_probe(struct i2c_client *i2c){
	struct max20086 *chip;
	enum gpiod_flags flags;
	bool boot_on;
	
	int ret;

	chip = devm_kzalloc(&i2c->dev,sizeof(*chip),GFP_KERNEL);

	if(!chip)
		return -ENOMEM;

	chip->dev = &i2c->dev;
	chip->info = device_get_match_data(chip->dev);

	mutex_init(&chip->lock);

	i2c_set_clientdata(i2c,chip);
	dev_set_drvdata(chip->dev,chip);

	chip->regmap = devm_regmap_init_i2c(i2c,&max20086_regmap_config);

	if(IS_ERR(chip->regmap)){
		ret = PTR_ERR(chip->regmap);
		dev_err(chip->dev, "Failed to allocate register map: %d\n",ret);
		return ret;
	}

	ret = max20086_parse_regulators_dt(chip,&boot_on);

	if(ret < 0){
		return ret;
	}

	ret = max20086_detect(chip);

	if(ret < 0){
		return ret;
	}

	ret = regmap_update_bits(chip->regmap, MAX20086_REG_MASK,
				MAX20086_INT_DISABLE_ALL,
				MAX20086_INT_DISABLE_ALL);
	if(ret < 0){
		dev_err(chip->dev, "Failed to disable interrupts: %d\n",ret);
		return ret;
	}

	flags = boot_on ? GPIOD_OUT_HIGH : GPIOD_OUT_LOW;


	dev_info(chip->dev,"Boot-on %s\n",boot_on ? "true" : "false");
	chip->ena_gpiod = devm_gpiod_get(chip->dev,"enable",flags);

	if(IS_ERR(chip->ena_gpiod)){
		ret = PTR_ERR(chip->ena_gpiod);
		dev_err(chip->dev, "Failed to get enable GPIO: %d\n",ret);
		return ret;
	}

	ret = max20086_regulators_register(chip);

	if(ret < 0){
		dev_err(chip->dev, "Failed to register regulators: %d\n",ret);
		return ret;
	}

	//Can only get the voltage readings on certain chips
	if(chip->info->id == MAX20086_DEVICE_ID_MAX20087 ||
		chip->info->id == MAX20086_DEVICE_ID_MAX20089){
		chip->extended_stats = true;
	}else{
		chip->extended_stats = false;
	}


	if(i2c->irq){
		ret = devm_request_threaded_irq(chip->dev,i2c->irq,NULL,
				max20086_isr,
				IRQF_TRIGGER_LOW | IRQF_ONESHOT,
				i2c->name,chip);

		if(ret){
			dev_err(chip->dev, "Failed to request IRQ: %d\n",ret);
			return ret;
		}

		if(chip->collect_stats){

			chip->hwmon_dev = devm_hwmon_device_register_with_groups(
				chip->dev,i2c->name,chip,max20086_groups);	

			//Turn on all interrupts
			ret = regmap_update_bits(chip->regmap,
					MAX20086_REG_MASK,
				~MAX20086_INT_ENABLE_ALL,
				MAX20086_INT_ENABLE_ALL);

			ret |= regmap_update_bits(chip->regmap,
					MAX20086_REG_CONFIG,
					MAX20086_CFG_ENC,MAX20086_CFG_ENC);

		}else{
			//Don't turn on ACC, no need as we don't want stats
			ret = regmap_update_bits(chip->regmap,MAX20086_REG_MASK,
				MAX20086_INT_DISABLE_ALL,
				MAX20086_INT_OVTST | MAX20086_INT_ACCM);
		}
		if(ret < 0){
			dev_err(chip->dev, "Failed to unmask IRQs: %d\n",ret);
			return ret;
		}
	}

	return 0;
}

static const struct i2c_device_id max20086_i2c_id[] = {
	{"max20086"},
	{"max20087"},
	{"max20088"},
	{"max20089"},
	{ },
};

MODULE_DEVICE_TABLE(i2c, max20086_i2c_id);

static const struct of_device_id max20086_dt_ids[] = {
	{
		.compatible = "maxim,max20086",
		.data = &(const struct max20086_chip_info) {
			.id = MAX20086_DEVICE_ID_MAX20086,
			.num_outputs = 4,
		}
	},
	{
		.compatible = "maxim,max20087",
		.data = &(const struct max20086_chip_info) {
			.id = MAX20086_DEVICE_ID_MAX20087,
			.num_outputs = 4,
		}
	},
	{
		.compatible = "maxim,max20088",
		.data = &(const struct max20086_chip_info) {
			.id = MAX20086_DEVICE_ID_MAX20088,
			.num_outputs = 2,
		}
	},
	{
		.compatible = "maxim,max20089",
		.data = &(const struct max20086_chip_info) {
			.id = MAX20086_DEVICE_ID_MAX20089,
			.num_outputs = 2,
		}
	},
};

MODULE_DEVICE_TABLE(of, max20086_dt_ids);

static struct i2c_driver max20086_regulator_driver = {
	.driver = {
		.name = "max20086",
		.of_match_table = of_match_ptr(max20086_dt_ids),
	},
	.probe_new = max20086_i2c_probe,
	.id_table = max20086_i2c_id,
};

module_i2c_driver(max20086_regulator_driver);

MODULE_AUTHOR("Watson Chow <watson.chow@avnet.com>");
MODULE_AUTHOR("Liam Ewasko <lewasko@connecttech.com>");
MODULE_DESCRIPTION("MAX20086-MAX20089 Camera Power Protector Driver");
MODULE_LICENSE("GPL");


