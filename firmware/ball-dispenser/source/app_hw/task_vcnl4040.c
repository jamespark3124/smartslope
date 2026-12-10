/**
 * @file task_vcnl4040.c
 * @author James Park
 * @brief
 * The VCNL4040 proximity sensor is used to detect a putter being waved in
 * front of the ball ejector on the dynamic putting matt.
 *
 * The sensor is never polled.  Its proximity thresholds are programmed once at
 * startup and it drives its INT pin low on its own whenever the reading crosses
 * one of them.  That pin raises a GPIO interrupt, and the handler does nothing
 * but post a request onto the queue this task is blocked on.  The I2C traffic
 * needed to work out what happened runs in the task, not in the interrupt.
 *
 * A wave is therefore a pair of events: the putter arriving (PS rises above
 * PS_THDH) and the putter leaving (PS falls below PS_THDL).  The green LED
 * beside the sensor reports where the matt is in that cycle.  Lit means the
 * matt is armed and waiting to be waved at, dark means a wave is in progress or
 * a ball is still being dispensed.
 *
 * Each completed wave notifies the stepper task to dispense one ball and tells
 * the main board over BLE that a putt has started.  The sensor stays locked out
 * until the stepper reports that the dispense is done.  It then holds the putt
 * in play, with the LED dark, the sensor ignored and the stepper locked, until
 * the main board reports that the putt was made or missed.
 *
 * @version 0.1
 * @date 2026-10-06
 *
 * @copyright Copyright (c) 2026
 *
 */
#include "task_vcnl4040.h"
#include "task_stepper.h"
#include "ble_motion.h"

/*****************************************************************************/
/* Sensor Configuration                                                      */
/*****************************************************************************/
/* PS_CONF1 (low byte of 0x03)
     PS_Duty  7:6 = 00  IRED duty 1/40, the fastest response the part offers
     PS_PERS  5:4 = 00  interrupt on the first reading past a threshold
     PS_IT    3:1 = 111 8T integration, the most signal per measurement
     PS_SD    0   = 0   proximity sensor powered on */
#define VCNL_PS_CONF1		0x0E

/* PS_CONF2 (high byte of 0x03)
     PS_HD    3   = 1   16 bit proximity output
     PS_INT   1:0 = 11  interrupt when an object comes close OR moves away */
#define VCNL_PS_CONF2		0x0B

/* PS_CONF3 (low byte of 0x04)
     PS_MPS   6:5 = 11  8 IRED pulses per measurement, the most the part
                        offers, for range and SNR off a dark putter head
     PS_SMART_PERS 4 = 1 smart persistence, suppresses false triggers without
                        slowing the response down
     PS_AF    3   = 0   free running rather than host triggered
     PS_SC_EN 0   = 1   sunlight cancellation */
#define VCNL_PS_CONF3		0x71

/* PS_MS (high byte of 0x04)
     White_EN 7   = 0   white channel enabled, unused here
     PS_MS    6   = 0   normal interrupt operation.  This must NOT be the
                        proximity logic output mode, which would make INT a
                        level that mirrors near/far and never sets INT_Flag.
     LED_I    2:0 = 111 200 mA IRED drive, the maximum, for range */
#define VCNL_PS_MS		0x07

/* ALS_CONF (low byte of 0x00)
     ALS_SD   0   = 1   ambient light sensor shut down, the putter is detected
                        by the proximity channel alone */
#define VCNL_ALS_CONF		0x01

/* Proximity counts that mark a putter as present and as gone again.

   Measured on the bench with 'vcnl raw': 3 counts with nothing in front of the
   sensor, 172 counts with a hand held in front of it.  The high threshold is
   set well below that 172 so that a putter swung past at speed still trips it
   on a partial pass rather than only at the peak, and the low threshold sits
   between the two to give the hysteresis that stops a putter hovering near the
   threshold from rattling the interrupt.

   Re-measure these against the putter itself rather than a hand.  A chrome head
   reflects far more than skin and a matt black one far less, and the reading
   also falls off quickly with distance from the lens.

   Those bench numbers were taken at 100 mA / 4 pulses.  LED_I and PS_MPS have
   since been doubled each (about 4x the signal) to stretch the trigger range
   from ~2 cm to ~5 cm, so the baseline will also have risen; re-check it with
   'vcnl raw' and keep PS_THDL comfortably above the empty reading. */
#define VCNL_PS_THDH_DEFAULT	30
#define VCNL_PS_THDL_DEFAULT	15

