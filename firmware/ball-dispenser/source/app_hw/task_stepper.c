/**
 * @file task_stepper.c
 * @brief FreeRTOS task and timer control for DRV8428 stepper driver on PSoC 6.
 *
 * The task blocks on its task notification.  The motion sensor task sets
 * STEPPER_NOTIFY_DISPENSE to dispense one ball, the CLI sets
 * STEPPER_NOTIFY_CLI after queuing a command on q_stepper, and the step timer
 * sets STEPPER_NOTIFY_DONE once a move has finished.  When a dispense finishes
 * the motion sensor is told so it can re-arm.
 *
 * The motion sensor also sets STEPPER_NOTIFY_LOCK when a putt goes into play
 * and STEPPER_NOTIFY_UNLOCK when the main board reports it has ended.  While
 * locked the motor refuses to move.
 */

#include "task_stepper.h"
#include "task_vcnl4040.h"

/******************************************************************************/
/* Function Declarations                                                       */
/******************************************************************************/
static void timer_callback_stepper(TimerHandle_t xTimer);

static void stepper_start(stepper_cmd_type_t cmd, uint32_t steps, uint32_t speed_hz);

static void stepper_stop(void);

static void task_stepper(void *param);

static BaseType_t cli_handler_stepper(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);

/******************************************************************************/
/* Global / Static Variables                                                  */
/******************************************************************************/
QueueHandle_t q_stepper;
TimerHandle_t stepper_timer;

static TaskHandle_t stepper_task_handle;

static volatile uint32_t steps_remaining = 0;

/* Where the wheel is, in steps from the starting position (forward counts up).
   The position at power-up is taken as the start until 'zero' sets a new one.
   It is only a count of steps sent, so turning the wheel by hand or a missed
   step is not seen. */
static volatile int32_t stepper_position = 0;
static volatile int32_t stepper_step_dir = 1;

/* True while the motor is turning, and whether that move is a dispense the
   motion sensor is waiting on */
static bool stepper_busy = false;
static bool stepper_dispensing = false;

/* True while a putt is in play.  Only the stepper task writes it; the console
   handler reads it to refuse a move up front. */
static volatile bool stepper_locked = false;

static const CLI_Command_Definition_t xStepperFwd = {
    "fwd",
    "\r\nfwd [rotations] [freq_hz]\r\n",
    cli_handler_stepper,
    2  /* Requires exactly 2 parameters: rotations and speed */
};

static const CLI_Command_Definition_t xStepperRev = {
    "rev",
    "\r\nrev [rotations] [freq_hz]\r\n",
    cli_handler_stepper,
    2
};

static const CLI_Command_Definition_t xStepperZero = {
    "zero",
    "\r\nzero: make where the wheel is now its starting position\r\n",
    cli_handler_stepper,
    0
};

static const CLI_Command_Definition_t xStepperHome = {
    "home",
    "\r\nhome: turn the wheel back to its starting position\r\n",
    cli_handler_stepper,
    0
};

static const CLI_Command_Definition_t xStepperStop = {
    "stop",
    "\r\nstop\r\n",
    cli_handler_stepper,
    0
};

/******************************************************************************/
/* Static Function Definitions                                                */
/******************************************************************************/
static void timer_callback_stepper(TimerHandle_t xTimer)
{
    (void)xTimer;

    if (steps_remaining > 0)
    {
        /* Generate step pulse */
        cyhal_gpio_write(PIN_STEP, true);
        Cy_SysLib_DelayUs(2);
        cyhal_gpio_write(PIN_STEP, false);

        steps_remaining--;
        stepper_position += stepper_step_dir;
    }
    else
    {
        /* Reached target: stop timer and tell the task the move is over.
           Timer callbacks run in the timer service task, so the plain
           (non-ISR) notify is used. */
        xTimerStop(stepper_timer, 0);
        xTaskNotify(stepper_task_handle, STEPPER_NOTIFY_DONE, eSetBits);
    }
}

static void stepper_start(stepper_cmd_type_t cmd, uint32_t steps, uint32_t speed_hz)
{
    TickType_t period_ticks;

    if ((speed_hz == 0) || (steps == 0))
    {
        return;
    }

    /* One step per timer period, so the step rate is capped at the tick rate */
    period_ticks = pdMS_TO_TICKS(1000 / speed_hz);
    if (period_ticks == 0)
    {
        period_ticks = 1;
    }

    /* Set direction pin */
    cyhal_gpio_write(PIN_DIR, (cmd == STEPPER_ROTATE_FWD));
    stepper_step_dir = (cmd == STEPPER_ROTATE_FWD) ? 1 : -1;

    /* Wake and enable driver */
    cyhal_gpio_write(PIN_SLEEP_N, true);
    cyhal_gpio_write(PIN_ENABLE, true);

    /* Load target steps and start stepping */
    steps_remaining = steps;
    stepper_busy = true;

    xTimerChangePeriod(stepper_timer, period_ticks, portMAX_DELAY);
    xTimerStart(stepper_timer, portMAX_DELAY);
}

