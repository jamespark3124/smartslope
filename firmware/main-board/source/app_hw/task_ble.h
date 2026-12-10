#ifndef TASK_BLE_H
#define TASK_BLE_H

#include "main.h"

/* Call once before vTaskStartScheduler(), after task_console_init().
 * pdPASS means the startup task was created; stack enable is asynchronous.
 * Use the console's ble_status command to check the result.
 */
BaseType_t task_ble_init(void);

/* Task context, nonblocking. Tells the dispenser it may release a new ball.
 * The latest request is kept pending and (re)sent whenever the sensor link is
 * ready, so calling this while disconnected is fine.
 */
void task_ble_send_dispense_ready(uint16_t sequence);

#endif /* TASK_BLE_H */