/*****************************************************************************/
/* Detection Timing                                                          */
/*****************************************************************************/
/* How long a putter may sit in front of the sensor before the wave is written
   off.  Without this, a putter left resting in the beam would hold the LED off
   forever, because the away interrupt that ends the wave never arrives. */
#define VCNL_WAVE_TIMEOUT_MS	30000

/* The shortest time the sensor is ignored after a wave.  This swallows the
   second crossing that a backswing produces, so one wave can only ever eject
   one ball, even if the dispense finishes sooner. */
#define VCNL_LOCKOUT_MS		1000

/* The longest the sensor waits for the stepper to report a dispense done.  It
   only matters if that report never comes, so the matt cannot stay dark. */
#define VCNL_DISPENSE_TIMEOUT_MS	10000

/******************************************************************************/
/* Function Declarations                                                      */
/******************************************************************************/
static bool vcnl4040_write_reg(vcnl4040_reg_t reg, uint16_t value);

static bool vcnl4040_read_reg(vcnl4040_reg_t reg, uint16_t *value);

static bool vcnl4040_sensor_init(void);

static void vcnl4040_int_handler(void *handler_arg, cyhal_gpio_event_t event);

static void vcnl4040_set_led(bool on);

static void vcnl4040_enter_state(vcnl4040_state_t state, uint32_t timeout_ms);

static void vcnl4040_handle_interrupt(void);

static void vcnl4040_end_lockout(void);

static void vcnl4040_handle_putt_ended(void);

static void task_vcnl4040(void *param);

static BaseType_t cli_handler_vcnl(
	char *pcWriteBuffer,
	size_t xWriteBufferLen,
	const char *pcCommandString);

static BaseType_t cli_handler_putt_end(
	char *pcWriteBuffer,
	size_t xWriteBufferLen,
	const char *pcCommandString);

/******************************************************************************/
/* Global Variables                                                           */
/******************************************************************************/
/* Requests into the hardware management task */
QueueHandle_t q_vcnl4040_req;

/* Responses back to whoever asked for one */
QueueHandle_t q_vcnl4040_rsp;

/* Where the matt is in the arm / wave / reload cycle */
static vcnl4040_state_t vcnl_state = VCNL_STATE_INIT;

/* When the current state was entered, and how long it is allowed to last.  The
   two are kept as a start plus a length rather than as a deadline so that the
   arithmetic below stays correct when the tick count wraps. */
static TickType_t vcnl_state_start;
static TickType_t vcnl_state_timeout;

/* Details of the wave currently in progress */
static TickType_t vcnl_wave_start;
static uint16_t vcnl_wave_counts;

/* Number of complete waves published since reset */
static uint32_t vcnl_wave_count;

/* True from a wave being handed to the stepper until it reports back */
static bool vcnl_dispense_pending;

/* True from a completed wave until the putt ends.  The matt only waits for the
   main board while this is set. */
static bool vcnl_putt_active;

/* Set when the putt ends while the ball is still being dispensed, so the matt
   arms as soon as the lockout is over instead of waiting in play */
static bool vcnl_putt_ended_early;

/* Edges seen on the INT pin, counted in the ISR, and the flags carried by the
   most recent one.  A high edge count with a wave count that is not moving says
   the sensor is interrupting about something the wave state machine ignores. */
static volatile uint32_t vcnl_int_count;
static volatile uint8_t vcnl_last_flags;

/* The HAL keeps a pointer to this, so it has to outlive the registration */
static cyhal_gpio_callback_data_t vcnl_int_callback_data =
	{
		.callback = vcnl4040_int_handler,
		.callback_arg = NULL,
};

/* The CLI command definition for the vcnl command */
static const CLI_Command_Definition_t cmd_vcnl =
	{
		"vcnl",                                      /* command text */
		"\r\nvcnl [raw|id|thd <low> <high>]\r\n",    /* command help text */
		cli_handler_vcnl,                            /* The function to run. */
		-1                                           /* Variable parameters */
};

/* Ends the putt by hand, for bench testing or if the main board never says so */
static const CLI_Command_Definition_t cmd_putt_end =
	{
		"putt_end",
		"\r\nputt_end\r\n",
		cli_handler_putt_end,
		0
};

/******************************************************************************/
/* Static Function Definitions                                                */
/******************************************************************************/

/** Write one 16 bit register on the VCNL4040
 *
 * Every register is a word.  The low data byte is sent ahead of the high data
 * byte (datasheet Fig. 2).
 *
 * @param reg The command code to write
 * @param value The 16 bit value to be written
 * @return true if the transaction completed
 */
