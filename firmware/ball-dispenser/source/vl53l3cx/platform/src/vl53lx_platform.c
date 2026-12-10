
// SPDX-License-Identifier: GPL-2.0+ OR BSD-3-Clause
/******************************************************************************
 * Copyright (c) 2020, STMicroelectronics - All Rights Reserved

 This file is part of VL53LX and is dual licensed,
 either GPL-2.0+
 or 'BSD 3-clause "New" or "Revised" License' , at your option.
 ******************************************************************************
 */





#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "main.h"
#include "i2c.h"



#include "vl53lx_platform.h"
#include <vl53lx_platform_log.h>





#define trace_print(level, ...) \
	_LOG_TRACE_PRINT(VL53LX_TRACE_MODULE_PLATFORM, \
	level, VL53LX_TRACE_FUNCTION_NONE, ##__VA_ARGS__)

#define trace_i2c(...) \
	_LOG_TRACE_PRINT(VL53LX_TRACE_MODULE_NONE, \
	VL53LX_TRACE_LEVEL_NONE, VL53LX_TRACE_FUNCTION_I2C, ##__VA_ARGS__)


/* Registers on the VL53L3CX are addressed by a 16 bit index that is sent most
   significant byte first ahead of the data.  See Figures 11 and 12 of the data
   sheet. */
#define VL53LX_INDEX_SIZE		2

/* The largest block the core driver will ask for in a single transaction.
   Must match VL53LX_MAX_I2C_XFER_SIZE in vl53lx_api_core.c */
#define VL53LX_MAX_XFER_SIZE	256


VL53LX_Error VL53LX_CommsInitialise(
	VL53LX_Dev_t *pdev,
	uint8_t       comms_type,
	uint16_t      comms_speed_khz)
{
	cy_rslt_t rslt;

	if (pdev == NULL)
	{
		return VL53LX_ERROR_INVALID_PARAMS;
	}

	pdev->comms_type      = comms_type;
	pdev->comms_speed_khz = comms_speed_khz;

	/* The sensor shares the I2C bus with the other devices on the module site.
	   The bus is brought up by i2c_init() before the FreeRTOS scheduler is
	   started, so all that is needed here is a handle to it. */
	pdev->i2c = &i2c_master_obj;

	/* XSHUT is active low and has a 10k pull up to V3P3 on the board, so the
	   sensor is enabled at power up.  Configure the pin as an output and drive
	   it high to hold the sensor out of reset. */
	rslt = cyhal_gpio_init(
		pdev->pin_xshut,
		CYHAL_GPIO_DIR_OUTPUT,
		CYHAL_GPIO_DRIVE_STRONG,
		1);

	/* hold sensor in reset on initialization */
	cyhal_gpio_write(pdev->pin_xshut, 0);
	cyhal_system_delay_ms(100);
	cyhal_gpio_write(pdev->pin_xshut, 1);
	cyhal_system_delay_ms(100);

	if (rslt != CY_RSLT_SUCCESS)
	{
		return VL53LX_ERROR_CONTROL_INTERFACE;
	}

	return VL53LX_ERROR_NONE;
}


VL53LX_Error VL53LX_CommsClose(
	VL53LX_Dev_t *pdev)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}



VL53LX_Error VL53LX_WriteMulti(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint8_t      *pdata,
	uint32_t      count)
{
	VL53LX_Error status = VL53LX_ERROR_NONE;
	cy_rslt_t    rslt;
	uint8_t      buffer[VL53LX_INDEX_SIZE + VL53LX_MAX_XFER_SIZE];

	if ((pdev == NULL) || (pdata == NULL) || (count > VL53LX_MAX_XFER_SIZE))
	{
		return VL53LX_ERROR_INVALID_PARAMS;
	}

	/* register index is split into upper and lower bytes */
	buffer[0] = (uint8_t)(index >> 8);
	buffer[1] = (uint8_t)(index & 0x00FF);
	memcpy(&buffer[VL53LX_INDEX_SIZE], pdata, count);

	/* Take mutex to ensure exclusive access to I2C bus */
	xSemaphoreTake(Semaphore_I2C, portMAX_DELAY);

	/* shift 8 bit address to get 7 bit address */
	rslt = cyhal_i2c_master_write(
		pdev->i2c,									/* I2C Object */
		(uint16_t)(pdev->i2c_slave_address >> 1),	/* I2C Address */
		buffer,										/* Array of data to write */
		(uint16_t)(count + VL53LX_INDEX_SIZE),		/* Number of bytes to write */
		0,											/* Block until completed */
		true);										/* Generate Stop Condition */

	/* Give up control of the I2C bus */
	xSemaphoreGive(Semaphore_I2C);

	if (rslt != CY_RSLT_SUCCESS)
	{
		status = VL53LX_ERROR_CONTROL_INTERFACE;
	}

	return status;
}


VL53LX_Error VL53LX_ReadMulti(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint8_t      *pdata,
	uint32_t      count)
{
	VL53LX_Error status = VL53LX_ERROR_NONE;
	cy_rslt_t    rslt;
	uint8_t      buffer[VL53LX_INDEX_SIZE];
	uint16_t     address;

	if ((pdev == NULL) || (pdata == NULL) || (count > VL53LX_MAX_XFER_SIZE))
	{
		return VL53LX_ERROR_INVALID_PARAMS;
	}

	buffer[0] = (uint8_t)(index >> 8);
	buffer[1] = (uint8_t)(index & 0x00FF);

	address = (uint16_t)(pdev->i2c_slave_address >> 1);

	/* The semaphore is held across both halves of the transaction.  A repeated
	   start read is a single atomic operation, so no other task may address a
	   different device in between. */
	xSemaphoreTake(Semaphore_I2C, portMAX_DELAY);

	/* Send the register index, do not generate a stop condition.  This will
	   result in a restart condition. */
	rslt = cyhal_i2c_master_write(
		pdev->i2c,			/* I2C Object */
		address,			/* I2C Address */
		buffer,				/* Array of data to write */
		VL53LX_INDEX_SIZE,	/* Number of bytes to write */
		0,					/* Block until completed */
		false);				/* Do NOT generate Stop Condition */

	if (rslt == CY_RSLT_SUCCESS)
	{
		/* The register index has already been set by the write above, so read
		   the requested number of bytes back. */
		rslt = cyhal_i2c_master_read(
			pdev->i2c,			/* I2C Object */
			address,			/* I2C Address */
			pdata,				/* Read Buffer */
			(uint16_t)count,	/* Number of bytes to read */
			0,					/* Block until completed */
			true);				/* Generate Stop Condition */
	}

	/* Give up control of the I2C bus */
	xSemaphoreGive(Semaphore_I2C);

	if (rslt != CY_RSLT_SUCCESS)
	{
		status = VL53LX_ERROR_CONTROL_INTERFACE;
	}

	return status;
}


VL53LX_Error VL53LX_WrByte(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint8_t       VL53LX_p_003)
{
	VL53LX_Error status         = VL53LX_ERROR_NONE;
	uint8_t  buffer[1];


	buffer[0] = (uint8_t)(VL53LX_p_003);

	status = VL53LX_WriteMulti(pdev, index, buffer, 1);

	return status;
}


VL53LX_Error VL53LX_WrWord(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint16_t      VL53LX_p_003)
{
	VL53LX_Error status         = VL53LX_ERROR_NONE;
	uint8_t  buffer[2];


	buffer[0] = (uint8_t)(VL53LX_p_003 >> 8);
	buffer[1] = (uint8_t)(VL53LX_p_003 &  0x00FF);

	status = VL53LX_WriteMulti(pdev, index, buffer, VL53LX_BYTES_PER_WORD);

	return status;
}


VL53LX_Error VL53LX_WrDWord(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint32_t      VL53LX_p_003)
{
	VL53LX_Error status         = VL53LX_ERROR_NONE;
	uint8_t  buffer[4];


	buffer[0] = (uint8_t) (VL53LX_p_003 >> 24);
	buffer[1] = (uint8_t)((VL53LX_p_003 &  0x00FF0000) >> 16);
	buffer[2] = (uint8_t)((VL53LX_p_003 &  0x0000FF00) >> 8);
	buffer[3] = (uint8_t) (VL53LX_p_003 &  0x000000FF);

	status = VL53LX_WriteMulti(pdev, index, buffer, VL53LX_BYTES_PER_DWORD);

	return status;
}


VL53LX_Error VL53LX_RdByte(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint8_t      *pdata)
{
	VL53LX_Error status         = VL53LX_ERROR_NONE;
	uint8_t  buffer[1];

	status = VL53LX_ReadMulti(pdev, index, buffer, 1);

	*pdata = buffer[0];

	return status;
}


VL53LX_Error VL53LX_RdWord(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint16_t     *pdata)
{
	VL53LX_Error status         = VL53LX_ERROR_NONE;
	uint8_t  buffer[2];

	status = VL53LX_ReadMulti(
					pdev,
					index,
					buffer,
					VL53LX_BYTES_PER_WORD);

	*pdata = (uint16_t)(((uint16_t)(buffer[0])<<8) + (uint16_t)buffer[1]);

	return status;
}


VL53LX_Error VL53LX_RdDWord(
	VL53LX_Dev_t *pdev,
	uint16_t      index,
	uint32_t     *pdata)
{
	VL53LX_Error status = VL53LX_ERROR_NONE;
	uint8_t  buffer[4];

	status = VL53LX_ReadMulti(
					pdev,
					index,
					buffer,
					VL53LX_BYTES_PER_DWORD);

	*pdata = ((uint32_t)buffer[0]<<24) + ((uint32_t)buffer[1]<<16) + ((uint32_t)buffer[2]<<8) + (uint32_t)buffer[3];

	return status;
}



VL53LX_Error VL53LX_WaitUs(
	VL53LX_Dev_t *pdev,
	int32_t       wait_us)
{
	(void) pdev;

	if (wait_us > 0)
	{
		cyhal_system_delay_us((uint16_t)wait_us);
	}

	return VL53LX_ERROR_NONE;
}


VL53LX_Error VL53LX_WaitMs(
	VL53LX_Dev_t *pdev,
	int32_t       wait_ms)
{
	(void) pdev;

	if (wait_ms > 0)
	{
		cyhal_system_delay_ms((uint32_t)wait_ms);
	}

	return VL53LX_ERROR_NONE;
}



VL53LX_Error VL53LX_GetTimerFrequency(int32_t *ptimer_freq_hz)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}


