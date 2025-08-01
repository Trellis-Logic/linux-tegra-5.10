#include <linux/device.h>
#include <linux/seq_file.h>
#include <linux/module.h>
#include <linux/gpio/driver.h>
#include <linux/types.h>
#include <linux/of.h>
#include <linux/i2c.h>
#include <linux/regmap.h>
#include <linux/kdev_t.h>
#include <linux/cdev.h>
#include <linux/ioctl.h>
#include <linux/fs.h>

#include "cti-ds4520.h"

#define DS4520_USER_MEM		0x00
#define CTI_USER_ID_LEN		16
#define CTI_USER_ID			DS4520_USER_MEM
#define CTI_USER_ID_END		(DS4520_USER_MEM+CTI_USER_ID_LEN)

#define CTI_USER_BOARD_PN_LEN 8
#define CTI_USER_BOARD_PN	(CTI_USER_ID_END)
#define CTI_USER_BOARD_PN_END (CTI_USER_BOARD_PN + CTI_USER_BOARD_PN_LEN)


#define CTI_USER_BOARD_SN_LEN 4
#define CTI_USER_BOARD_SN	(CTI_USER_BOARD_PN_END)

#define DS4520_PU_EN0		0xf0
#define DS4520_PU_EN1		0xf1
#define DS4520_IO_CTRL0		0xf2
#define DS4520_IO_CTRL1		0xf3
#define DS4520_CONFIG		0xf4

#define DS4520_IO_STATUS0	0xf8
#define DS4520_IO_STATUS1	0xf9

struct cti_ds4520 {
	struct regmap* reg;
	struct device* dev;
	struct i2c_client* client;
	u8 addr;
	dev_t devf;
	struct class* dev_class;
	struct cdev ds4520_cdev;
	struct device* chr_dev;
	
	u8 pu_en0; //pull-up enable 0
	u8 pu_en1; //pull-up enable 1
	u8 io_ctrl0; //io control 0
	u8 io_ctrl1; //io control 1

	u8 cfg_reg;	//config register

	u8 io_status0;
	u8 io_status1;

	char eeprom_id[CTI_USER_ID_LEN];

};

struct class* dev_class;

static int dev_enum_num = 0;

static int cti_ds4520_open(struct inode* inode,struct file* file);
static int cti_ds4520_release(struct inode* inode,struct file* file);
static ssize_t cti_ds4520_read(struct file* file,char __user *buf,size_t len,loff_t* off);
static ssize_t cti_ds4520_write(struct file* file,const char* buf,size_t len,loff_t* off);
static long cti_ds4520_ioctl(struct file* file,unsigned int cmd,unsigned long arg);


static int cti_ds4520_reg_read(struct cti_ds4520* chip,u8 reg,u8* val){
	int ret;
	u32 reg_val;
	
	if(!chip || !val)
		return -EINVAL;


	ret = regmap_read(chip->reg,reg,&reg_val);

	if(unlikely(ret != 0)){
		*val = 0;
		return ret;
	}

	*val = reg_val & 0xff;
	return ret;
}

__maybe_unused static int cti_ds4520_reg_write(struct cti_ds4520* chip,u8 reg,
							u8 val){

	if(!chip)
		return -EINVAL;

	return regmap_write(chip->reg,reg,(u32)val);
}

__maybe_unused static int cti_ds4520_reg_multi_read(struct cti_ds4520* chip,
					u8 reg_base,u8* out,size_t count){
	int ret;

	if(!chip || !out)
		return -EINVAL;

	ret = regmap_bulk_read(chip->reg,reg_base,(void*)out,count);

	if(unlikely(ret != 0)){
		*out = 0;
		return ret;
	}
	
	return ret;
}