static bool vcnl4040_write_reg(vcnl4040_reg_t reg, uint16_t value)
{
	cy_rslt_t rslt;
	uint8_t write_buffer[3];

	write_buffer[0] = (uint8_t)reg;
	write_buffer[1] = (uint8_t)(value & 0x00FF); /* data byte low  */
	write_buffer[2] = (uint8_t)(value >> 8);     /* data byte high */

	/* There may be multiple I2C devices on the same bus, so we must take
	   the semaphore used to ensure mutual exclusion before we begin any
	   I2C transactions */
	xSemaphoreTake(Semaphore_I2C, portMAX_DELAY);

	rslt = cyhal_i2c_master_write(
		&i2c_master_obj,       // I2C Object
		VCNL_SUBORDINATE_ADDR, // I2C Address
		write_buffer,          // Array of data to write
		3,                     // Number of bytes to write
		0,                     // Block until completed
		true);                 // Generate Stop Condition

	/* Give up control of the I2C bus */
	xSemaphoreGive(Semaphore_I2C);

	if (rslt != CY_RSLT_SUCCESS)
	{
		task_print_error("VCNL: write to reg 0x%02X failed", (unsigned int)reg);
		return false;
	}

	return true;
}

/** Read one 16 bit register on the VCNL4040
 *
 * The command code is written without a stop condition, then the two data
 * bytes are read back low byte first (datasheet Fig. 3).
 *
 * @param reg The command code to read
 * @param value Where the 16 bit result is stored
 * @return true if the transaction completed
 */
static bool vcnl4040_read_reg(vcnl4040_reg_t reg, uint16_t *value)
{
	cy_rslt_t rslt;
	uint8_t write_buffer[1];
	uint8_t read_buffer[2];

	write_buffer[0] = (uint8_t)reg;

	/* The semaphore is held across both halves of the transaction.  A repeated
	   start read is one atomic operation, so no other task may address a
	   different device in between. */
	xSemaphoreTake(Semaphore_I2C, portMAX_DELAY);

	/* Send the command code, do not generate a stop condition.  This will
	   result in a restart condition. */
	rslt = cyhal_i2c_master_write(
		&i2c_master_obj,       // I2C Object
		VCNL_SUBORDINATE_ADDR, // I2C Address
		write_buffer,          // Array of data to write
		1,                     // Number of bytes to write
		0,                     // Block until completed
		false);                // Do NOT generate Stop Condition

	if (rslt == CY_RSLT_SUCCESS)
	{
		rslt = cyhal_i2c_master_read(
			&i2c_master_obj,       // I2C Object
			VCNL_SUBORDINATE_ADDR, // I2C Address
			read_buffer,           // Read Buffer
			2,                     // Number of bytes to read
			0,                     // Block until completed
			true);                 // Generate Stop Condition
	}

	/* Give up control of the I2C bus */
	xSemaphoreGive(Semaphore_I2C);

	if (rslt != CY_RSLT_SUCCESS)
	{
		task_print_error("VCNL: read of reg 0x%02X failed", (unsigned int)reg);
		*value = 0;
		return false;
	}

	*value = (uint16_t)read_buffer[0] | ((uint16_t)read_buffer[1] << 8);

	return true;
}

/** Drive the green ready LED
 *
 * The schematic has a high level on IO.1 lighting D500, but on the built board
 * the LED lights when IO.1 is low, so the level is inverted here.
 *
 * @param on true to light the LED
 */
static void vcnl4040_set_led(bool on)
{
	cyhal_gpio_write(VCNL_PIN_LED, on ? 0 : 1);
}

/** Move the matt into a new state and set the LED to match
 *
 * Keeping the LED here is what guarantees it can only ever be lit in
 * VCNL_STATE_ARMED, rather than relying on every transition to remember.
 *
 * @param state The state being entered
 * @param timeout_ms How long the state may last, 0 if it waits indefinitely
 */
static void vcnl4040_enter_state(vcnl4040_state_t state, uint32_t timeout_ms)
{
	vcnl_state = state;
	vcnl_state_start = xTaskGetTickCount();
	vcnl_state_timeout = pdMS_TO_TICKS(timeout_ms);

	/* A lit LED means the matt is armed and means nothing else */
	vcnl4040_set_led(state == VCNL_STATE_ARMED);
}

/** Bring the sensor up and arm it
 *
 * The VCNL4040 has no reset pin and holds its configuration as long as it has
 * power, so a warm restart of the MCU leaves it configured by the previous run.
 * Every register this driver depends on is therefore written explicitly rather
 * than left at its reset default.
 *
 * @return true if the sensor answered and was configured
 */
