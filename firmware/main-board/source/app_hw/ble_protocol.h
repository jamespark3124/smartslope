#ifndef BLE_PROTOCOL_H
#define BLE_PROTOCOL_H

/* Shared contract with the sensor firmware. UUID arrays use ATT/advertising
 * little-endian order, the reverse of the displayed UUID string.
 */
#define BLE_SENSOR_SERVICE_UUID "55E75452-E2E1-498A-B8C8-314B46610001"
#define BLE_MOTION_UUID "D897B1AB-7DF8-4443-A8AF-0CA58286DA86"
#define BLE_SENSOR_SERVICE_UUID_BYTES { \
    0x01, 0x00, 0x61, 0x46, 0x4b, 0x31, 0xc8, 0xb8, \
    0x8a, 0x49, 0xe1, 0xe2, 0x52, 0x54, 0xe7, 0x55 }
#define BLE_MOTION_UUID_BYTES { \
    0x86, 0xda, 0x86, 0x82, 0xa5, 0x0c, 0xaf, 0xa8, \
    0x43, 0x44, 0xf8, 0x7d, 0xab, 0xb1, 0x97, 0xd8 }

/* Written by the main board (write request) when a putt is made: the
 * dispenser may release a new ball. Optional during bring-up; the main board
 * still receives motion if the sensor does not expose it.
 */
#define BLE_DISPENSE_UUID "A457DCCC-CAC8-4E30-A88B-2007A493A70D"
#define BLE_DISPENSE_UUID_BYTES { \
    0x0d, 0xa7, 0x93, 0xa4, 0x07, 0x20, 0x8b, 0xa8, \
    0x30, 0x4e, 0xc8, 0xca, 0xcc, 0xdc, 0x57, 0xa4 }

#define BLE_PROTOCOL_VERSION 1u
#define BLE_EVENT_MOTION_DETECTED 1u
#define BLE_EVENT_DISPENSE_READY 2u
#define BLE_MOTION_PACKET_SIZE 4u
#define BLE_DISPENSE_PACKET_SIZE 4u
/* Both packets: version, event, sequence low byte, sequence high byte. */

/* Main-board GATT service for the phone (UUIDs also live in design.cybt). */
#define BLE_PHONE_STATUS_UUID "55E75452-E2E1-498A-B8C8-314B46610003"
#define BLE_PHONE_COMMAND_UUID "55E75452-E2E1-498A-B8C8-314B46610004"
#define BLE_PHONE_COMMAND_VERSION 1u
#define BLE_PHONE_CMD_START_EXTEND 1u
#define BLE_PHONE_CMD_START_RETRACT 2u
#define BLE_PHONE_CMD_STOP 3u
#define BLE_PHONE_CMD_RESET_GAME 4u
/* Manual miss, for when automatic miss detection fails: counts a miss and
 * ends the putt exactly like putt_miss. Accepted once per putt, only while a
 * putt is in play; otherwise the write is rejected. Actuator byte is 0. */
#define BLE_PHONE_CMD_PUTT_MISSED 5u
/* Zero the make/miss totals in the EEPROM. Does not touch the game state.
 * Actuator byte is 0. */
#define BLE_PHONE_CMD_RESET_STATS 6u
/* The camera saw the putt end (ball stopped or left the mat). It does not say
 * make or miss: the load cell decides. Accepted only while an unscored putt is
 * in play and the load cell is responding. Actuator byte is 0. */
#define BLE_PHONE_CMD_PUTT_ENDED 7u
/* Speaker mute: third byte is 1 to mute, 0 to unmute. Not kept across resets. */
#define BLE_PHONE_CMD_SET_MUTE 8u
#define BLE_PHONE_COMMAND_SIZE 3u
#define BLE_PHONE_STATUS_SIZE 16u
/* Command bytes: version, opcode, argument (actuator A1-A3; 0/1 for mute; 0 for
 * everything else). */
/* Status bytes (16): version, flags, last motion sequence LE16, motion
 * events received LE32, EEPROM makes LE32, EEPROM misses LE32.
 * Total putts is makes + misses. */
/* Status flag bit 3 means actuator lock is active / putt in progress. */
#define BLE_PHONE_STATUS_FLAG_ACTUATORS_LOCKED 0x08u
/* Status flag bit 4 means the make/miss totals have been loaded from the
 * EEPROM. While it is clear they read as zero and should not be shown. */
#define BLE_PHONE_STATUS_FLAG_STATS_VALID 0x10u
/* Status flag bit 5 means the speaker is muted. */
#define BLE_PHONE_STATUS_FLAG_MUTED 0x20u
/* Status flag bits 6-7 are the latest putt's result (putt_result_t): 0 none yet
 * or cancelled, 1 made, 2 missed. Cleared when the next putt starts. */
#define BLE_PHONE_STATUS_RESULT_SHIFT 6u

#endif
