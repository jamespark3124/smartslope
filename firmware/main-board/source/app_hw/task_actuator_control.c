/**
 * @file task_actuator_control.c
 * @author Jackson Fields
 * @brief
 *
 *
 * A FreeRTOS CLI command that allows the user to control a specific actuator and its
 * posiiton from a serial console
 * (task_console.c).
 *
 * @version 0.1
 * @date 2026-10-19
 *
 * @copyright Copyright (c) 2026
 *
 */
#include "task_actuator_control.h"
#include "FreeRTOSConfig.h"
#include "main.h"
#include "task_io_expander.h"

/******************************************************************************/
/* Function Declarations                                                      */
/******************************************************************************/

static void task_actuator_control(void *param);
static void actuator_set_pair_bits(uint8_t index, uint8_t pair_bits);
static bool actuator_write_output(void);
static void actuator_start_timed_move(uint8_t index, actuator_direction_t direction);
static void actuator_stop(uint8_t index);
static uint32_t actuator_on_ticks(uint8_t index, TickType_t now);
static bool actuator_pwm_active(TickType_t now);
static void actuator_pwm_update(TickType_t now);

static BaseType_t cli_handler_actuator_control(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);
static BaseType_t cli_handler_actuator_duty(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);

/******************************************************************************/
/* Global Variables                                                           */
/******************************************************************************/
/* Queue used to send commands used to an actuator's position */
QueueHandle_t q_actuator_control;

static uint8_t output_state = 0xFF;

static actuator_state_t actuators[ACTUATOR_COUNT] = {0};

/* Duty shared by all actuators. Written by the CLI task, read by the actuator task; byte
 * writes are atomic. */
static volatile uint8_t actuator_duty = ACTUATOR_DEFAULT_DUTY;
/* Set when a PWM edge write failed, so the next update resends output_state. */
static bool pwm_rewrite;

#define PWM_PERIOD_TICKS  pdMS_TO_TICKS(ACTUATOR_PWM_PERIOD_MS)
#define PWM_RAMP_TICKS    pdMS_TO_TICKS(ACTUATOR_PWM_RAMP_MS)
static bool lock_requested;
static bool lock_confirmed;
static bool unlock_requested;
static QueueHandle_t lock_responses;

/* Lock sequencing state, owned by the actuator task. */
static bool lock_pending;
static bool lock_prepared;
static TickType_t lock_retry_tick;

bool task_actuator_is_locked(void)
{
    taskENTER_CRITICAL();
    bool locked = lock_requested;
    taskEXIT_CRITICAL();
    return locked;
}

bool task_actuator_lock_confirmed(void)
{
    taskENTER_CRITICAL();
    bool confirmed = lock_confirmed;
    taskEXIT_CRITICAL();
    return confirmed;
}

void task_actuator_request_lock(void)
{
    /* Gate the expander first so queued writes cannot restart movement. */
    io_expander_latch_actuator_lock();
    taskENTER_CRITICAL();
    lock_requested = true;
    unlock_requested = false;
    taskEXIT_CRITICAL();
}

void task_actuator_request_unlock(void)
{
    /* Ignored when unlocked so a stale request cannot cancel the next lock. */
    taskENTER_CRITICAL();
    if (lock_requested)
        unlock_requested = true;
    taskEXIT_CRITICAL();
}

/* Actuator task only. Returns true once the lock has been released. A brake
 * write still in flight is allowed to finish first: the IO expander re-latches
 * on IOXP_OP_LOCK_ACTUATORS, so unlatching before it completes would not stick.
 */
static bool process_unlock(void)
{
    io_expander_packet_t response;

    if (lock_pending)
    {
        if (xQueueReceive(lock_responses, &response, 0u) != pdPASS)
            return false;
        lock_pending = false;
        if (response.result != CY_RSLT_SUCCESS)
        {
            /* Keep the output latch asserted and retry the brake operation. */
            taskENTER_CRITICAL();
            lock_confirmed = false;
            taskEXIT_CRITICAL();
            lock_prepared = false;
            lock_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(500u);
            task_print_error("Unlock withheld: brake write failed; retrying lock.\r\n");
            return false;
        }
    }
    if (!task_actuator_lock_confirmed())
        return false;
    io_expander_unlatch_actuator_lock();
    taskENTER_CRITICAL();
    lock_requested = false;
    lock_confirmed = false;
    unlock_requested = false;
    taskEXIT_CRITICAL();
    lock_prepared = false;
    task_print_info("Actuators unlocked; brakes held, commands accepted.\r\n");
    return true;
}

