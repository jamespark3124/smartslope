/**
 * @file task_eeprom.c
 * @brief
 * Driver for the M95512 64 KB SPI EEPROM.
 *
 * The CLI handlers parse the user's command, send a request packet to the
 * EEPROM task over q_eeprom_req, and block on q_eeprom_rsp for the result.
 * The EEPROM task is the only code that touches the SPI bus for the EEPROM.
 *
 * Putt statistics (makes / misses) live in a 16-byte record:
 *   [0..1] magic  [2..5] sequence  [6..9] makes  [10..13] misses  [14..15] CRC16
 * Two copies (slot A and B) are kept on separate pages. On boot the valid copy
 * with the highest sequence number wins; each save overwrites the other one.
 */
#include "task_eeprom.h"
#include "task_console.h"
#include "spi.h"
#include "ece453_pins.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/******************************************************************************/
/* Function Declarations                                                      */
/******************************************************************************/
static void task_eeprom(void *param);

static BaseType_t cli_handler_eeprom_read(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);

static BaseType_t cli_handler_eeprom_write(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);

static BaseType_t cli_handler_putt(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);

/******************************************************************************/
/* Global Variables                                                           */
/******************************************************************************/
QueueHandle_t q_eeprom_req;
QueueHandle_t q_eeprom_rsp;

/* Only one request may be in flight, since every caller shares q_eeprom_rsp */
static SemaphoreHandle_t eeprom_req_mutex;

/* SPI buffers: 3 header bytes (instruction + 16-bit address) + one page.
   Only the EEPROM task uses them. */
#define EEPROM_HDR_LEN 3u
static uint8_t spi_tx[EEPROM_HDR_LEN + EEPROM_PAGE_SIZE];
static uint8_t spi_rx[EEPROM_HDR_LEN + EEPROM_PAGE_SIZE];

/* Putt statistics record */
#define STATS_MAGIC     0x5054u     /* "PT" */
#define STATS_REC_LEN   16u

static putt_stats_t stats_ram;      /* current totals (putts = makes + misses) */
static uint32_t     stats_seq;      /* sequence number of the newest saved copy */
static uint16_t     stats_next_slot = EEPROM_STATS_SLOT_A;
/* False until stats_load() has run, so a reader can tell "not loaded yet"
   from real zero totals */
static bool         stats_loaded;

static const CLI_Command_Definition_t cmd_eeprom_read =
    {
        "eeprom_read",                                /* command text */
        "\r\neeprom_read <4-digit hex addr>\r\n",     /* command help text */
        cli_handler_eeprom_read,                      /* The function to run. */
        1                                             /* Number of parameters */
};

static const CLI_Command_Definition_t cmd_eeprom_write =
    {
        "eeprom_write",                                                  /* command text */
        "\r\neeprom_write <4-digit hex addr> <2-digit hex value>\r\n",   /* command help text */
        cli_handler_eeprom_write,                                        /* The function to run. */
        2                                                                /* Number of parameters */
};

static const CLI_Command_Definition_t cmd_putt =
    {
        "putt",
        "\r\nputt <show|make|miss|reset>\r\n",
        cli_handler_putt,
        1
};

/******************************************************************************/
/* Hardware Access                                                            */
/******************************************************************************/
/* Runs one SPI transaction with CS held low for its full length. The caller
   must hold Semaphore_SPI. tx and rx must both be `length` bytes long. */
static cy_rslt_t eeprom_transfer(const uint8_t *tx, uint8_t *rx, size_t length)
{
    cy_rslt_t rslt;

    cyhal_gpio_write(PIN_EEPROM_CS_N, 0);
    rslt = cyhal_spi_transfer(&mSPI, tx, length, rx, length, 0xFF);
    cyhal_gpio_write(PIN_EEPROM_CS_N, 1);

    return rslt;
}

static cy_rslt_t eeprom_read_status(uint8_t *status)
{
    uint8_t tx[2] = {EEPROM_CMD_RDSR, 0xFF};
    uint8_t rx[2];
    cy_rslt_t rslt;

    rslt = eeprom_transfer(tx, rx, sizeof(tx));
    *status = rx[1];

    return rslt;
}

