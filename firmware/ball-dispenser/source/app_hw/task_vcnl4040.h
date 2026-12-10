/**
 * @file task_vcnl4040.h
 * @author James Park
 * @brief
 * Driver interface for the Vishay VCNL4040 proximity / ambient light sensor
 * used to detect a putter wave on the dynamic putting matt.
 *
 * @version 0.1
 * @date 2026-10-06
 *
 * @copyright Copyright (c) 2026
 *
 */
#ifndef __TASK_VCNL4040_H__
#define __TASK_VCNL4040_H__

#include "main.h"
#include "task_console.h"
#include "i2c.h"

/*****************************************************************************/
/* Hardware Configuration                                                    */
/*****************************************************************************/
/* The 7 bit I2C address of the VCNL4040.  The part has a single fixed address
   (datasheet, Digital Interface), so nothing on the bus may share it. */
#define VCNL_SUBORDINATE_ADDR	0x60

/* The module site that the VCNL4040 board is plugged into.

   NOTE: i2c.c brings up one cyhal_i2c_t for one module site, so this site must
   be the one passed to i2c_init() in main.c.  All three defines below have to
   be changed together when the board is moved to a different site.

   Site 0 is also where task_tof.h expects the Time of Flight board, and the two
   drivers claim the same two IO pins, so only one of them can be built into the
   application at a time. */
#define VCNL_MODULE_SITE	MODULE_SITE_0

/* INT (pin 6) drives IO.0 and is pulled up to V3P3 by R503.  The sensor pulls
   it low on an interrupt event and releases it when INT_Flag is read. */
#define VCNL_PIN_INT		MOD_0_PIN_IO_0

/* IO.1 drives the base of Q500 through R501, so a high level turns the
   transistor on and lights D500.  R502 holds the base low while the pin is
   still high impedance out of reset, so the LED cannot glitch on at boot. */
#define VCNL_PIN_LED		MOD_0_PIN_IO_1

/* Priority of the GPIO interrupt raised by the sensor.  This must be a lower
   priority (numerically greater) than configMAX_SYSCALL_INTERRUPT_PRIORITY
   because the handler calls a FreeRTOS FromISR function. */
#define INT_PRIORITY_VCNL	3

/*****************************************************************************/
/* VCNL4040 Register Map (datasheet Table 1)                                 */
/*****************************************************************************/
/* Every register is accessed as a 16 bit word.  The low byte and the high byte
   of a word are two separately named registers in the datasheet, so a single
   word write configures a pair of them. */
typedef enum
{
	VCNL_REG_ALS_CONF    = 0x00, /* L: ALS_CONF,  H: reserved   */
	VCNL_REG_ALS_THDH    = 0x01,
	VCNL_REG_ALS_THDL    = 0x02,
	VCNL_REG_PS_CONF12   = 0x03, /* L: PS_CONF1,  H: PS_CONF2   */
	VCNL_REG_PS_CONF3_MS = 0x04, /* L: PS_CONF3,  H: PS_MS      */
	VCNL_REG_PS_CANC     = 0x05,
	VCNL_REG_PS_THDL     = 0x06,
	VCNL_REG_PS_THDH     = 0x07,
	VCNL_REG_PS_DATA     = 0x08,
	VCNL_REG_ALS_DATA    = 0x09,
	VCNL_REG_WHITE_DATA  = 0x0A,
	VCNL_REG_INT_FLAG    = 0x0B, /* L: reserved,  H: INT_Flag   */
	VCNL_REG_ID          = 0x0C,
} vcnl4040_reg_t;

/* Value the ID register returns on a working part (datasheet Table 13, the
   0x86 LSB plus the 0x01 version code MSB).  Reading it back is the cheapest
   proof that the sensor is alive and the bus is wired correctly. */
#define VCNL_DEVICE_ID		0x0186

/* INT_Flag bits.  INT_Flag is the HIGH byte of register 0x0B, so the word read
   back has to be shifted down by 8 before these are applied. */
#define VCNL_INT_PS_IF_AWAY	(1u << 0) /* PS dropped below PS_THDL */
#define VCNL_INT_PS_IF_CLOSE	(1u << 1) /* PS rose above PS_THDH   */
#define VCNL_INT_ALS_IF_H	(1u << 4)
#define VCNL_INT_ALS_IF_L	(1u << 5)
#define VCNL_INT_PS_SPFLAG	(1u << 6) /* PS entered protection mode */

/*****************************************************************************/
/* Detection State                                                           */
/*****************************************************************************/
typedef enum
{
	VCNL_STATE_INIT,    /* sensor has not come up yet, LED off           */
	VCNL_STATE_ARMED,   /* LED on, waiting for a putter to arrive        */
	VCNL_STATE_WAVING,  /* LED off, the putter is in front of the sensor */
	VCNL_STATE_LOCKOUT, /* LED off, ball dispensing, ignoring the sensor */
	VCNL_STATE_FAILED,  /* the sensor could not be brought up            */
	VCNL_STATE_IN_PLAY, /* LED off, sensor ignored and stepper locked
	                       until the main board reports the putt ended   */
} vcnl4040_state_t;

/*****************************************************************************/
/* Inter-Task Communication                                                  */
/*****************************************************************************/
/* Requests handled by the hardware management task.  VCNL_REQ_INTERRUPT is
   posted by the GPIO ISR, VCNL_REQ_DISPENSE_DONE by the stepper task,
   VCNL_REQ_PUTT_ENDED by the BLE link or the putt_end command, and the rest
   come from the CLI. */
typedef enum
{
	VCNL_REQ_INTERRUPT,     /* the sensor asserted INT          */
	VCNL_REQ_READ_PROX,     /* read the PS data register        */
	VCNL_REQ_READ_ID,       /* read the device ID register      */
	VCNL_REQ_STATUS,        /* report the detection state       */
	VCNL_REQ_SET_THRESHOLD, /* write PS_THDL and PS_THDH        */
	VCNL_REQ_DISPENSE_DONE, /* the stepper finished a dispense  */
	VCNL_REQ_PUTT_ENDED,    /* the main board ended the putt    */
} vcnl4040_request_t;

typedef struct
{
	vcnl4040_request_t request;

	/* Supplied by the requester on VCNL_REQ_SET_THRESHOLD */
	uint16_t threshold_low;
	uint16_t threshold_high;

	/* Filled in by the task before the packet is returned */
	uint16_t value;
	vcnl4040_state_t state;
	uint32_t wave_count;
	bool valid;

	/* The queue the task returns the packet on.  A requester that wants an
	   answer MUST set this to an initialized queue. */
	QueueHandle_t return_queue;
} vcnl4040_packet_t;

/* Requests into the hardware management task */
extern QueueHandle_t q_vcnl4040_req;

/* Responses back to whoever asked for one */
extern QueueHandle_t q_vcnl4040_rsp;

void task_vcnl4040_init(void);

/* Called by the stepper task once the ball has been dispensed, so the sensor
   can be re-armed */
void vcnl4040_dispense_done(void);

/* Tells the sensor task the putt has been made or missed, so the LED, sensor
   and stepper can be unlocked.  Never blocks, so it is safe to call from the
   Bluetooth stack's callbacks.  Returns false if the request queue was full
   and the caller should retry. */
bool vcnl4040_putt_ended(void);

#endif
