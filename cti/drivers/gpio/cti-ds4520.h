#ifndef __CTI_DS4520_IO_H__
#define __CTI_DS4520_IO_H__

#define SET_CURR_GPIO _IOW('a','a',uint32_t*)
#define SET_GPIO_STATE _IOW('a','b',uint32_t*)
#define GET_GPIO_STATE _IOR('a','c',uint32_t*)
#define SET_EEPROM_LOCK _IOW('a','d',uint32_t*)

#define GPIO_STATE_LOW 0
#define GPIO_STATE_HIGH 1
#define GPIO_STATE_FLOAT 2

#define EEPROM_LOCKED 1
#define EEPROM_UNLOCKED 0

#endif