static int cti_ds4520_get_gpio(struct cti_ds4520* chip,int gpio,int* state){
	u8 reg_offset;
	int ret;

	if(!chip)
		return -ENODEV;

	if(!state)
		return -EINVAL;

	if(gpio < 0 || gpio >= 9)
		return -EINVAL;

	reg_offset = (gpio/8);

	ret = cti_ds4520_reg_read(chip,DS4520_IO_STATUS0,&chip->io_status0);
	ret |= cti_ds4520_reg_read(chip,DS4520_IO_STATUS1,&chip->io_status1);

	if(ret < 0){
		dev_err(chip->dev,"Failed to read IOSTATUS registers.\n");
		return ret;
	}

	if(!reg_offset){
		if(!(chip->pu_en0 & (1 << gpio)) && chip->io_ctrl0 & (1 << gpio)){
			*state = GPIO_STATE_FLOAT;
		}else{
			if(chip->io_status0 & (1 << gpio)){
				*state = GPIO_STATE_HIGH;
			}else{
				*state = GPIO_STATE_LOW;
			}
		}
	}else{
		if(!(chip->pu_en1 & 1) && (chip->io_ctrl1 & 1)){
			*state = GPIO_STATE_FLOAT;
		}else {
			if(chip->io_status1 & 1){
				*state = GPIO_STATE_HIGH;
			}else{
				*state = GPIO_STATE_LOW;
			}
		}
	}


	return ret;
}

static int cti_ds4520_set_gpio(struct cti_ds4520* chip,int gpio,int state){
	u8 reg_offset;
	int ret;
	

	reg_offset = (gpio/8);

	if(!chip)
		return -ENODEV;
	

	if(gpio < 0 || gpio >= 9){
		dev_err(chip->dev,"GPIO (%d) out of range in %s\n",gpio,__func__);
		return -EINVAL;
	}

	if(!state){ //low
		if(!reg_offset){
			chip->pu_en0 &= ~(1 << gpio);
			chip->io_ctrl0 &= ~(1 << gpio);
		}else{
			chip->pu_en1 &= ~1;
			chip->io_ctrl1 &= ~1;
		}
	}else if(state == GPIO_STATE_HIGH){ //high
		if(!reg_offset){
			chip->pu_en0 |= (1 << gpio);
			chip->io_ctrl0 |= (1 << gpio);
		}else{
			chip->pu_en1 |= 1;
			chip->io_ctrl1 |= 1;
		}
	}else if(state == GPIO_STATE_FLOAT){ //float

		if(!reg_offset){
			chip->pu_en0 &= ~(1 << gpio);
			chip->io_ctrl0 |= (1 << gpio);	
		}else{
			chip->pu_en1 &= ~1;
			chip->io_ctrl1 |= 1;
		}

	}else{ //not valid
		dev_err(chip->dev,"Invalid state (%d) passed to %s\n",state,__func__);
		return -EINVAL;
	}

	if(reg_offset){
		ret = cti_ds4520_reg_write(chip,DS4520_IO_CTRL1,chip->io_ctrl1);
		ret |= cti_ds4520_reg_write(chip,DS4520_PU_EN1,chip->pu_en1);
	}else{
		ret = cti_ds4520_reg_write(chip,DS4520_IO_CTRL0,chip->io_ctrl0);
		ret |= cti_ds4520_reg_write(chip,DS4520_PU_EN0,chip->pu_en0);
	}

	dev_dbg(chip->dev,"Set gpio%d to state: %d\n",gpio,state);

	return ret;
}

static struct file_operations fops = {
	.owner = THIS_MODULE,
	.read = cti_ds4520_read,
	.write = cti_ds4520_write,
	.open = cti_ds4520_open,
	.unlocked_ioctl = cti_ds4520_ioctl,
	.release = cti_ds4520_release,
};

static int current_gpio = 0;