VL53LX_Error VL53LX_GetTimerValue(int32_t *ptimer_count)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}




VL53LX_Error VL53LX_GpioSetMode(uint8_t pin, uint8_t mode)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}


VL53LX_Error  VL53LX_GpioSetValue(uint8_t pin, uint8_t value)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;

}


VL53LX_Error  VL53LX_GpioGetValue(uint8_t pin, uint8_t *pvalue)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}



VL53LX_Error  VL53LX_GpioXshutdown(uint8_t value)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}


VL53LX_Error  VL53LX_GpioCommsSelect(uint8_t value)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}


VL53LX_Error  VL53LX_GpioPowerEnable(uint8_t value)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}


VL53LX_Error  VL53LX_GpioInterruptEnable(void (*function)(void), uint8_t edge_type)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}


VL53LX_Error  VL53LX_GpioInterruptDisable(void)
{
	VL53LX_Error status = 255;
	/* To be filled by customer according to the platform request. Return 0 if OK */
	return status;
}


VL53LX_Error VL53LX_GetTickCount(
		VL53LX_Dev_t *pdev,
		uint32_t *ptick_count_ms)
{
	VL53LX_Error status = 255;
	(void) pdev;

	
	/* To be filled by customer according to the platform request. Return 0 if OK */
	/* example: *ptick_count_ms = timeGetTime();   */

	trace_print(
	VL53LX_TRACE_LEVEL_DEBUG,
	"VL53LX_GetTickCount() = %5u ms;\n",
	*ptick_count_ms);

	return status;

}


