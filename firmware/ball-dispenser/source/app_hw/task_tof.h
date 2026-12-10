#ifndef __TASK_TOF_H__
#define __TASK_TOF_H__

#include "main.h"
#include "task_console.h"
#include "i2c.h"
#include "vl53lx_api.h"
#include "vl53lx_platform.h"

/* The 8-bit I2C address of the VL53L3CX */
#define TOF_SUBORDINATE_ADDR	0x52

/* The module site that the Time of Flight board is plugged into */
#define TOF_MODULE_SITE		MODULE_SITE_0

#define TOF_PIN_I2C_SDA		MOD_0_PIN_I2C_SDA
#define TOF_PIN_I2C_SCL		MOD_0_PIN_I2C_SCL
#define TOF_PIN_XSHUT		MOD_0_PIN_IO_0
#define TOF_PIN_GPIO1       MOD_0_PIN_IO_1

/* A single distance measurement returned by the sensor */
typedef struct
{
    bool valid;
    int16_t distance_mm;
    uint8_t range_status;
} tof_measurement_t;

extern QueueHandle_t q_tof;
void task_tof_init(void);

#endif
