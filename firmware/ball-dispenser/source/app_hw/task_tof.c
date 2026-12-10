/**
 * @file task_tof.c
 * @author James Park
 * @brief
 * The VL53L3CX Time of Flight distance sensor will be controlled using a
 * FreeRTOS task.
 *
 * The sensor is reached over the shared I2C bus created by i2c_init(). The I2C
 * hardware is held in a low power state until the FreeRTOS scheduler is
 * running, so the sensor is brought up inside the body of the task rather than
 * in task_tof_init().
 *
 * Each completed measurement is written to a FreeRTOS queue. The queue holds a
 * single entry and is written with xQueueOverwrite, so a reader always sees the
 * most recent distance rather than a backlog of stale ones.
 *
 * A FreeRTOS CLI command that allows the user to display the most recent
 * measurement from a serial console (task_console.c).
 *
 * @version 0.1
 * @date 2026-09-17
 *
 * @copyright Copyright (c) 2026
 *
 */
#include "task_tof.h"

/* Longest a sample waits for the measurement task to publish. */
#define TOF_SAMPLE_TIMEOUT_MS	500

/* Upper bound on the count accepted by 'tof <samples>' */
#define TOF_MAX_SAMPLES		1000

/* Gap left between the readings of a burst, so a hand moving in front of the
   sensor has time to travel between one reading and the next */
#define TOF_SAMPLE_INTERVAL_MS	50

/******************************************************************************/
/* Function Declarations                                                      */
/******************************************************************************/
static VL53LX_Error tof_sensor_init(void);

static void task_tof(void *param);

static BaseType_t cli_handler_tof(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);

/******************************************************************************/
/* Global Variables                                                           */
/******************************************************************************/
/* Queue used to hold the most recent measurement */
QueueHandle_t q_tof;

/* Device handle used by the ST driver. The platform layer
   (vl53lx_platform.c) reads the i2c and pin fields out of this struct. */
static VL53LX_Dev_t tof_dev;

/* The CLI command definition for the tof command */
static const CLI_Command_Definition_t xTof =
    {
        "tof",                  /* command text */
        "\r\ntof [samples]\r\n", /* command help text */
        cli_handler_tof,        /* The function to run. */
        -1                      /* The user enters 0 or 1 parameters */
};

/******************************************************************************/
/* Static Function Definitions                                                */
/******************************************************************************/

/* Initialize the Time of Flight sensor function */
static VL53LX_Error tof_sensor_init(void)
{
	VL53LX_Error status;

	/* Configure hardware pins */
	tof_dev.i2c = &i2c_master_obj;
	tof_dev.pin_sda = TOF_PIN_I2C_SDA;
	tof_dev.pin_scl = TOF_PIN_I2C_SCL;
	tof_dev.pin_xshut = TOF_PIN_XSHUT;

	/* Configure the I2C slave address */
	tof_dev.i2c_slave_address = TOF_SUBORDINATE_ADDR;

	/* Attach to the shared I2C bus and configure XSHUT */
	status = VL53LX_CommsInitialise(&tof_dev, 0, 400);

	if (status != VL53LX_ERROR_NONE)
	{
		task_print_error("ToF: comms init failed (%d)", status);
		return status;
	}

	/* Wait for the sensor to finish booting before talking to it */
	status = VL53LX_WaitDeviceBooted(&tof_dev);

	if (status != VL53LX_ERROR_NONE)
	{
		task_print_error("ToF: device never booted (%d)", status);
		return status;
	}

	/* Load the default configuration into the device */
	status = VL53LX_DataInit(&tof_dev);

	if (status != VL53LX_ERROR_NONE)
	{
		task_print_error("ToF: data init failed (%d)", status);
		return status;
	}

	/* Begin continuous ranging */
	status = VL53LX_StartMeasurement(&tof_dev);

	if (status != VL53LX_ERROR_NONE)
	{
		task_print_error("ToF: failed to start ranging (%d)", status);
	}

	return status;
}

/* This task brings up the Time of Flight sensor and then publishes each
   completed measurement to the tof queue. */
static void task_tof(void *param)
{
	VL53LX_Error status;
	VL53LX_MultiRangingData_t ranging_data;
	tof_measurement_t measurement;

	/* Suppress warning for unused parameter */
	(void)param;

	status = tof_sensor_init();

	if (status != VL53LX_ERROR_NONE)
	{
		/* Do nothing and suspend task */
		vTaskSuspend(NULL);
	}

	task_print_info("ToF: sensor ready");

	/* Repeatedly running part of the task */
	for (;;)
	{
		/* Wait until the sensor reports that a measurement is ready */
		status = VL53LX_WaitMeasurementDataReady(&tof_dev);

		if (status == VL53LX_ERROR_NONE)
		{
			status = VL53LX_GetMultiRangingData(&tof_dev, &ranging_data);
		}
		
		if (status == VL53LX_ERROR_NONE)
		{
			/* The sensor can report more than one target per measurement. Only
			   the first object found is published here. */
			uint8_t num_objects = ranging_data.NumberOfObjectsFound;
			uint8_t range_status = ranging_data.RangeData[0].RangeStatus;

			/* The first interrupt after ranging starts carries no data, so it
			   is dropped rather than published. */
			if (range_status != VL53LX_RANGESTATUS_SYNCRONISATION_INT)
			{
				/* Status 0 and 6 are a good measurement. */
				if ((num_objects > 0) &&
					((range_status == VL53LX_RANGESTATUS_RANGE_VALID) ||
					 (range_status == VL53LX_RANGESTATUS_RANGE_VALID_NO_WRAP_CHECK_FAIL)))
				{
					measurement.valid = true;
					measurement.distance_mm = ranging_data.RangeData[0].RangeMilliMeter;
				}
				else
				{
					/* The sensor could not range. */
					measurement.valid = false;
					measurement.distance_mm = 0;
				}

				measurement.range_status = range_status;

				/* Replace any previous reading so a reader always sees the
				   newest measurement */
				xQueueOverwrite(q_tof, &measurement);
			}
		}
		else
		{
			task_print_error("ToF: measurement failed (%d)", status);
		}

		/* Release the buffers used by the measurement just processed so the sensor
		can begin the next one */
		VL53LX_ClearInterruptAndStartMeasurement(&tof_dev);
	}
}

