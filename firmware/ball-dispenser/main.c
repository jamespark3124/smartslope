/**
 * @file main.c
 * @author Joe Krachey
 * @brief 
 * @version 0.1
 * @date 2024-05-14
 * 
 * @copyright Copyright (c) 2024
 * 
 */
#include "main.h"
#include "source/app_hw/i2c.h"
#include "source/app_hw/task_console.h"
#include "source/app_hw/task_blink.h"
#include "source/app_hw/task_tof.h"
#include "source/app_hw/task_vcnl4040.h"
#include "source/app_hw/task_stepper.h"
#include "source/app_hw/ble_motion.h"

int main(void)
{
    cy_rslt_t rslt;

    /* Initialize the device and board peripherals */
    rslt = cybsp_init() ;
    CY_ASSERT(rslt == CY_RSLT_SUCCESS);

    __enable_irq();

    /* Bring up the I2C bus.  The bus must be initialized before the scheduler
       starts, but no transactions may occur until the scheduler is running.

       NOTE: i2c_init() creates a single cyhal_i2c_t for a single module site,
       and each site is a different SCB on different pins.  Only the device
       plugged into the site named here can be reached. */
    rslt = i2c_init(VCNL_MODULE_SITE);
    CY_ASSERT(rslt == CY_RSLT_SUCCESS);

    task_console_init();
    ble_motion_init();

    task_blink_init();

    /* The Time of Flight board and the VCNL4040 board are both wired to module
       site 0, and the two drivers claim the same two IO pins.  task_tof.c
       drives P5_4 as a strong output for XSHUT, which would fight the VCNL4040
       pulling the same pin low to signal an interrupt, so only one of these
       tasks may be started.  Swap the two lines when the Time of Flight board
       is the one plugged in. */
    /* task_tof_init(); */

    task_vcnl4040_init();

    /* The stepper driver is on module site 1, clear of the site 0 I2C pins */
    task_stepper_init();

    /* Start the FreeRTOS scheduler */
    vTaskStartScheduler();
    
    for (;;)
    {
    }
}

/* [] END OF FILE */
