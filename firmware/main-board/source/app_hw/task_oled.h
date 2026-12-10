#ifndef TASK_OLED_H
#define TASK_OLED_H
#include "main.h"
/* Call once before starting the scheduler and after i2c_init(): creates the
 * worker/queue and registers the CLI. Returns pdFAIL on error. */
BaseType_t task_oled_init(void);
/* Queues a Ready request; only the OLED worker calls emWin. */
BaseType_t task_oled_show_ready(TickType_t wait_ticks);
/* Queues a Putt Made request; same rules as task_oled_show_ready(). */
BaseType_t task_oled_show_putt_made(TickType_t wait_ticks);
/* Queues a Putt Missed request; same rules as task_oled_show_ready(). */
BaseType_t task_oled_show_putt_missed(TickType_t wait_ticks);
#endif
