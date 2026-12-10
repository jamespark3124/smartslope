/**
 * @file ece453_pins.h
 * @author Joe Krachey
 * @brief 
 * @version 0.1
 * @date 2025-05-28
 * 
 * @copyright Copyright (c) 2025
 * 
 */
#ifndef __ECE453_PINS_H__
#define __ECE453_PINS_H__

/* Include Infineon BSP Libraries */
#include "cy_pdl.h"
#include "cyhal.h"
#include "cybsp.h"

/*****************************************************************************/
/* I2C Bus (SCB1)                                                            */
/* Shared by the TAS5441 amplifier, TCA9534 IO expander, and PCA9615         */
/*****************************************************************************/
#define PIN_I2C_SCL          P10_0
#define PIN_I2C_SDA          P10_1

/* Generic IO Pins */
#define PIN_IO_0             P5_4
#define PIN_IO_1             P9_6   /* DAC output -> TAS5441 IN_P (via AA_C18) */

/*****************************************************************************/
/* SPI Bus (SCB2) -- M95512 EEPROM                                           */
/*****************************************************************************/
#define PIN_SPI_MOSI         P9_0
#define PIN_SPI_MISO         P9_1
#define PIN_SPI_SCLK         P9_2

#define PIN_EEPROM_CS_N      P9_3
#define PIN_EEPROM_HOLD_N    P5_5

/* EEPROM_IO_WP_N is not routed to the MCU; EE_R11 pulls it high */

/*****************************************************************************/

#endif