static long cti_ds4520_ioctl(struct file* file,unsigned int cmd,unsigned long arg){
	struct cti_ds4520* chip;
	int ret;
	uint32_t val;

	chip = (struct cti_ds4520*)file->private_data;

	if(!chip)
		return -ENODEV;

	if(current_gpio < 0 || current_gpio >= 9){
		dev_info(chip->dev,"Error selected GPIO is out of range (0-8)\n");
		return -EINVAL;
	}

	ret = 0;

	if(cmd == SET_CURR_GPIO && arg){
		if(copy_from_user(&val,(uint32_t*)arg,sizeof(uint32_t))){
			dev_err(chip->dev,"Failed to copy from user.\n");
			return 0;
		}

		current_gpio = val;
		//dev_info(chip->dev,"Set current gpio to %d\n",val);
	}else if(cmd == SET_GPIO_STATE && arg){

		if(copy_from_user(&val,(uint32_t*)arg,sizeof(uint32_t))){
			dev_err(chip->dev,"Failed to copy from user.\n");
			return 0;
		}

		ret = cti_ds4520_set_gpio(chip,current_gpio,val);
	}else if(cmd == GET_GPIO_STATE && arg){
		//dev_info(chip->dev,"Getting state of gpio%d\n",current_gpio);
		ret = cti_ds4520_get_gpio(chip,current_gpio,&val);
		if(ret < 0){
			dev_err(chip->dev,"Error getting GPIO%d state (%d)!\n",current_gpio,ret);
			return 0;
		}
		if(copy_to_user((uint32_t*)arg,&val,sizeof(uint32_t))){
			dev_err(chip->dev,"Error copying GPIO state to userspace!\n");
			return 0;	
		}
	}else if(cmd == SET_EEPROM_LOCK && arg){
		//DS4520_CONFIG = 1, disables writes, 0 = enable
		if(copy_from_user(&val,(uint32_t*)arg,sizeof(uint32_t))){
			dev_err(chip->dev,"Failed to copy from user.\n");
			return 0;
		}

		chip->cfg_reg &= (~1);
		chip->cfg_reg |= (val & 1);
		ret = cti_ds4520_reg_write(chip,DS4520_CONFIG,chip->cfg_reg);
	}
	return ret;	
}

static int cti_ds4520_open(struct inode* inode,struct file* file){
	struct cti_ds4520* ds4520;

	ds4520 = container_of(inode->i_cdev,struct cti_ds4520,ds4520_cdev);
	current_gpio = 0;
	file->private_data = ds4520;
	return 0;
}

static int cti_ds4520_release(struct inode* inode,struct file* file){
	return 0;
}

static ssize_t cti_ds4520_read(struct file* filp,char __user *buf,size_t len,loff_t* off){
	return len;
}

static ssize_t cti_ds4520_write(struct file* filp,const char __user *buf,size_t len,loff_t* off){
	return len;	
}

static const struct regmap_config cti_ds4520_regmap_cfg = {
	.reg_bits = 8,
	.val_bits = 8,
};


static int cti_ds4520_read_settings(struct cti_ds4520* chip){
	int ret;

	if(!chip)
		return -EINVAL;

	ret = cti_ds4520_reg_read(chip,DS4520_PU_EN0,&chip->pu_en0);
	ret |= cti_ds4520_reg_read(chip,DS4520_PU_EN1,&chip->pu_en1);
	ret |= cti_ds4520_reg_read(chip,DS4520_IO_CTRL0,&chip->io_ctrl0);
	ret |= cti_ds4520_reg_read(chip,DS4520_IO_CTRL1,&chip->io_ctrl1);
	ret |= cti_ds4520_reg_read(chip,DS4520_CONFIG,&chip->cfg_reg);

	if(ret < 0){
		dev_err(chip->dev,"Failed to read configuration information.\n");
		return ret;
	}

	dev_dbg(chip->dev,"PU EN0: 0x%.2x PU EN1: 0x%.2x\nIO CTRL0: 0x%.2x IO CTRL1: 0x%.2x CFG: 0x%.2x\n",
			chip->pu_en0,
			chip->pu_en1,
			chip->io_ctrl0,
			chip->io_ctrl1,
			chip->cfg_reg);

	ret = cti_ds4520_reg_multi_read(chip,CTI_USER_ID,&chip->eeprom_id[0],CTI_USER_ID_LEN);
	chip->eeprom_id[15] = '\0';
	if(ret < 0){
		dev_err(chip->dev,"Failed to read EEPROM User ID.\n");
		return ret;
	}

	/*if(chip->eeprom_id[0] == 0x00){
		dev_warn(chip->dev,"No user id assigned to EEPROM yet.\n");
		strncpy(chip->eeprom_id,"NoName",CTI_USER_ID_LEN);
	}*/


	return ret;
}

static int cti_ds4520_setup(struct cti_ds4520* chip){
	int ret;

	ret = cti_ds4520_read_settings(chip);

	return ret;
}

