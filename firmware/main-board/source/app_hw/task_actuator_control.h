#ifndef __TASK_ACTUATOR_CONTROL_H__
#define __TASK_ACTUATOR_CONTROL_H__

#include "main.h"

#include "task_io_expander.h"

#define ACTUATOR_COUNT      3

/* DRV8251 inputs driven by the TCA9534, bit 0 = INx1, bit 1 = INx2
 * P0/P1 = A1_IN1/A1_IN2, P2/P3 = A2_IN1/A2_IN2, P4/P5 = A3_IN1/A3_IN2
 * P6/P7 are not connected
 */
#define ACTUATOR_COAST      0b00
#define ACTUATOR_EXTEND     0b10
#define ACTUATOR_RETRACT    0b01
#define ACTUATOR_BRAKE      0b11

/* Software PWM through the TCA9534, applied to all actuators with one shared
 * duty. Each on/off edge is one I2C write, so the
 * period is limited by the 100 kHz bus and the 1 ms RTOS tick: 20 ms (50 Hz)
 * gives 5% duty steps. */
#define ACTUATOR_PWM_PERIOD_MS      20u
/* Off-phase state. Coast (fast decay) lets the motor freewheel; brake (slow
 * decay) shorts it, which actively slows it every period. Coast lasts longer
 * than tSLEEP, so the DRV8251 sleeps each off phase and wakes (<=250 us) on
 * the next on phase; that also clears a latched OCP fault. */
#define ACTUATOR_PWM_OFF_STATE      ACTUATOR_COAST
/* Duty ramps from one tick up to the target over this time (soft start). */
#define ACTUATOR_PWM_RAMP_MS        300u
#define ACTUATOR_DUTY_MIN           10u
#define ACTUATOR_DUTY_MAX           100u
/* Starting duty shared by all actuators. */
#define ACTUATOR_DEFAULT_DUTY       80u
/* Travel bound at 100% duty; scaled up for lower duty, capped at the max. */
#define ACTUATOR_TRAVEL_MS          5500u
#define ACTUATOR_TRAVEL_MAX_MS      20000u
/* Coast (IN1 = IN2 = 0) longer than the DRV8251's 1.5 ms tSLEEP before each
 * move, so a latched overcurrent fault is cleared. */
#define ACTUATOR_FAULT_CLEAR_MS     2u

/* Requested motor direction; this is not a measured or estimated position. */
typedef enum
{
    ACTUATOR_DIRECTION_EXTEND = 1,
    ACTUATOR_DIRECTION_RETRACT = 2
} actuator_direction_t;

/* actuator select type */
typedef enum
{
    ACTUATOR_1 = 1,
    ACTUATOR_2 = 2,
    ACTUATOR_3 = 3
} actuator_t;

typedef enum
{
    ACTUATOR_COMMAND_TIMED_MOVE,
    ACTUATOR_COMMAND_HOLD_START,
    ACTUATOR_COMMAND_HOLD_STOP
} actuator_command_t;

typedef struct {
    bool moving;
    uint8_t drive_bits;      /* ACTUATOR_EXTEND or ACTUATOR_RETRACT */
    TickType_t start_tick;   /* PWM phase and soft-start reference */
    TickType_t stop_tick;
} actuator_state_t;

/* controller message type*/
typedef struct
{
    actuator_command_t command;
    actuator_direction_t direction;
    actuator_t actuator;
} controller_message_t;

extern QueueHandle_t q_actuator_control;
void task_actuator_control_init(void);
/* Task-context APIs. A lock holds, regardless of BLE state, until
 * task_actuator_request_unlock() (a putt is made) or reset. Unlock leaves the
 * brakes applied and simply accepts movement commands again; it is processed
 * asynchronously by the actuator task and ignored if not locked. */
void task_actuator_request_lock(void);
void task_actuator_request_unlock(void);
bool task_actuator_lock_confirmed(void);
bool task_actuator_is_locked(void);
/* Nonblocking queue APIs. Hold movement is automatically stopped after the
 * configured travel limit even if the phone disconnects before STOP arrives. */
BaseType_t task_actuator_hold_start(actuator_t actuator, actuator_direction_t direction);
BaseType_t task_actuator_hold_stop(actuator_t actuator);
/* PWM duty for all actuators, in percent (ACTUATOR_DUTY_MIN..ACTUATOR_DUTY_MAX). A new
 * duty is picked up by a move already in progress; its travel bound is not
 * changed. */
BaseType_t task_actuator_set_duty(uint8_t percent);
uint8_t task_actuator_get_duty(void);

#endif