static void stepper_stop(void)
{
    steps_remaining = 0;
    xTimerStop(stepper_timer, portMAX_DELAY);
    cyhal_gpio_write(PIN_ENABLE, false);   /* Disable DRV8428 */
    cyhal_gpio_write(PIN_SLEEP_N, false);  /* Put DRV8428 to Sleep */
    stepper_busy = false;

    /* A dispense cut short still has to release the motion sensor */
    if (stepper_dispensing)
    {
        stepper_dispensing = false;
        vcnl4040_dispense_done();
    }
}

/* Turn back to the starting position the short way round */
static void stepper_home(void)
{
    /* Offset from the start within one turn, 0 .. STEPS_PER_REV - 1 */
    int32_t offset = stepper_position % STEPS_PER_REV;
    if (offset < 0)
    {
        offset += STEPS_PER_REV;
    }

    /* Forget whole turns before moving, so the count cannot overflow.  The
       motor is idle here, so the timer is not touching the count. */
    stepper_position = offset;

    if (offset == 0)
    {
        task_print_info("STEPPER: already at the starting position");
    }
    else if (offset <= (STEPS_PER_REV / 2))
    {
        stepper_start(STEPPER_ROTATE_REV, (uint32_t)offset,
                STEPPER_DISPENSE_SPEED_HZ);
    }
    else
    {
        stepper_start(STEPPER_ROTATE_FWD, (uint32_t)(STEPS_PER_REV - offset),
                STEPPER_DISPENSE_SPEED_HZ);
    }
}

static void task_stepper(void *param)
{
    stepper_msg_t msg;
    uint32_t bits;
    (void)param;

    for (;;)
    {
        /* Wait for any notification bit and clear them all on the way out */
        xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY);

        /* Unlock is handled first and lock last.  If the sensor re-arms and a
           new wave arrives before this task wakes, the old unlock must not
           block the new dispense, and the new lock must still land after it. */
        if (bits & STEPPER_NOTIFY_UNLOCK)
        {
            stepper_locked = false;
        }

        if (bits & STEPPER_NOTIFY_DONE)
        {
            stepper_stop();
        }

        if (bits & STEPPER_NOTIFY_CLI)
        {
            while (xQueueReceive(q_stepper, &msg, 0) == pdTRUE)
            {
                if (msg.cmd == STEPPER_STOP)
                {
                    stepper_stop();
                }
                else if (stepper_locked)
                {
                    task_print_warning("STEPPER: locked until the putt ends");
                }
                else if ((msg.cmd == STEPPER_ZERO) || (msg.cmd == STEPPER_HOME))
                {
                    if (stepper_busy)
                    {
                        task_print_warning("STEPPER: busy, 'stop' it first");
                    }
                    else if (msg.cmd == STEPPER_ZERO)
                    {
                        stepper_position = 0;
                        task_print_info("STEPPER: starting position set here");
                    }
                    else
                    {
                        stepper_home();
                    }
                }
                else
                {
                    stepper_start(msg.cmd, msg.target_steps, msg.speed_hz);
                }
            }
        }

        if (bits & STEPPER_NOTIFY_DISPENSE)
        {
            if (stepper_busy || stepper_locked)
            {
                /* The motor is already moving for a CLI command, or a putt is
                   in play.  Release the sensor rather than leave it locked out
                   until its timeout. */
                task_print_warning("STEPPER: %s, dispense ignored",
                        stepper_locked ? "locked" : "busy");
                vcnl4040_dispense_done();
            }
            else
            {
                stepper_dispensing = true;
                stepper_start(STEPPER_DISPENSE_DIR, STEPPER_DISPENSE_STEPS,
                        STEPPER_DISPENSE_SPEED_HZ);
            }
        }

        /* Handled after the dispense so the ball for this putt still comes
           out.  Only a console move is cut short. */
        if (bits & STEPPER_NOTIFY_LOCK)
        {
            stepper_locked = true;

            if (stepper_busy && !stepper_dispensing)
            {
                task_print_warning("STEPPER: putt in play, move stopped");
                stepper_stop();
            }
        }
    }
}