/* Polls the WIP bit until the internal write cycle (tW) has finished */
static BaseType_t eeprom_wait_ready(void)
{
    TickType_t start = xTaskGetTickCount();
    uint8_t status;

    do
    {
        if (eeprom_read_status(&status) != CY_RSLT_SUCCESS)
        {
            return pdFAIL;
        }

        if ((status & EEPROM_SR_WIP) == 0)
        {
            return pdPASS;
        }

        vTaskDelay(1);
    } while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(EEPROM_WRITE_TIMEOUT_MS));

    return pdFAIL;
}

/* Reads up to one page worth of bytes starting at address */
static BaseType_t eeprom_read(uint16_t address, uint8_t *data, size_t length)
{
    cy_rslt_t rslt;

    configASSERT(length > 0 && length <= EEPROM_PAGE_SIZE);

    spi_tx[0] = EEPROM_CMD_READ;
    spi_tx[1] = (uint8_t)(address >> 8);
    spi_tx[2] = (uint8_t)address;
    memset(&spi_tx[EEPROM_HDR_LEN], 0xFF, length);

    xSemaphoreTake(Semaphore_SPI, portMAX_DELAY);
    rslt = eeprom_transfer(spi_tx, spi_rx, EEPROM_HDR_LEN + length);
    xSemaphoreGive(Semaphore_SPI);

    /* Data is clocked out after the instruction and 2 address bytes */
    memcpy(data, &spi_rx[EEPROM_HDR_LEN], length);

    return (rslt == CY_RSLT_SUCCESS) ? pdPASS : pdFAIL;
}

/* Writes bytes that all fall inside one 128-byte page, then reads them back */
static BaseType_t eeprom_write(uint16_t address, const uint8_t *data, size_t length)
{
    uint8_t wren_tx = EEPROM_CMD_WREN;
    uint8_t wren_rx;
    uint8_t verify[EEPROM_PAGE_SIZE];
    BaseType_t status = pdFAIL;

    configASSERT(length > 0 && length <= EEPROM_PAGE_SIZE);
    configASSERT((address % EEPROM_PAGE_SIZE) + length <= EEPROM_PAGE_SIZE);

    spi_tx[0] = EEPROM_CMD_WRITE;
    spi_tx[1] = (uint8_t)(address >> 8);
    spi_tx[2] = (uint8_t)address;
    memcpy(&spi_tx[EEPROM_HDR_LEN], data, length);

    xSemaphoreTake(Semaphore_SPI, portMAX_DELAY);

    /* WEL must be set before every write; the device clears it after tW */
    if (eeprom_transfer(&wren_tx, &wren_rx, 1) == CY_RSLT_SUCCESS &&
        eeprom_transfer(spi_tx, spi_rx, EEPROM_HDR_LEN + length) == CY_RSLT_SUCCESS)
    {
        status = eeprom_wait_ready();
    }

    xSemaphoreGive(Semaphore_SPI);

    /* Writes to a block-protected region are silently discarded by the
       device, so confirm the data actually landed */
    if (status == pdPASS)
    {
        status = eeprom_read(address, verify, length);

        if (status == pdPASS && memcmp(verify, data, length) != 0)
        {
            status = pdFAIL;
        }
    }

    return status;
}

/******************************************************************************/
/* Putt Statistics                                                            */
/******************************************************************************/