static bool vcnl4040_sensor_init(void)
{
	uint16_t id;
	uint16_t flags;

	/* Reading back the ID proves the part is powered, addressed correctly and
	   that the bus is wired to the site this driver was built for */
	if (!vcnl4040_read_reg(VCNL_REG_ID, &id))
	{
		return false;
	}

	if (id != VCNL_DEVICE_ID)
	{
		task_print_error("VCNL: wrong device id 0x%04X", (unsigned int)id);
		return false;
	}

	/* Ambient light channel stays shut down, the putter is detected by the
	   proximity channel */
	if (!vcnl4040_write_reg(VCNL_REG_ALS_CONF, VCNL_ALS_CONF))
	{
		return false;
	}

	/* No cover glass compensation.  If one is fitted later, the crosstalk it
	   reflects back is subtracted here instead of being dialed out of the
	   thresholds. */
	if (!vcnl4040_write_reg(VCNL_REG_PS_CANC, 0x0000))
	{
		return false;
	}

	/* Thresholds have to be in place before the interrupt is enabled, or the
	   first crossing would be measured against the 0x0000 defaults and fire
	   immediately */
	if (!vcnl4040_write_reg(VCNL_REG_PS_THDL, VCNL_PS_THDL_DEFAULT))
	{
		return false;
	}

	if (!vcnl4040_write_reg(VCNL_REG_PS_THDH, VCNL_PS_THDH_DEFAULT))
	{
		return false;
	}

	if (!vcnl4040_write_reg(VCNL_REG_PS_CONF3_MS,
			(uint16_t)((VCNL_PS_MS << 8) | VCNL_PS_CONF3)))
	{
		return false;
	}

	/* Written last because it is the write that powers the proximity sensor up
	   and enables its interrupt */
	if (!vcnl4040_write_reg(VCNL_REG_PS_CONF12,
			(uint16_t)((VCNL_PS_CONF2 << 8) | VCNL_PS_CONF1)))
	{
		return false;
	}

	/* Reading INT_Flag clears any event left over from a previous run and
	   releases the INT pin, so the pin is high before the edge interrupt is
	   enabled below */
	if (!vcnl4040_read_reg(VCNL_REG_INT_FLAG, &flags))
	{
		return false;
	}

	/* The sensor drives INT low and holds it there until INT_Flag is read, so
	   one falling edge is raised per event.  The pin has an external 10k pull
	   up to V3P3 (R503), so no internal pull is needed. */
	cyhal_gpio_register_callback(VCNL_PIN_INT, &vcnl_int_callback_data);

	cyhal_gpio_enable_event(
		VCNL_PIN_INT,
		CYHAL_GPIO_IRQ_FALL,
		INT_PRIORITY_VCNL,
		true);

	return true;
}

/** GPIO interrupt handler for the sensor INT pin
 *
 * Reaching the sensor means I2C transactions, which may block, so none of that
 * can happen here.  The handler only tells the task that something happened.
 *
 * @param handler_arg Unused
 * @param event The GPIO event that fired
 */
static void vcnl4040_int_handler(void *handler_arg, cyhal_gpio_event_t event)
{
	BaseType_t xHigherPriorityTaskWoken = pdFALSE;
	vcnl4040_packet_t packet;

	/* Suppress warnings for unused parameters */
	(void)handler_arg;
	(void)event;

	vcnl_int_count++;

	packet.request = VCNL_REQ_INTERRUPT;
	packet.return_queue = NULL;

	/* A full queue means the task is already holding unprocessed events, so
	   nothing is gained by waiting here and the event is dropped */
	xQueueSendFromISR(q_vcnl4040_req, &packet, &xHigherPriorityTaskWoken);

	portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
}

/** Work out what the sensor interrupted about and advance the wave state
 *
 * Reading INT_Flag is what clears the event inside the sensor and releases the
 * INT pin, so this runs on every interrupt no matter which state the matt is
 * in.  Skipping the read in a state that does not care would leave the pin low
 * and the sensor would never interrupt again.
 */