static void process_lock(void)
{
    io_expander_packet_t response;

    if (!lock_prepared)
    {
        for (unsigned i = 0; i < ACTUATOR_COUNT; ++i)
        {
            actuators[i].moving = false;
            actuator_set_pair_bits((uint8_t)i, ACTUATOR_BRAKE);
        }
        lock_prepared = true;
        lock_retry_tick = xTaskGetTickCount();
    }
    xQueueReset(q_actuator_control);
    if (lock_pending && xQueueReceive(lock_responses, &response, 0u) == pdPASS)
    {
        lock_pending = false;
        if (response.result == CY_RSLT_SUCCESS)
        {
            taskENTER_CRITICAL();
            lock_confirmed = true;
            taskEXIT_CRITICAL();
            task_print_info("Actuators locked; brake write confirmed. Putt made unlocks.\r\n");
        }
        else
        {
            lock_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(500u);
            task_print_error("Actuator brake write failed; locked and retrying.\r\n");
        }
    }
    if (!lock_pending && !task_actuator_lock_confirmed() &&
        (int32_t)(xTaskGetTickCount() - lock_retry_tick) >= 0)
    {
        io_expander_packet_t brake = {
            .operation = IOXP_OP_LOCK_ACTUATORS, .value = output_state,
            .return_queue = lock_responses
        };
        lock_pending = xQueueSend(q_io_expander_req, &brake, 0u) == pdPASS;
    }
}

/* The CLI command definition for the brushed command */
static const CLI_Command_Definition_t xController =
    {
        "control",                      /* command text */
        "\r\ncontrol <1-3> <extend/retract>\r\n", /* command help text */
        cli_handler_actuator_control,            /* The function to run. */
        2                             /* The user can enter 2 parameters */
};

static const CLI_Command_Definition_t xDuty =
    {
        "duty",
        "\r\nduty [10-100]\r\n Show or set the actuators' PWM duty in percent.\r\n",
        cli_handler_actuator_duty,
        -1
};

/******************************************************************************/
/* Static Function Definitions                                                */
/******************************************************************************/
/* Update one actuator's two output bits while preserving the other six. */
static void actuator_set_pair_bits(uint8_t index, uint8_t pair_bits)
{
    uint8_t shift = (uint8_t)(2u * index);
    uint8_t clear_mask = (uint8_t)~(0x03u << shift);

    output_state = (uint8_t)((output_state & clear_mask) |
                             ((pair_bits & 0x03u) << shift));
}

/* Motor output changes wait for the IO task's I2C result. The actuator task
 * is the only normal user of lock_responses, so its writes are serialized. */
static bool actuator_write_output(void)
{
    io_expander_packet_t packet = {
        .operation = IOXP_OP_WRITE,
        .address = IOXP_ADDR_OUTPUT_PORT,
        .value = output_state,
        .return_queue = lock_responses
    };
    io_expander_packet_t response;
    if (xQueueSendToBack(q_io_expander_req, &packet, portMAX_DELAY) != pdPASS ||
        xQueueReceive(lock_responses, &response, portMAX_DELAY) != pdPASS)
        return false;
    return response.result == CY_RSLT_SUCCESS;
}

/* Start in the requested direction. The deadline is a hard upper bound for
 * both console moves and phone hold-to-move commands. */