static BaseType_t cli_handler_stepper(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
    const char *pcParam1, *pcParam2;
    BaseType_t len1, len2;
    stepper_msg_t msg = { .cmd = STEPPER_STOP, .speed_hz = 500, .target_steps = 0 };

    if (strncmp(pcCommandString, "fwd", 3) == 0)
    {
        msg.cmd = STEPPER_ROTATE_FWD;
    }
    else if (strncmp(pcCommandString, "rev", 3) == 0)
    {
        msg.cmd = STEPPER_ROTATE_REV;
    }
    else if (strncmp(pcCommandString, "zero", 4) == 0)
    {
        msg.cmd = STEPPER_ZERO;
    }
    else if (strncmp(pcCommandString, "home", 4) == 0)
    {
        msg.cmd = STEPPER_HOME;
    }
    else
    {
        msg.cmd = STEPPER_STOP;
    }

    if ((msg.cmd == STEPPER_ROTATE_FWD) || (msg.cmd == STEPPER_ROTATE_REV))
    {
        pcParam1 = FreeRTOS_CLIGetParameter(pcCommandString, 1, &len1); //rotations
        pcParam2 = FreeRTOS_CLIGetParameter(pcCommandString, 2, &len2); //speed

        if (pcParam1 != NULL)
        {
            float revs = (float)atof(pcParam1);
            msg.target_steps = (uint32_t)(revs * STEPS_PER_REV);
        }

        if (pcParam2 != NULL)
        {
            msg.speed_hz = (uint32_t)atoi(pcParam2);
        }

        /* The task checks again, this just gives the user an answer */
        if (stepper_locked)
        {
            snprintf(pcWriteBuffer, xWriteBufferLen,
                    "Stepper locked until the putt ends\r\n");
            return pdFALSE;
        }
    }

    xQueueSendToBack(q_stepper, &msg, portMAX_DELAY);
    xTaskNotify(stepper_task_handle, STEPPER_NOTIFY_CLI, eSetBits);

    //snprintf(pcWriteBuffer, xWriteBufferLen, "Rotation Command Queued: %lu steps.\r\n", msg.target_steps);
    return pdFALSE;
}

/******************************************************************************/
/* Public Function Definitions                                                */
/******************************************************************************/
void stepper_dispense(void)
{
    xTaskNotify(stepper_task_handle, STEPPER_NOTIFY_DISPENSE, eSetBits);
}

void stepper_set_locked(bool locked)
{
    xTaskNotify(stepper_task_handle,
            locked ? STEPPER_NOTIFY_LOCK : STEPPER_NOTIFY_UNLOCK, eSetBits);
}

void task_stepper_init(void)
{
    cy_rslt_t rslt;

    /* The pins have to be initialized (not just configured) so the HAL
       reserves them, and they all start low with the driver asleep */
    rslt = cyhal_gpio_init(PIN_STEP, CYHAL_GPIO_DIR_OUTPUT, CYHAL_GPIO_DRIVE_STRONG, false);
    CY_ASSERT(CY_RSLT_SUCCESS == rslt);

    rslt = cyhal_gpio_init(PIN_DIR, CYHAL_GPIO_DIR_OUTPUT, CYHAL_GPIO_DRIVE_STRONG, false);
    CY_ASSERT(CY_RSLT_SUCCESS == rslt);

    rslt = cyhal_gpio_init(PIN_SLEEP_N, CYHAL_GPIO_DIR_OUTPUT, CYHAL_GPIO_DRIVE_STRONG, false);
    CY_ASSERT(CY_RSLT_SUCCESS == rslt);

    rslt = cyhal_gpio_init(PIN_ENABLE, CYHAL_GPIO_DIR_OUTPUT, CYHAL_GPIO_DRIVE_STRONG, false);
    CY_ASSERT(CY_RSLT_SUCCESS == rslt);

    q_stepper = xQueueCreate(2, sizeof(stepper_msg_t));

    FreeRTOS_CLIRegisterCommand(&xStepperFwd);
    FreeRTOS_CLIRegisterCommand(&xStepperRev);
    FreeRTOS_CLIRegisterCommand(&xStepperStop);
    FreeRTOS_CLIRegisterCommand(&xStepperZero);
    FreeRTOS_CLIRegisterCommand(&xStepperHome);

    stepper_timer = xTimerCreate(
        "Stepper Timer",
        pdMS_TO_TICKS(10),
        true,
        0,
        timer_callback_stepper);

    xTaskCreate(
        task_stepper,
        "Task_Stepper",
        configMINIMAL_STACK_SIZE * 2,
        NULL,
        configMAX_PRIORITIES - 5,
        &stepper_task_handle);
}
