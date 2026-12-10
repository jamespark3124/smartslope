#ifndef __TASK_STEPPER_H__
#define __TASK_STEPPER_H__

#include "main.h"
#include "ece453_pins.h"

/* The DRV8428 board sits on module site 1.  It cannot share site 0 with the
   VCNL4040, because the site 0 SPI MOSI/MISO pins are the same P10_0/P10_1
   pins that carry the site 0 I2C bus. */
#define PIN_STEP              MOD_1_PIN_SPI_MOSI
#define PIN_DIR               MOD_1_PIN_SPI_MISO
#define PIN_SLEEP_N           MOD_1_PIN_SPI_SCLK
#define PIN_ENABLE            MOD_1_PIN_SPI_CS_N

#define STEPS_PER_REV         200

/* One ball dispensed per wave: the wheel turns this many steps per ball
   (44 steps = 79.2 degrees at 200 steps per revolution, the closest whole
   step to 80 degrees). */
#define STEPPER_DISPENSE_STEPS    44
/* Steps per second while dispensing.  At 100 Hz a dispense takes about
   half a second.  The step period is whole milliseconds (1000 / speed), so
   pick a speed that divides 1000 evenly: 50, 100, 125, 200, 250 or 500. */
#define STEPPER_DISPENSE_SPEED_HZ 100
/* Direction the wheel turns to dispense.  Swap to STEPPER_ROTATE_FWD to flip. */
#define STEPPER_DISPENSE_DIR      STEPPER_ROTATE_REV

/* Task notification bits used to wake the stepper task */
#define STEPPER_NOTIFY_DISPENSE   (1u << 0) /* motion sensor saw a wave      */
#define STEPPER_NOTIFY_CLI        (1u << 1) /* a CLI command is in q_stepper */
#define STEPPER_NOTIFY_DONE       (1u << 2) /* timer finished the move       */
#define STEPPER_NOTIFY_LOCK       (1u << 3) /* a putt is in play             */
#define STEPPER_NOTIFY_UNLOCK     (1u << 4) /* the putt has ended            */

typedef enum
{
    STEPPER_STOP = 0,
    STEPPER_ROTATE_FWD,
    STEPPER_ROTATE_REV,
    STEPPER_ZERO,       /* make the current position the starting position */
    STEPPER_HOME        /* turn back to the starting position              */
} stepper_cmd_type_t;

typedef struct
{
    stepper_cmd_type_t cmd;
    uint32_t speed_hz;
    uint32_t target_steps; /* Total steps to perform */
} stepper_msg_t;

extern QueueHandle_t q_stepper;

void task_stepper_init(void);

/* Ask the stepper task to dispense one ball.  Called from task context. */
void stepper_dispense(void);

/* Lock or unlock the motor while a putt is in play.  While locked, every move
   request is refused, the console 'stop' command still works, and a CLI move
   already running is stopped.  A dispense requested before the lock still
   finishes.  Called from task context. */
void stepper_set_locked(bool locked);

#endif /* __TASK_STEPPER_H__ */
