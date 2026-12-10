#ifndef BLE_MOTION_H
#define BLE_MOTION_H

#include <stdbool.h>

/* Call after console init, before starting the scheduler. */
void ble_motion_init(void);

/* Task context only. Nonblocking; true means queued, not delivered.
 * Every call consumes a sequence number, including dropped events.
 * No delivery guarantee or application acknowledgment in protocol v1. */
bool ble_motion_submit(void);

#endif