static int cti_ds4520_setup_chardev(struct cti_ds4520* chip){

	char name[256];

	if(chip->eeprom_id[0] != 0x00){
		snprintf(name,256,"ctiNVE%d_%s",dev_enum_num++,chip->eeprom_id);
	}else{
		snprintf(name,256,"ctiNVE%d",dev_enum_num++);
	}

	if(alloc_chrdev_region(&chip->devf,0,1,"ds4520") < 0){
		dev_err(chip->dev,"Cannot alloc major# for device file\n");
		return -1;
	}

	cdev_init(&chip->ds4520_cdev,&fops);

	if((cdev_add(&chip->ds4520_cdev,chip->devf,1)) < 0){
		dev_err(chip->dev,"Couldn't add the device file to the system\n");
		goto clean_class;
	}

	chip->dev_class = dev_class;
	if(IS_ERR(chip->dev_class)){
		dev_err(chip->dev,"Couldn't create class for device\n");
		goto clean_class;
	}

	chip->chr_dev = device_create(chip->dev_class,NULL,chip->devf,chip,name);

	if(IS_ERR(chip->chr_dev)){
		dev_err(chip->dev,"Couldn't create device\n");
		goto clean_dev;
	}

	return 0;

clean_dev:
	unregister_chrdev_region(chip->devf,1);
clean_class:
	return -1;
}

static int cti_ds4520_probe(struct i2c_client* client){
	struct cti_ds4520* chip;
	int ret;

	chip = devm_kzalloc(&client->dev,sizeof(struct cti_ds4520),GFP_KERNEL);

	if(!chip)
		return -ENOMEM;

	chip->client = client;
	chip->dev = &client->dev;
	chip->addr = client->addr;
	chip->devf = 0;
	dev_set_drvdata(chip->dev,chip);
	i2c_set_clientdata(client,chip);

	chip->reg = devm_regmap_init_i2c(chip->client,&cti_ds4520_regmap_cfg);

	if(IS_ERR(chip->reg)){
		dev_err(chip->dev,"ds4520 regmap init failed: %ld\n",PTR_ERR(chip->reg));
		return -ENOMEM;
	}

	ret = cti_ds4520_setup(chip);

	if(!ret){
		ret = cti_ds4520_setup_chardev(chip);
	}

	dev_info(chip->dev,"ds4520 setup.\n");

	return ret;
}

static int cti_ds4520_remove(struct i2c_client* client){
	struct cti_ds4520* chip;
	
	chip = (struct cti_ds4520*)i2c_get_clientdata(client);

	if(!chip)
		return 0;

	device_destroy(chip->dev_class,chip->devf);
	//class_destroy(chip->dev_class);
	cdev_del(&chip->ds4520_cdev);
	unregister_chrdev_region(chip->devf,1);

	return 0;
}


static const struct i2c_device_id cti_ds4520_id[] = {
	{"ds4520",0},
	{},
};
MODULE_DEVICE_TABLE(i2c,cti_ds4520_id);

const struct of_device_id cti_ds4520_of_match[] = {
	{ .compatible = "cti,ds4520", },
	{},
};
MODULE_DEVICE_TABLE(of,cti_ds4520_of_match);


static struct i2c_driver cti_ds4520_driver = {
	.driver = {
		.owner = THIS_MODULE,
		.name = "ds4520",
		.of_match_table = cti_ds4520_of_match,
	},
	.probe_new = cti_ds4520_probe,
	.remove = cti_ds4520_remove,
	.id_table = cti_ds4520_id,
};


static int __init cti_ds4520_init(void){
	int ret;
	ret = 0;

	ret = i2c_add_driver(&cti_ds4520_driver);

	if(ret){
		printk(KERN_INFO "%s: i2c_add_driver failed (%d)\n",__func__,ret);
	}
	dev_class = class_create(THIS_MODULE,"ds4520_class");

	return ret;
}

module_init(cti_ds4520_init);

static void __exit cti_ds4520_exit(void){
	i2c_del_driver(&cti_ds4520_driver);
}

module_exit(cti_ds4520_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Liam Ewasko <lewasko@connecttech.com>");
MODULE_DESCRIPTION("DS4520 Chardev driver");