static void actuator_start_timed_move(uint8_t index, actuator_direction_t direction)
{
    if (actuators[index].moving)
    {
        task_print_warning("Actuator %u is already moving; stop it before reversing.\r\n",
                           (unsigned)(index + 1u));
        return;
    }
    /* Put this driver to sleep briefly to clear a latched OCP fault. Its
     * inputs are always brake or drive otherwise, so nothing else resets it. */
    actuator_set_pair_bits(index, ACTUATOR_COAST);
    if (actuator_write_output())
        vTaskDelay(pdMS_TO_TICKS(ACTUATOR_FAULT_CLEAR_MS));

    uint32_t travel_ms = ACTUATOR_TRAVEL_MS * 100u / actuator_duty;
    if (travel_ms > ACTUATOR_TRAVEL_MAX_MS)
        travel_ms = ACTUATOR_TRAVEL_MAX_MS;

    actuators[index].drive_bits = direction == ACTUATOR_DIRECTION_EXTEND ?
                                  ACTUATOR_EXTEND : ACTUATOR_RETRACT;
    actuator_set_pair_bits(index, actuators[index].drive_bits);
    actuators[index].moving = true;
    if (actuator_write_output())
    {
        TickType_t now = xTaskGetTickCount();
        actuators[index].start_tick = now;
        actuators[index].stop_tick = now + pdMS_TO_TICKS(travel_ms);
        return;
    }
    task_print_error("Actuator %u start write failed; braking and retrying.\r\n",
                     (unsigned)(index + 1u));
    actuator_set_pair_bits(index, ACTUATOR_BRAKE);
    while (!actuator_write_output())
        vTaskDelay(pdMS_TO_TICKS(100u));
    actuators[index].moving = false;
}

/* Brake an actuator and clear its moving state after the expander confirms it. */
static void actuator_stop(uint8_t index)
{
    if (!actuators[index].moving)
        return;
    actuator_set_pair_bits(index, ACTUATOR_BRAKE);
    while (!actuator_write_output())
    {
        task_print_error("Actuator %u brake write failed; retrying.\r\n",
                         (unsigned)(index + 1u));
        vTaskDelay(pdMS_TO_TICKS(100u));
    }
    actuators[index].moving = false;
}

/* On-time per PWM period, in ticks. During the soft-start window the on-time
 * grows linearly from one tick to the duty target. */
static uint32_t actuator_on_ticks(uint8_t index, TickType_t now)
{
    uint32_t on = (actuator_duty * PWM_PERIOD_TICKS + 50u) / 100u;
    TickType_t elapsed = now - actuators[index].start_tick;

    if (elapsed < PWM_RAMP_TICKS)
        on = on * (uint32_t)elapsed / PWM_RAMP_TICKS;
    if (on == 0u)
        on = 1u;
    if (on > PWM_PERIOD_TICKS)
        on = PWM_PERIOD_TICKS;
    return on;
}

/* True while some moving actuator is not simply held fully on. */
static bool actuator_pwm_active(TickType_t now)
{
    for (uint8_t i = 0; i < ACTUATOR_COUNT; i++)
    {
        if (actuators[i].moving && actuator_on_ticks(i, now) < PWM_PERIOD_TICKS)
            return true;
    }
    return pwm_rewrite;
}

/* Drive or coast/brake (ACTUATOR_PWM_OFF_STATE) each moving actuator for the current point in its PWM
 * period. Phases are measured from each actuator's own start, so actuators
 * started at different times do not all switch on together. I2C is written
 * only when an output actually changes. */
static void actuator_pwm_update(TickType_t now)
{
    uint8_t before = output_state;

    for (uint8_t i = 0; i < ACTUATOR_COUNT; i++)
    {
        if (!actuators[i].moving)
            continue;
        uint32_t phase = (uint32_t)(now - actuators[i].start_tick) % PWM_PERIOD_TICKS;
        actuator_set_pair_bits(i, phase < actuator_on_ticks(i, now) ?
                                  actuators[i].drive_bits : ACTUATOR_PWM_OFF_STATE);
    }
    /* A failed write leaves the bus state unknown; retry on the next tick.
     * The travel deadline still bounds the move through actuator_stop(). */
    if (output_state != before || pwm_rewrite)
        pwm_rewrite = !actuator_write_output();
}

/* This task receives commands from the actuator controller message queue to either set the motor
    direction and duty cycle.*/