static void vcnl4040_handle_interrupt(void)
{
	uint16_t int_flag;
	uint8_t flags;

	if (!vcnl4040_read_reg(VCNL_REG_INT_FLAG, &int_flag))
	{
		return;
	}

	/* INT_Flag is the high byte of the word */
	flags = (uint8_t)(int_flag >> 8);

	vcnl_last_flags = flags;

	/* Both flags can be set in a single read.  A putter swung at speed can
	   arrive and leave inside one pass of this task, and the two ifs below
	   handle that as a complete, very short wave. */
	if ((vcnl_state == VCNL_STATE_ARMED) && (flags & VCNL_INT_PS_IF_CLOSE))
	{
		/* The putter has arrived.  The LED goes dark for the duration of the
		   motion. */
		vcnl_wave_start = xTaskGetTickCount();

		vcnl4040_enter_state(VCNL_STATE_WAVING, VCNL_WAVE_TIMEOUT_MS);

		/* Record what the putter actually read, which is what the thresholds
		   have to be calibrated against */
		if (!vcnl4040_read_reg(VCNL_REG_PS_DATA, &vcnl_wave_counts))
		{
			vcnl_wave_counts = 0;
		}
	}

	if ((vcnl_state == VCNL_STATE_WAVING) && (flags & VCNL_INT_PS_IF_AWAY))
	{
		/* The putter has left, so the wave is complete */
		vcnl_wave_count++;

		/* Every wave puts a putt in play.  The LED stays dark, the sensor is
		   ignored and the stepper is locked until the main board or the
		   putt_end command ends it, whether or not the start message got out. */
		vcnl_putt_active = true;
		vcnl_putt_ended_early = false;

		/* Tell the main board a putt has started */
		if (!ble_motion_submit())
		{
			task_print_warning("VCNL: putt start not sent over BLE, "
					"use putt_end if the main board never ends it");
		}

		/* Ask the stepper for one ball.  Only one wave can be in flight,
		   because the sensor is ignored until the putt ends.  The lock is sent
		   after the dispense so this ball still comes out. */
		vcnl_dispense_pending = true;
		stepper_dispense();
		stepper_set_locked(true);

		/* The LED stays dark through the lockout so the player is not invited
		   to wave again while the ball is still being dispensed */
		vcnl4040_enter_state(VCNL_STATE_LOCKOUT, VCNL_DISPENSE_TIMEOUT_MS);
	}
}

/** Leave the lockout once the dispense and backswing window are over
 *
 * If a putt is in play the matt waits for the main board, otherwise it arms.
 */
static void vcnl4040_end_lockout(void)
{
	if (vcnl_putt_active && !vcnl_putt_ended_early)
	{
		task_print_info("VCNL: putt in play, waiting for it to end");

		/* No timeout.  Only the main board or putt_end ends a putt. */
		vcnl4040_enter_state(VCNL_STATE_IN_PLAY, 0);
		return;
	}

	vcnl_putt_active = false;
	vcnl_putt_ended_early = false;
	stepper_set_locked(false);
	vcnl4040_enter_state(VCNL_STATE_ARMED, 0);
}

/** The main board reported the putt was made or missed */
static void vcnl4040_handle_putt_ended(void)
{
	if (!vcnl_putt_active)
	{
		task_print_info("VCNL: putt end ignored, no putt in play");
		return;
	}

	if (vcnl_state == VCNL_STATE_IN_PLAY)
	{
		task_print_info("VCNL: putt ended, armed");

		vcnl_putt_active = false;
		stepper_set_locked(false);
		vcnl4040_enter_state(VCNL_STATE_ARMED, 0);
	}
	else
	{
		/* The ball is still coming out.  Arm when the lockout ends rather than
		   cut the backswing window short. */
		vcnl_putt_ended_early = true;
	}
}

/**
 * @brief
 * Task used to monitor the reception of command packets sent to the VCNL4040,
 * and to run the arm / wave / reload cycle in response to the sensor interrupt.
 *
 * @param param
 * Unused
 */