/* CRC-16/CCITT-FALSE */
static uint16_t crc16(const uint8_t *data, size_t length)
{
    uint16_t crc = 0xFFFF;

    for (size_t i = 0; i < length; i++)
    {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t bit = 0; bit < 8; bit++)
        {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u32(uint8_t *p, uint32_t v) { put_u16(p, (uint16_t)v); put_u16(p + 2, (uint16_t)(v >> 16)); }
static uint16_t get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get_u32(const uint8_t *p) { return get_u16(p) | ((uint32_t)get_u16(p + 2) << 16); }

/* Reads one slot. Returns pdPASS only if the magic and CRC are good. */
static BaseType_t stats_read_slot(uint16_t address, uint32_t *seq, putt_stats_t *stats)
{
    uint8_t rec[STATS_REC_LEN];

    if (eeprom_read(address, rec, sizeof(rec)) != pdPASS ||
        get_u16(&rec[0]) != STATS_MAGIC ||
        get_u16(&rec[14]) != crc16(rec, 14))
    {
        return pdFAIL;
    }

    *seq           = get_u32(&rec[2]);
    stats->makes   = get_u32(&rec[6]);
    stats->misses  = get_u32(&rec[10]);
    stats->putts   = stats->makes + stats->misses;
    return pdPASS;
}

/* Loads the newest valid copy into RAM. A blank chip starts at zero. */
static void stats_load(void)
{
    putt_stats_t a, b;
    uint32_t seq_a, seq_b;
    BaseType_t ok_a = stats_read_slot(EEPROM_STATS_SLOT_A, &seq_a, &a);
    BaseType_t ok_b = stats_read_slot(EEPROM_STATS_SLOT_B, &seq_b, &b);

    /* stats_ram is also read by eeprom_putt_peek() from other tasks */
    taskENTER_CRITICAL();
    if (ok_a == pdPASS && (ok_b != pdPASS || seq_a >= seq_b))
    {
        stats_ram = a;
        stats_seq = seq_a;
        stats_next_slot = EEPROM_STATS_SLOT_B;
    }
    else if (ok_b == pdPASS)
    {
        stats_ram = b;
        stats_seq = seq_b;
        stats_next_slot = EEPROM_STATS_SLOT_A;
    }
    else
    {
        memset(&stats_ram, 0, sizeof(stats_ram));
        stats_seq = 0;
        stats_next_slot = EEPROM_STATS_SLOT_A;
    }
    stats_loaded = true;
    taskEXIT_CRITICAL();
}

/* Saves new totals to the older slot. RAM is only updated if the write
   succeeds, so RAM always matches what is in the EEPROM. */
static BaseType_t stats_save(uint32_t makes, uint32_t misses)
{
    uint8_t rec[STATS_REC_LEN];
    uint32_t seq = stats_seq + 1;

    put_u16(&rec[0], STATS_MAGIC);
    put_u32(&rec[2], seq);
    put_u32(&rec[6], makes);
    put_u32(&rec[10], misses);
    put_u16(&rec[14], crc16(rec, 14));

    if (eeprom_write(stats_next_slot, rec, sizeof(rec)) != pdPASS)
    {
        return pdFAIL;
    }

    taskENTER_CRITICAL();
    stats_ram.makes  = makes;
    stats_ram.misses = misses;
    stats_ram.putts  = makes + misses;
    taskEXIT_CRITICAL();
    stats_seq        = seq;
    stats_next_slot  = (stats_next_slot == EEPROM_STATS_SLOT_A) ? EEPROM_STATS_SLOT_B
                                                                : EEPROM_STATS_SLOT_A;
    return pdPASS;
}

/******************************************************************************/
/* Static Function Definitions                                                */
/******************************************************************************/

/* Waits for read/write requests and services them one at a time */
static void task_eeprom(void *param)
{
    eeprom_packet_t packet;

    (void)param;

    stats_load();

    for (;;)
    {
        xQueueReceive(q_eeprom_req, &packet, portMAX_DELAY);

        switch (packet.operation)
        {
            case EEPROM_OP_READ:
                packet.status = eeprom_read(packet.address, &packet.value, 1);
                break;

            case EEPROM_OP_WRITE:
                packet.status = eeprom_write(packet.address, &packet.value, 1);
                break;

            case EEPROM_OP_PUTT_MAKE:
                packet.status = stats_save(stats_ram.makes + 1, stats_ram.misses);
                break;

            case EEPROM_OP_PUTT_MISS:
                packet.status = stats_save(stats_ram.makes, stats_ram.misses + 1);
                break;

            case EEPROM_OP_PUTT_RESET:
                packet.status = stats_save(0, 0);
                break;

            case EEPROM_OP_PUTT_GET:
            default:
                packet.status = (packet.operation == EEPROM_OP_PUTT_GET) ? pdPASS : pdFAIL;
                break;
        }

        packet.stats = stats_ram;

        xQueueSend(packet.return_queue, &packet, portMAX_DELAY);
    }
}

/* Parses a CLI parameter that must be exactly `digits` hex characters */
static BaseType_t eeprom_parse_hex(
    const char *pcCommandString,
    UBaseType_t index,
    BaseType_t digits,
    uint32_t *result)
{
    const char *pcParameter;
    BaseType_t lParameterStringLength;
    char hex[5];

    pcParameter = FreeRTOS_CLIGetParameter(pcCommandString, index, &lParameterStringLength);

    if (pcParameter == NULL || lParameterStringLength != digits)
    {
        return pdFAIL;
    }

    for (BaseType_t i = 0; i < digits; i++)
    {
        if (!isxdigit((unsigned char)pcParameter[i]))
        {
            return pdFAIL;
        }
        hex[i] = pcParameter[i];
    }
    hex[digits] = '\0';

    *result = strtoul(hex, NULL, 16);
    return pdPASS;
}

/* Sends a request to the EEPROM task and waits for the response */
static void eeprom_request(eeprom_packet_t *packet)
{
    xSemaphoreTake(eeprom_req_mutex, portMAX_DELAY);
    packet->return_queue = q_eeprom_rsp;
    xQueueSend(q_eeprom_req, packet, portMAX_DELAY);
    xQueueReceive(q_eeprom_rsp, packet, portMAX_DELAY);
    xSemaphoreGive(eeprom_req_mutex);
}

/* FreeRTOS CLI Handler for the 'putt' command */
static BaseType_t cli_handler_putt(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
    const char *pcParameter;
    BaseType_t len;
    eeprom_packet_t packet;

    configASSERT(pcWriteBuffer);

    pcParameter = FreeRTOS_CLIGetParameter(pcCommandString, 1, &len);

    if (pcParameter != NULL && len == 4 && strncmp(pcParameter, "show", 4) == 0)
        packet.operation = EEPROM_OP_PUTT_GET;
    else if (pcParameter != NULL && len == 4 && strncmp(pcParameter, "make", 4) == 0)
        packet.operation = EEPROM_OP_PUTT_MAKE;
    else if (pcParameter != NULL && len == 4 && strncmp(pcParameter, "miss", 4) == 0)
        packet.operation = EEPROM_OP_PUTT_MISS;
    else if (pcParameter != NULL && len == 5 && strncmp(pcParameter, "reset", 5) == 0)
        packet.operation = EEPROM_OP_PUTT_RESET;
    else
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tUsage: putt <show|make|miss|reset>");
        return pdFALSE;
    }

    eeprom_request(&packet);

    if (packet.status == pdPASS)
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tputts=%lu makes=%lu misses=%lu",
                 (unsigned long)packet.stats.putts,
                 (unsigned long)packet.stats.makes,
                 (unsigned long)packet.stats.misses);
    }
    else
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tEEPROM write failed - stats not saved");
    }

    return pdFALSE;
}

