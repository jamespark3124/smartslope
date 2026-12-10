/**
 * @file task_loadcell.h
 * @brief FreeRTOS task + CLI for a Nuvoton NAU7802 24-bit load cell ADC (I2C) on PSoC 6.
 */
#ifndef TASK_LOADCELL_H_
#define TASK_LOADCELL_H_

#include "main.h"          /* same umbrella header main.c uses (FreeRTOS, cyhal, CLI) */
#include "i2c.h"
#include <stdint.h>
#include <stdbool.h>

/* ---- I2C ---------------------------------------------------------------- */
/* The NAU7802 sits on the shared SCB1 bus (PIN_I2C_SCL/SDA), on the remote side
 * of the PCA9615 differential buffer. The PCA9615 is transparent to firmware:
 * no address, no registers, so the chip is addressed exactly as if it were
 * local. Only 4 wires reach the load cell board: VDD, GND, SCL, SDA (as
 * DSCL+/- and DSDA+/- pairs across the cable). DRDY is not used; the task
 * polls PU_CTRL.CR instead. Bus speed/semaphore come from i2c.c. */
#define LC_I2C_ADDR         0x2Au               /* fixed 7-bit address (datasheet 1.9.2) */
#define LC_I2C_TIMEOUT_MS   50u                 /* HAL transfer timeout */
#define LC_I2C_LOCK_MS      500u                /* max wait for Semaphore_I2C; the OLED
                                                   holds it for a full frame (~100 ms) */
#define LC_I2C_RETRIES      3u                  /* attempts per transfer (long cable) */

/* ---- NAU7802 configuration --------------------------------------------- */
/* PGA gain code (CTRL1[2:0]): 0=x1 1=x2 2=x4 3=x8 4=x16 5=x32 6=x64 7=x128 */
#define LC_GAIN_CODE        7u
/* Sample rate code (CTRL2[6:4]): 0=10SPS 1=20SPS 2=40SPS 3=80SPS 7=320SPS */
#define LC_RATE_CODE        3u
/* On-chip LDO that powers AVDD / the load cell (CTRL1[5:3]):
 * 7=2.4V 6=2.7V 5=3.0V 4=3.3V 3=3.6V 2=3.9V 1=4.2V 0=4.5V
 * NOTE: datasheet says DVDD must be >= 0.3 V above the LDO setting. */
#define LC_LDO_CODE         5u   /* 3.0 V: OK with a 3.3 V DVDD at the remote end */

/* ---- Task behaviour ----------------------------------------------------- */
#define LC_POLL_MS          10      /* how often the task checks for a ready sample */
#define LC_AVG_SAMPLES      8       /* moving average length: 100 ms at 80 SPS      */
#define LC_CAL_SAMPLES      80      /* samples averaged for tare / calibration      */
#define LC_TIMEOUT_MS       1000    /* max wait for a conversion                    */
#define LC_PRINT_MS         500     /* periodic debug print period, 0 = disabled    */
/* Ball detection, measured on hardware (2026-12-06): one ball moves the reading
 * about 17,000 counts UP (85.5k -> 102.5k, with ~+2k overshoot on impact and
 * ~+/-250 counts of noise). Only one ball is putted at a time, so any lasting
 * rise of more than LC_BALL_THRESHOLD is a made putt; there is no upper limit. Detection
 * works on the sign-corrected reading relative to a moving baseline, so balls
 * already in the cup and slow drift do not matter. If a ball ever reads
 * negative (cell rewired), change LC_BALL_SIGN to -1. */
#define LC_BALL_SIGN        (1)     /* -1 if weight decreases the raw reading       */
#define LC_BALL_THRESHOLD   2000    /* a rise of more than this = putt made         */
#define LC_DRIFT_BAND       1000    /* smaller changes are drift, not a ball; the
                                       baseline follows them 1 count per sample     */
/* Consecutive samples (80/s) needed to accept a ball, about 150 ms. Must exceed
 * LC_AVG_SAMPLES so a heavier load ramping through the average is not a ball. */
#define LC_BALL_CONFIRM     12
/* Removing balls is not urgent, and a bounce must not look like a removal. */
#define LC_DROP_CONFIRM     40
#define LC_STALE_MS         1000u   /* no sample for this long = cell not working   */

typedef enum
{
    LC_CMD_TARE,
    LC_CMD_CAL,
    LC_CMD_SET_SCALE
} loadcell_cmd_t;

typedef struct
{
    loadcell_cmd_t cmd;
    float          value;   /* known weight for CAL, counts-per-unit for SET_SCALE */
} loadcell_msg_t;

extern QueueHandle_t q_loadcell;

/** Register CLI commands, create the queue and task.
 *  i2c_init() must already have been called (main.c does this).
 *  Returns pdPASS on success. */
BaseType_t task_loadcell_init(void);

/** Latest filtered raw reading (signed 24-bit value). */
int32_t task_loadcell_get_raw(void);

/** Latest weight in calibrated units. Returns false until the first sample arrives. */
bool    task_loadcell_get_weight(float *weight);

/** True while samples are arriving, i.e. a ball in the cup would be noticed. */
bool    task_loadcell_is_live(void);

#endif /* TASK_LOADCELL_H_ */