static void task_vcnl4040(void *param)
{
	vcnl4040_packet_t packet;

	/* Suppress warning for unused parameter */
	(void)param;

	if (!vcnl4040_sensor_init())
	{
		task_print_error("VCNL: sensor init failed");

		/* The LED stays off, which is the signal that the matt is not ready
		   to be waved at */
		vcnl4040_enter_state(VCNL_STATE_FAILED, 0);
	}
	else
	{
		task_print_info("VCNL: armed");

		vcnl4040_enter_state(VCNL_STATE_ARMED, 0);
	}

	while (1)
	{
		TickType_t wait = portMAX_DELAY;

		/* Two of the states give up after a while, so in those the wait is only
		   as long as the time left on the deadline.  Everywhere else the task
		   blocks until the sensor or the console has something to say. */
		if ((vcnl_state == VCNL_STATE_WAVING) ||
			(vcnl_state == VCNL_STATE_LOCKOUT))
		{
			/* Unsigned subtraction wraps the same way the tick count does, so
			   the elapsed time stays right across a tick counter overflow */
			TickType_t elapsed = xTaskGetTickCount() - vcnl_state_start;

			wait = (elapsed < vcnl_state_timeout) ?
					(vcnl_state_timeout - elapsed) : 0;
		}

		if (xQueueReceive(q_vcnl4040_req, &packet, wait) != pdTRUE)
		{
			/* Nothing arrived before the deadline */
			if (vcnl_state == VCNL_STATE_WAVING)
			{
				/* Something is parked in front of the sensor rather than being
				   waved past it.  No wave is published, but the matt has to
				   come back on its own or it is stuck here. */
				task_print_warning("VCNL: wave timed out");

				vcnl4040_enter_state(VCNL_STATE_LOCKOUT, VCNL_LOCKOUT_MS);
			}
			else if (vcnl_state == VCNL_STATE_LOCKOUT)
			{
				if (vcnl_dispense_pending)
				{
					/* The stepper never answered.  Move on anyway rather than
					   leave the matt dead. */
					task_print_warning("VCNL: dispense timed out");
					vcnl_dispense_pending = false;
				}

				vcnl4040_end_lockout();
			}

			continue;
		}

		switch (packet.request)
		{
		case VCNL_REQ_INTERRUPT:
			vcnl4040_handle_interrupt();
			break;

		case VCNL_REQ_DISPENSE_DONE:
			if ((vcnl_state == VCNL_STATE_LOCKOUT) && vcnl_dispense_pending)
			{
				/* Shrink the lockout down to its minimum.  If that has already
				   passed the next wait is zero and the matt arms straight away,
				   otherwise the backswing window is still honoured. */
				vcnl_dispense_pending = false;
				vcnl_state_timeout = pdMS_TO_TICKS(VCNL_LOCKOUT_MS);
			}
			break;

		case VCNL_REQ_PUTT_ENDED:
			vcnl4040_handle_putt_ended();
			break;

		case VCNL_REQ_READ_PROX:
			packet.valid = vcnl4040_read_reg(VCNL_REG_PS_DATA, &packet.value);
			break;

		case VCNL_REQ_READ_ID:
			packet.valid = vcnl4040_read_reg(VCNL_REG_ID, &packet.value);
			break;

		case VCNL_REQ_SET_THRESHOLD:
			packet.valid =
				vcnl4040_write_reg(VCNL_REG_PS_THDL, packet.threshold_low) &&
				vcnl4040_write_reg(VCNL_REG_PS_THDH, packet.threshold_high);
			break;

		case VCNL_REQ_STATUS:
		default:
			/* The interrupt count rides back in the value field, nothing else
			   uses it on a status request */
			packet.value = (uint16_t)vcnl_int_count;
			packet.valid = true;
			break;
		}

		/* Report the state alongside every answer, it costs nothing and the
		   console command prints it */
		packet.state = vcnl_state;
		packet.wave_count = vcnl_wave_count;

		/*
		 * Send the data back to the task that requested it.
		 *
		 * The task that requests the data MUST be sure to set the return_queue
		 * field of the struct to an initialized queue.  The ISR leaves it NULL
		 * because an interrupt is not waiting for an answer.
		 */
		if (packet.return_queue != NULL)
		{
			xQueueSend(packet.return_queue, &packet, portMAX_DELAY);
		}
	}
}

/**
 * @brief
 * FreeRTOS CLI Handler for the 'vcnl' command.
 *
 *   vcnl                   report the detection state and wave count
 *   vcnl raw               read the proximity register, used to set thresholds
 *   vcnl id                read the device ID, used to prove the bus works
 *   vcnl thd <low> <high>  set the proximity thresholds
 *
 * @param pcWriteBuffer
 * Array used to return a string to the CLI parser
 * @param xWriteBufferLen
 * The length of the write buffer
 * @param pcCommandString
 * The list of parameters entered by the user
 * @return BaseType_t
 * pdFALSE, the command produces all of its output in one pass.
 */