/* FreeRTOS CLI Handler for the 'eeprom_read' command */
static BaseType_t cli_handler_eeprom_read(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
    eeprom_packet_t packet;
    uint32_t address;

    configASSERT(pcWriteBuffer);

    if (eeprom_parse_hex(pcCommandString, 1, 4, &address) == pdFAIL)
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tAddress must be 4 hex digits (0000-FFFF)");
        return pdFALSE;
    }

    packet.operation = EEPROM_OP_READ;
    packet.address = (uint16_t)address;
    eeprom_request(&packet);

    if (packet.status == pdPASS)
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\t0x%04X: 0x%02X", packet.address, packet.value);
    }
    else
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tEEPROM read failed at 0x%04X", packet.address);
    }

    return pdFALSE;
}

/* FreeRTOS CLI Handler for the 'eeprom_write' command */
static BaseType_t cli_handler_eeprom_write(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
    eeprom_packet_t packet;
    uint32_t address;
    uint32_t value;

    configASSERT(pcWriteBuffer);

    if (eeprom_parse_hex(pcCommandString, 1, 4, &address) == pdFAIL)
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tAddress must be 4 hex digits (0000-FFFF)");
        return pdFALSE;
    }

    if (eeprom_parse_hex(pcCommandString, 2, 2, &value) == pdFAIL)
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tValue must be 2 hex digits (00-FF)");
        return pdFALSE;
    }

    packet.operation = EEPROM_OP_WRITE;
    packet.address = (uint16_t)address;
    packet.value = (uint8_t)value;
    eeprom_request(&packet);

    if (packet.status == pdPASS)
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "\n\r\tWrote 0x%02X to 0x%04X", packet.value, packet.address);
    }
    else
    {
        snprintf(pcWriteBuffer, xWriteBufferLen,
                 "\n\r\tEEPROM write failed at 0x%04X (timeout or block-protected)", packet.address);
    }

    return pdFALSE;
}

