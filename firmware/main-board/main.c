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
#include "source/app_hw/task_console.h"
#include "source/app_hw/task_blink.h"
#include "source/app_hw/task_speaker.h"
#include "source/app_hw/task_eeprom.h"
#include "source/app_hw/task_io_expander.h"
#include "source/app_hw/task_actuator_control.h"
#include "source/app_hw/spi.h"
#include "source/app_hw/i2c.h"
#include "source/app_hw/task_oled.h"
#include "source/app_hw/task_loadcell.h"
#include "source/app_hw/task_ble.h"
#include "source/app_hw/task_motion.h"

volatile uint32_t app_assert_count;

/* Library CY_ASSERTs normally execute "bkpt", which with no debugger attached
 * stops the whole CPU. The SSD1306 driver asserts on every failed I2C write,
 * so one NAK on the shared bus froze the board. Halt only when a debugger can
 * catch it; otherwise count the failure and let the caller carry on. */
void CY_ASSERT_HANDLER(void)
{
    if ((CoreDebug->DHCSR & CoreDebug_DHCSR_C_DEBUGEN_Msk) != 0u)
        __BKPT(1);
    ++app_assert_count;
}

int main(void)
{
    cy_rslt_t rslt;

    /* Initialize the device and board peripherals */
    rslt = cybsp_init() ;
    CY_ASSERT(rslt == CY_RSLT_SUCCESS);

    __enable_irq();

    task_console_init();

    // task_blink_init();

    // Register speaker task
    
    if (task_speaker_init() != pdPASS)
    {
        CY_ASSERT(0);
    }
    

    // Start running the speaker task
    if (xTaskCreate(task_speaker, "SpeakerTask", 1024, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS)
    {
        CY_ASSERT(0);
    }

    // Initialize the SPI bus and register the EEPROM task
    if (spi_init() != CY_RSLT_SUCCESS)
    {
        CY_ASSERT(0);
    }

    if (task_eeprom_init() != pdPASS)
    {
        CY_ASSERT(0);
    }

    // Initialize the I2C bus and register the IO expander, actuator and OLED tasks
    if (i2c_init() != CY_RSLT_SUCCESS)
    {
        CY_ASSERT(0);
    }

    task_io_exp_init();

    task_actuator_control_init();

    if (task_oled_init() != pdPASS)
    {
        CY_ASSERT(0);
    }

    // NAU7802 load cell ADC on the far side of the PCA9615 differential link
    if (task_loadcell_init() != pdPASS)
    {
        CY_ASSERT(0);
    }

    /* BLE initialization runs in its startup task after scheduling begins. */
    if (task_motion_init() != pdPASS)
    {
        CY_ASSERT(0);
    }

    if (task_ble_init() != pdPASS)
    {
        CY_ASSERT(0);
    }

    /* Start the FreeRTOS scheduler */
    vTaskStartScheduler();
    
    for (;;)
    {
    }
}

/* [] END OF FILE */
