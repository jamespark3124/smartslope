#ifndef TASK_MOTION_H
#define TASK_MOTION_H

#include "main.h"

/* Result of the latest putt, as sent to the phone. */
typedef enum
{
    PUTT_RESULT_NONE = 0,   /* in play, cancelled, or no putt yet */
    PUTT_RESULT_MADE = 1,
    PUTT_RESULT_MISSED = 2
} putt_result_t;

/* Initialize after actuator/OLED setup and before BLE startup. */
BaseType_t task_motion_init(void);
/* Nonblocking, task context (including the BLE callback). Only the first
 * event of each putt triggers the lock and Ready sequence; later motion is
 * ignored until the putt is scored or reset.
 */
BaseType_t task_motion_post(uint16_t sequence);
/* Scoring inputs. Each putt gets exactly one result:
 *   ball in the cup                         -> make, immediately
 *   putt ended, no ball within a short wait -> miss
 * All are nonblocking, task context (including the BLE callback).
 */
/* An unscored putt is in play. */
bool task_motion_putt_in_play(void);
/* Load cell: one ball's weight was added to the cup. Ignored between putts. */
void task_motion_ball_detected(void);
/* Camera: the ball stopped or left the mat. pdFAIL if no unscored putt is in
 * play or the load cell is not responding (a miss could not be trusted). */
BaseType_t task_motion_putt_ended(void);
putt_result_t task_motion_last_result(void);
/* Nonblocking, task context (including the BLE callback). The phone's manual
 * miss: scores a miss whatever the sensors say, but only while a putt is in
 * play and only once per putt, so a stray or repeated tap cannot add misses.
 * Returns pdFAIL when it was not accepted.
 */
BaseType_t task_motion_manual_miss(void);
/* Nonblocking, task context (including the BLE callback). Queues zeroing the
 * make/miss totals in the EEPROM. Leaves any putt in play, the actuators and
 * the dispenser alone. pdFAIL means the queue was full; retry.
 */
BaseType_t task_motion_stats_reset(void);
/* Cancel the current putt without counting it or dispensing another ball. */
BaseType_t task_motion_reset(void);

#endif
