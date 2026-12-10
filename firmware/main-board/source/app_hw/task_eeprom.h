#ifndef TASK_EEPROM_H
#define TASK_EEPROM_H

#include "main.h"
#include <stdbool.h>

// M95512 instruction set (datasheet Table 6)
#define EEPROM_CMD_WREN         0x06
#define EEPROM_CMD_WRDI         0x04
#define EEPROM_CMD_RDSR         0x05
#define EEPROM_CMD_WRSR         0x01
#define EEPROM_CMD_READ         0x03
#define EEPROM_CMD_WRITE        0x02

// Status register bits (datasheet Table 2)
#define EEPROM_SR_WIP           0x01
#define EEPROM_SR_WEL           0x02

// 128-byte write page; a single WRITE must not cross a page boundary
#define EEPROM_PAGE_SIZE        128u

// tW is 4 ms max (datasheet Table 15); give the write cycle some margin
#define EEPROM_WRITE_TIMEOUT_MS 10

// Putt statistics are stored in two slots on separate pages. Each save goes
// to the older slot, so a power loss mid-write never loses the last good
// record. Keep eeprom_write away from 0x0000-0x00FF or it will clobber them.
#define EEPROM_STATS_SLOT_A     0x0000u
#define EEPROM_STATS_SLOT_B     0x0080u

typedef struct
{
    uint32_t putts;     // always makes + misses
    uint32_t makes;
    uint32_t misses;
} putt_stats_t;

typedef enum
{
    EEPROM_OP_READ,
    EEPROM_OP_WRITE,
    EEPROM_OP_PUTT_MAKE,
    EEPROM_OP_PUTT_MISS,
    EEPROM_OP_PUTT_GET,
    EEPROM_OP_PUTT_RESET,
} eeprom_operation_t;

// Request sent to the EEPROM task. The task fills in value / stats and
// status, then sends the packet back on return_queue.
typedef struct
{
    eeprom_operation_t operation;
    uint16_t address;
    uint8_t value;
    putt_stats_t stats;
    BaseType_t status;
    QueueHandle_t return_queue;
} eeprom_packet_t;

extern QueueHandle_t q_eeprom_req;
extern QueueHandle_t q_eeprom_rsp;

// Initializes the EEPROM GPIOs, queues, CLI commands, and task.
// spi_init() must be called before this function.
BaseType_t task_eeprom_init(void);

// Count one putt as a make or a miss and save it. Blocks ~5 ms for the write.
// Safe to call from any task once the scheduler is running.
BaseType_t eeprom_putt_record(bool made);

// Current totals (served from RAM, no SPI traffic).
BaseType_t eeprom_putt_get(putt_stats_t *stats);

// Current totals copied straight from RAM, without going through the EEPROM
// task. Never blocks, so it is safe in the Bluetooth stack's callbacks.
// Returns false (and zeros) until the totals have been loaded at startup.
bool eeprom_putt_peek(putt_stats_t *stats);

// Zero all counters and save.
BaseType_t eeprom_putt_reset(void);

#endif