static void task_actuator_control(void *param){

    controller_message_t msg;

    (void)param;

    for (;;)
    {
        if (task_actuator_is_locked())
        {
            taskENTER_CRITICAL();
            bool unlock = unlock_requested;
            taskEXIT_CRITICAL();
            if (!(unlock && process_unlock()))
            {
                process_lock();
                vTaskDelay(pdMS_TO_TICKS(20u));
                continue;
            }
        }
        /* Wake every tick while PWM is switching; otherwise idle at 20 ms. */
        TickType_t wait = actuator_pwm_active(xTaskGetTickCount()) ?
                          1u : pdMS_TO_TICKS(20u);
        if (xQueueReceive(q_actuator_control, &msg, wait) == pdPASS){

            if (task_actuator_is_locked())
                continue;

            if (msg.actuator >= ACTUATOR_1 && msg.actuator <= ACTUATOR_3){

                int index = msg.actuator - 1;

                if (msg.command == ACTUATOR_COMMAND_HOLD_STOP)
                    actuator_stop((uint8_t)index);
                else if (msg.direction != ACTUATOR_DIRECTION_EXTEND &&
                         msg.direction != ACTUATOR_DIRECTION_RETRACT)
                    task_print_error("Invalid direction requested for actuator %d\r\n", msg.actuator);
                else
                    actuator_start_timed_move((uint8_t)index, msg.direction);
            } else {
                task_print_error("Invalid actuator requested: %d\r\n", msg.actuator);
            }
        }
        
        TickType_t now = xTaskGetTickCount();

        for (uint8_t i = 0; i < ACTUATOR_COUNT; i++){
            if (actuators[i].moving && 
                ((int32_t)(now - actuators[i].stop_tick) >= 0)){
                actuator_stop(i);
            }
        }

        if (!task_actuator_is_locked())
            actuator_pwm_update(xTaskGetTickCount());
    }
}

static BaseType_t cli_handler_actuator_control(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
    if (task_actuator_is_locked())
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "Actuators locked by motion until a putt is made.\r\n");
        return pdFALSE;
    }
    const char *pcParameter;
    controller_message_t controller_msg;

    BaseType_t xParameterStringLength, xReturn;

    /* Remove compile time warnings about unused parameters, and check the
    write buffer is not NULL.  NOTE - for simplicity, this example assumes the
    write buffer length is adequate, so does not check for buffer overflows. */
    (void)pcCommandString;
    (void)xWriteBufferLen;
    configASSERT(pcWriteBuffer);

    /* Obtain the parameter string for direction. */
    pcParameter = FreeRTOS_CLIGetParameter(
      pcCommandString,        /* The command string itself. */
      1,                      /* Return the 1st parameter. */
      &xParameterStringLength /* Store the parameter string length. */
    );
    /* Sanity check something was returned. */
    configASSERT(pcParameter);
    /* Copy ONLY the parameter to pcWriteBuffer */
    memset(pcWriteBuffer, 0x00, xWriteBufferLen);
    strncat(pcWriteBuffer, pcParameter, xParameterStringLength);

    int actuator = atoi(pcWriteBuffer);

    if (actuator >= 1 && actuator <= ACTUATOR_COUNT){
        controller_msg.actuator = actuator;
    } else {
        /* Return a string indicating an invalid parameter. */
        memset(pcWriteBuffer, 0x00, xWriteBufferLen);
        sprintf(pcWriteBuffer, "Error... invalid parameter\n\r");
        xReturn = pdFALSE;
        return xReturn;
    }

    /* Obtain the parameter string for the position . */
    pcParameter = FreeRTOS_CLIGetParameter(
      pcCommandString,        /* The command string itself. */
      2,                      /* Return the 2nd parameter. */
      &xParameterStringLength /* Store the parameter string length. */
    );
    /* Sanity check something was returned. */
    configASSERT(pcParameter);

    /* Copy ONLY the parameter to pcWriteBuffer */
    memset(pcWriteBuffer, 0x00, xWriteBufferLen);
    strncat(pcWriteBuffer, pcParameter, xParameterStringLength);

    if (strcmp(pcWriteBuffer, "extend") == 0){
        controller_msg.direction = ACTUATOR_DIRECTION_EXTEND;
        
    } else if (strcmp(pcWriteBuffer, "retract") == 0){
        controller_msg.direction = ACTUATOR_DIRECTION_RETRACT;
    } else {
        /* Return a string indicating an invalid parameter. */
        memset(pcWriteBuffer, 0x00, xWriteBufferLen);
        sprintf(pcWriteBuffer, "Error... invalid parameter\n\r");
        xReturn = pdFALSE;
        return xReturn;       
    }

    controller_msg.command = ACTUATOR_COMMAND_TIMED_MOVE;

    xQueueSendToBack(q_actuator_control, &controller_msg, portMAX_DELAY);

    /* Nothing to return, so zero out the pcWriteBuffer. */
    memset(pcWriteBuffer, 0, xWriteBufferLen);

    /* Indicate that the command has completed */
    xReturn = pdFALSE;

    return xReturn;
}