VL53LX_Error VL53LX_WaitValueMaskEx(
	VL53LX_Dev_t *pdev,
	uint32_t      timeout_ms,
	uint16_t      index,
	uint8_t       value,
	uint8_t       mask,
	uint32_t      poll_delay_ms)
{


	VL53LX_Error status         = VL53LX_ERROR_NONE;
	uint32_t     start_time_ms   = 0;
	uint32_t     current_time_ms = 0;
	uint8_t      byte_value      = 0;
	uint8_t      found           = 0;
#ifdef VL53LX_LOG_ENABLE
	uint32_t     trace_functions = 0;
#endif



#ifdef VL53LX_LOG_ENABLE

	trace_i2c("WaitValueMaskEx(%5d, 0x%04X, 0x%02X, 0x%02X, %5d);\n",
		timeout_ms, index, value, mask, poll_delay_ms);
#endif



	VL53LX_GetTickCount(pdev, &start_time_ms);
	pdev->new_data_ready_poll_duration_ms = 0;



#ifdef VL53LX_LOG_ENABLE
	trace_functions = _LOG_GET_TRACE_FUNCTIONS();
#endif
	_LOG_SET_TRACE_FUNCTIONS(VL53LX_TRACE_FUNCTION_NONE);



	while ((status == VL53LX_ERROR_NONE) &&
		   (pdev->new_data_ready_poll_duration_ms < timeout_ms) &&
		   (found == 0))
	{
		status = VL53LX_WaitMs(
					pdev,
					poll_delay_ms);
		status = VL53LX_RdByte(
						pdev,
						index,
						&byte_value);

		if ((byte_value & mask) == value)
		{
			found = 1;
		}




		VL53LX_GetTickCount(pdev, &current_time_ms);
		pdev->new_data_ready_poll_duration_ms = current_time_ms - start_time_ms;
	}

#ifdef VL53LX_LOG_ENABLE
	_LOG_SET_TRACE_FUNCTIONS(trace_functions);
#endif
	if (found == 0 && status == VL53LX_ERROR_NONE)
		status = VL53LX_ERROR_TIME_OUT;

	return status;
}