static BaseType_t cli_handler_vcnl(
	char *pcWriteBuffer,
	size_t xWriteBufferLen,
	const char *pcCommandString)
{
	vcnl4040_packet_t packet;
	const char *pcParameter;
	BaseType_t xParameterStringLength;

	/* Check the write buffer is not NULL.  NOTE - for simplicity, this example
	assumes the write buffer length is adequate, so does not check for buffer
	overflows. */
	configASSERT(pcWriteBuffer);

	memset(pcWriteBuffer, 0x00, xWriteBufferLen);

	packet.request = VCNL_REQ_STATUS;
	packet.threshold_low = 0;
	packet.threshold_high = 0;

	/* Obtain the parameter string. */
	pcParameter = FreeRTOS_CLIGetParameter(
		pcCommandString,        /* The command string itself. */
		1,                      /* Return the 1st parameter. */
		&xParameterStringLength /* Store the parameter string length. */
	);

	if (pcParameter != NULL)
	{
		/* The parameter is not terminated within the command string, it is just
		   a run of characters inside it, so copy it out before comparing */
		strncat(pcWriteBuffer, pcParameter, xParameterStringLength);

		if (strcmp(pcWriteBuffer, "raw") == 0)
		{
			packet.request = VCNL_REQ_READ_PROX;
		}
		else if (strcmp(pcWriteBuffer, "id") == 0)
		{
			packet.request = VCNL_REQ_READ_ID;
		}
		else if (strcmp(pcWriteBuffer, "thd") == 0)
		{
			char *end;
			long low;
			long high;

			packet.request = VCNL_REQ_SET_THRESHOLD;

			/* Both thresholds are required, and the low one has to sit below
			   the high one or there is no hysteresis left to debounce with */
			memset(pcWriteBuffer, 0x00, xWriteBufferLen);
			pcParameter = FreeRTOS_CLIGetParameter(pcCommandString, 2,
					&xParameterStringLength);

			if (pcParameter == NULL)
			{
				sprintf(pcWriteBuffer, "Error... thd needs <low> <high>\n\r");
				return pdFALSE;
			}

			strncat(pcWriteBuffer, pcParameter, xParameterStringLength);
			low = strtol(pcWriteBuffer, &end, 10);

			if ((*end != '\0') || (low < 0) || (low > 65535))
			{
				memset(pcWriteBuffer, 0x00, xWriteBufferLen);
				sprintf(pcWriteBuffer, "Error... invalid low threshold\n\r");
				return pdFALSE;
			}

			memset(pcWriteBuffer, 0x00, xWriteBufferLen);
			pcParameter = FreeRTOS_CLIGetParameter(pcCommandString, 3,
					&xParameterStringLength);

			if (pcParameter == NULL)
			{
				sprintf(pcWriteBuffer, "Error... thd needs <low> <high>\n\r");
				return pdFALSE;
			}

			strncat(pcWriteBuffer, pcParameter, xParameterStringLength);
			high = strtol(pcWriteBuffer, &end, 10);

			if ((*end != '\0') || (high <= low) || (high > 65535))
			{
				memset(pcWriteBuffer, 0x00, xWriteBufferLen);
				sprintf(pcWriteBuffer, "Error... high must exceed low\n\r");
				return pdFALSE;
			}

			packet.threshold_low = (uint16_t)low;
			packet.threshold_high = (uint16_t)high;
		}
		else
		{
			memset(pcWriteBuffer, 0x00, xWriteBufferLen);
			sprintf(pcWriteBuffer, "Error... invalid parameter\n\r");
			return pdFALSE;
		}
	}

	memset(pcWriteBuffer, 0x00, xWriteBufferLen);

	/* Indicate which queue to return the data to */
	packet.return_queue = q_vcnl4040_rsp;

	/* Send the packet to the vcnl4040 request queue */
	xQueueSend(q_vcnl4040_req, &packet, portMAX_DELAY);

	/* Wait for the data to be returned */
	xQueueReceive(q_vcnl4040_rsp, &packet, portMAX_DELAY);

	if (!packet.valid)
	{
		sprintf(pcWriteBuffer, "Sensor did not respond\n\r");
	}
	else if (packet.request == VCNL_REQ_READ_PROX)
	{
		sprintf(pcWriteBuffer, "Proximity: %u counts\n\r",
				(unsigned int)packet.value);
	}
	else if (packet.request == VCNL_REQ_READ_ID)
	{
		sprintf(pcWriteBuffer, "Device ID: 0x%04X\n\r",
				(unsigned int)packet.value);
	}
	else if (packet.request == VCNL_REQ_SET_THRESHOLD)
	{
		sprintf(pcWriteBuffer, "Thresholds set to %u / %u\n\r",
				(unsigned int)packet.threshold_low,
				(unsigned int)packet.threshold_high);
	}
	else
	{
		const char *state;

		switch (packet.state)
		{
		case VCNL_STATE_ARMED:
			state = "armed";
			break;

		case VCNL_STATE_WAVING:
			state = "wave in progress";
			break;

		case VCNL_STATE_LOCKOUT:
			state = "dispensing";
			break;

		case VCNL_STATE_FAILED:
			state = "sensor failed";
			break;

		case VCNL_STATE_IN_PLAY:
			state = "putt in play";
			break;

		default:
			state = "starting";
			break;
		}

		sprintf(pcWriteBuffer, "%s, %u waves, %u ints, flags 0x%02X\n\r",
				state,
				(unsigned int)packet.wave_count,
				(unsigned int)packet.value,
				(unsigned int)vcnl_last_flags);
	}

	/* Indicate that the command has completed */
	return pdFALSE;
}