/* FreeRTOS CLI Handler for the 'tof' command.

   'tof' prints one reading.  'tof <samples>' prints that many, one per
   completed measurement, so a hand moved in front of the sensor shows up as a
   changing distance.

   FreeRTOS CLI calls a handler again for as long as it returns pdTRUE, once per
   piece of output, so the burst is counted down across calls rather than
   printed from a loop inside one call.  A loop would hand the whole burst to
   the console print queue at once, and that queue drops what it cannot hold. */
static BaseType_t cli_handler_tof(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
	/* Carried across the calls that make up one burst */
	static uint32_t samples_requested;
	static uint32_t samples_remaining;
	static bool header_pending;

	tof_measurement_t measurement;
	char prefix[8];
	uint32_t sample_number;

	/* Check the write buffer is not NULL.  NOTE - for simplicity, this example
	assumes the write buffer length is adequate, so does not check for buffer
	overflows. */
	configASSERT(pcWriteBuffer);

	memset(pcWriteBuffer, 0x00, xWriteBufferLen);

	/* Nothing left over from a previous burst, so this call is a fresh command
	   and the sample count still has to be read out of it */
	if (samples_remaining == 0)
	{
		const char *pcParameter;
		BaseType_t xParameterStringLength;

		pcParameter = FreeRTOS_CLIGetParameter(
			pcCommandString,        /* The command string itself. */
			1,                      /* Return the 1st parameter. */
			&xParameterStringLength /* Store the parameter string length. */
		);

		if (pcParameter == NULL)
		{
			/* A bare 'tof' keeps its original meaning of a single reading */
			samples_requested = 1;
		}
		else
		{
			char param[8];
			char *end;
			long value;
			size_t length = (size_t)xParameterStringLength;

			/* The parameter is not terminated within the command string, it is
			   just a run of characters inside it, so copy it out first */
			if (length >= sizeof(param))
			{
				length = sizeof(param) - 1;
			}

			memcpy(param, pcParameter, length);
			param[length] = '\0';

			value = strtol(param, &end, 10);

			/* end lands on the terminator only if the whole parameter was a
			   number, so this rejects '5x' as well as 'x' */
			if ((*end != '\0') || (value <= 0))
			{
				sprintf(pcWriteBuffer,
						"Error... samples must be a positive number\n\r");

				return pdFALSE;
			}

			if (value > TOF_MAX_SAMPLES)
			{
				value = TOF_MAX_SAMPLES;
			}

			samples_requested = (uint32_t)value;
		}

		samples_remaining = samples_requested;

		/* Prompt before the first reading rather than after the last one, so
		   there is something to move a hand in response to */
		header_pending = (samples_requested > 1);
	}

	if (header_pending)
	{
		header_pending = false;

		sprintf(pcWriteBuffer, "Reading %u samples\n\r",
				(unsigned int)samples_requested);

		/* The readings themselves still have to follow */
		return pdTRUE;
	}

	/* Space the readings out.  The first one is not delayed, nothing has been
	   printed for the user to react to yet. */
	if (samples_remaining < samples_requested)
	{
		vTaskDelay(pdMS_TO_TICKS(TOF_SAMPLE_INTERVAL_MS));
	}

	if (xQueueReceive(q_tof, &measurement,
			pdMS_TO_TICKS(TOF_SAMPLE_TIMEOUT_MS)) != pdTRUE)
	{
		sprintf(pcWriteBuffer, "No measurement available\n\r");

		/* Give up on the rest of the burst, the sensor is not producing */
		samples_remaining = 0;

		return pdFALSE;
	}

	sample_number = (samples_requested - samples_remaining) + 1;
	samples_remaining--;

	/* Number the readings only when there is more than one of them */
	if (samples_requested > 1)
	{
		sprintf(prefix, "%2u. ", (unsigned int)sample_number);
	}
	else
	{
		prefix[0] = '\0';
	}

	if (measurement.valid)
	{
		sprintf(pcWriteBuffer, "%sDistance: %d mm\n\r",
				prefix, measurement.distance_mm);
	}
	else
	{
		sprintf(pcWriteBuffer, "%sNo target detected\n\r", prefix);
	}

	/* Ask to be called again while there are readings left to print */
	return (samples_remaining > 0) ? pdTRUE : pdFALSE;
}

/******************************************************************************/
/* Public Function Definitions                                                */
/******************************************************************************/
void task_tof_init(void)
{
	/* Create the Queue used to hold the most recent measurement */
  	q_tof = xQueueCreate(1, sizeof(tof_measurement_t));

	/* Register the CLI command */
	FreeRTOS_CLIRegisterCommand(&xTof);

	/* Create the task that will control the Time of Flight sensor */
	xTaskCreate(
		task_tof,
		"Task_ToF",
		configMINIMAL_STACK_SIZE * 4,
		NULL,
		configMAX_PRIORITIES - 6,
		NULL);
}