static BaseType_t cli_handler_actuator_duty(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
    const char *param;
    BaseType_t len;
    char arg[8];

    configASSERT(pcWriteBuffer);

    param = FreeRTOS_CLIGetParameter(pcCommandString, 1, &len);
    if (param != NULL && len > 0)
    {
        if ((size_t)len >= sizeof(arg))
            len = (BaseType_t)(sizeof(arg) - 1u);
        memcpy(arg, param, (size_t)len);
        arg[len] = '\0';
        int percent = atoi(arg);
        if (percent < (int)ACTUATOR_DUTY_MIN || percent > (int)ACTUATOR_DUTY_MAX ||
            task_actuator_set_duty((uint8_t)percent) != pdPASS)
        {
            snprintf(pcWriteBuffer, xWriteBufferLen, "Error... duty must be %u-%u\r\n",
                     (unsigned)ACTUATOR_DUTY_MIN, (unsigned)ACTUATOR_DUTY_MAX);
            return pdFALSE;
        }
    }

    snprintf(pcWriteBuffer, xWriteBufferLen, "Actuator duty: %u%%\r\n",
             (unsigned)task_actuator_get_duty());
    return pdFALSE;
}

/******************************************************************************/
/* Public Function Definitions                                                */
/******************************************************************************/
BaseType_t task_actuator_set_duty(uint8_t percent)
{
    if (percent < ACTUATOR_DUTY_MIN || percent > ACTUATOR_DUTY_MAX)
        return pdFAIL;
    actuator_duty = percent;
    return pdPASS;
}

uint8_t task_actuator_get_duty(void)
{
    return actuator_duty;
}

void task_actuator_control_init(void)
{

  /* Create the Queue used to control motor drive*/
  q_actuator_control = xQueueCreate(8u, sizeof(controller_message_t));

  configASSERT(q_actuator_control != NULL);
  lock_responses = xQueueCreate(1u, sizeof(io_expander_packet_t));
  configASSERT(lock_responses != NULL);
  /* Register the CLI command*/
  FreeRTOS_CLIRegisterCommand(&xController);
  FreeRTOS_CLIRegisterCommand(&xDuty);

  BaseType_t created = xTaskCreate(
    task_actuator_control,
    "Task_Actuator_Control",
    configMINIMAL_STACK_SIZE * 4u,
    NULL,
    configMAX_PRIORITIES - 6,
    NULL
  );
  configASSERT(created == pdPASS);

}

BaseType_t task_actuator_hold_start(actuator_t actuator, actuator_direction_t direction)
{
    if (actuator < ACTUATOR_1 || actuator > ACTUATOR_3 ||
        (direction != ACTUATOR_DIRECTION_EXTEND &&
         direction != ACTUATOR_DIRECTION_RETRACT) || task_actuator_is_locked())
        return pdFAIL;
    controller_message_t msg = {
        .command = ACTUATOR_COMMAND_HOLD_START,
        .direction = direction,
        .actuator = actuator
    };
    return xQueueSendToBack(q_actuator_control, &msg, 0u);
}

BaseType_t task_actuator_hold_stop(actuator_t actuator)
{
    if (actuator < ACTUATOR_1 || actuator > ACTUATOR_3)
        return pdFAIL;
    controller_message_t msg = {
        .command = ACTUATOR_COMMAND_HOLD_STOP,
        .actuator = actuator
    };
    return xQueueSendToBack(q_actuator_control, &msg, 0u);
}