/******************************************************************************/
/* Public Function Definitions                                                */
/******************************************************************************/
BaseType_t task_eeprom_init(void)
{
    cy_rslt_t rslt;

    /* CS idles high so the device is deselected until the first command */
    rslt = cyhal_gpio_init(PIN_EEPROM_CS_N, CYHAL_GPIO_DIR_OUTPUT, CYHAL_GPIO_DRIVE_STRONG, 1);
    if (rslt != CY_RSLT_SUCCESS) return pdFAIL;

    /* HOLD is active low; keep it high so transfers are never paused */
    rslt = cyhal_gpio_init(PIN_EEPROM_HOLD_N, CYHAL_GPIO_DIR_OUTPUT, CYHAL_GPIO_DRIVE_STRONG, 1);
    if (rslt != CY_RSLT_SUCCESS) return pdFAIL;

    /* WP is not routed to the MCU. EE_R11 holds it high, so the status
       register always stays writable. */

    q_eeprom_req = xQueueCreate(1, sizeof(eeprom_packet_t));
    q_eeprom_rsp = xQueueCreate(1, sizeof(eeprom_packet_t));
    eeprom_req_mutex = xSemaphoreCreateMutex();
    if (q_eeprom_req == NULL || q_eeprom_rsp == NULL || eeprom_req_mutex == NULL) return pdFAIL;

    if (FreeRTOS_CLIRegisterCommand(&cmd_eeprom_read) != pdPASS) return pdFAIL;
    if (FreeRTOS_CLIRegisterCommand(&cmd_eeprom_write) != pdPASS) return pdFAIL;
    if (FreeRTOS_CLIRegisterCommand(&cmd_putt) != pdPASS) return pdFAIL;

    return xTaskCreate(
        task_eeprom,
        "Task EEPROM",
        configMINIMAL_STACK_SIZE * 4,
        NULL,
        tskIDLE_PRIORITY + 1,
        NULL);
}

BaseType_t eeprom_putt_record(bool made)
{
    eeprom_packet_t packet;

    packet.operation = made ? EEPROM_OP_PUTT_MAKE : EEPROM_OP_PUTT_MISS;
    eeprom_request(&packet);
    return packet.status;
}

BaseType_t eeprom_putt_get(putt_stats_t *stats)
{
    eeprom_packet_t packet;

    packet.operation = EEPROM_OP_PUTT_GET;
    eeprom_request(&packet);
    *stats = packet.stats;
    return packet.status;
}

bool eeprom_putt_peek(putt_stats_t *stats)
{
    taskENTER_CRITICAL();
    bool loaded = stats_loaded;
    *stats = stats_ram;
    taskEXIT_CRITICAL();
    return loaded;
}

BaseType_t eeprom_putt_reset(void)
{
    eeprom_packet_t packet;

    packet.operation = EEPROM_OP_PUTT_RESET;
    eeprom_request(&packet);
    return packet.status;
}