/** FreeRTOS CLI Handler for the 'putt_end' command */
static BaseType_t cli_handler_putt_end(
	char *pcWriteBuffer,
	size_t xWriteBufferLen,
	const char *pcCommandString)
{
	(void)pcCommandString;
	configASSERT(pcWriteBuffer);

	snprintf(pcWriteBuffer, xWriteBufferLen,
			vcnl4040_putt_ended() ? "Putt end sent\n\r" :
			"Sensor queue full, retry\n\r");

	return pdFALSE;
}

/******************************************************************************/
/* Public Function Definitions                                                */
/******************************************************************************/

/**
 * @brief
 * Tells the VCNL4040 task that the putt has ended.  Never blocks, because the
 * BLE stack calls this from its own callback.
 *
 * @return true if the request was queued
 */
bool vcnl4040_putt_ended(void)
{
	vcnl4040_packet_t packet;

	packet.request = VCNL_REQ_PUTT_ENDED;
	packet.return_queue = NULL;

	return xQueueSend(q_vcnl4040_req, &packet, 0) == pdTRUE;
}

/**
 * @brief
 * Tells the VCNL4040 task that the stepper has finished dispensing a ball, so
 * the matt can be re-armed.  Called from task context.
 */
void vcnl4040_dispense_done(void)
{
	vcnl4040_packet_t packet;

	packet.request = VCNL_REQ_DISPENSE_DONE;
	packet.return_queue = NULL;

	xQueueSend(q_vcnl4040_req, &packet, portMAX_DELAY);
}

/**
 * @brief
 * Initializes software and hardware resources related to the operation of the
 * VCNL4040.  This function expects that the I2C bus has already been
 * initialized prior to the start of FreeRTOS.
 *
 * The sensor itself is configured from inside the task rather than here, since
 * that needs I2C transactions and the bus may not be used until the scheduler
 * is running.
 */
void task_vcnl4040_init(void)
{
	cy_rslt_t rslt;

	/* Queue used to send requests to the VCNL4040 task.  It holds more than one
	   entry because the sensor interrupt and a console command can arrive
	   together. */
	q_vcnl4040_req = xQueueCreate(4, sizeof(vcnl4040_packet_t));

	q_vcnl4040_rsp = xQueueCreate(1, sizeof(vcnl4040_packet_t));

	/* The green LED starts dark and is lit by the task once the sensor has
	   been configured, so a lit LED always means the matt is really armed.
	   The LED lights on a low level, so dark is a high level. */
	rslt = cyhal_gpio_init(
		VCNL_PIN_LED,
		CYHAL_GPIO_DIR_OUTPUT,
		CYHAL_GPIO_DRIVE_STRONG,
		1);

	if (rslt != CY_RSLT_SUCCESS)
	{
		task_print_error("VCNL: LED pin init failed");
	}

	/* INT is driven low by the sensor and pulled back up by R503, so the pin is
	   a plain input with no internal pull.  The edge interrupt is not enabled
	   until the task has configured the sensor. */
	rslt = cyhal_gpio_init(
		VCNL_PIN_INT,
		CYHAL_GPIO_DIR_INPUT,
		CYHAL_GPIO_DRIVE_NONE,
		1);

	if (rslt != CY_RSLT_SUCCESS)
	{
		task_print_error("VCNL: INT pin init failed");
	}

	/* Register the CLI command */
	FreeRTOS_CLIRegisterCommand(&cmd_vcnl);
	FreeRTOS_CLIRegisterCommand(&cmd_putt_end);

	/* Create the task that will control the VCNL4040.  It runs above the other
	   device tasks so that a wave is turned into an ejector request promptly. */
	xTaskCreate(
		task_vcnl4040,
		"Task_VCNL4040",
		configMINIMAL_STACK_SIZE * 2,
		NULL,
		configMAX_PRIORITIES - 5,
		NULL);
}
