/**
 * @file task_loadcell.c
 * @brief FreeRTOS task and CLI control for a NAU7802 load cell ADC (I2C) on PSoC 6.
 *
 * CLI commands:
 *   lc_read              print raw, offset, scale and weight
 *   lc_tare              zero the scale (unload the cell first)
 *   lc_cal <weight>      calibrate with a known weight on the cell
 *   lc_scale <cnt/unit>  set the scale factor manually
 *
 * Ball detection: while a putt is in play, a lasting rise of more than
 * LC_BALL_THRESHOLD above the baseline (one ball) is reported to the putt logic in
 * task_motion.c, which does the scoring. The baseline is whatever was in the cup
 * when the putt started, so made balls can be left in the cup.
 */

#include "task_loadcell.h"
#include "i2c.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "task_console.h"
#include "task_motion.h"

/******************************************************************************/
/* NAU7802 register map (datasheet section 3 / 4)                             */
/******************************************************************************/
#define NAU_REG_PU_CTRL     0x00
#define NAU_REG_CTRL1       0x01
#define NAU_REG_CTRL2       0x02
#define NAU_REG_ADCO_B2     0x12    /* 0x12..0x14 = ADC result, MSB first */
#define NAU_REG_ADC_CTRL1   0x15
#define NAU_REG_PWR_CTRL    0x1C
#define NAU_REG_REV_ID      0x1F

/* PU_CTRL bits */
#define PU_RR       (1u << 0)   /* register reset            */
#define PU_PUD      (1u << 1)   /* power up digital          */
#define PU_PUA      (1u << 2)   /* power up analog           */
#define PU_PUR      (1u << 3)   /* power up ready (RO)       */
#define PU_CS       (1u << 4)   /* cycle start               */
#define PU_CR       (1u << 5)   /* cycle ready (RO)          */
#define PU_AVDDS    (1u << 7)   /* 1 = AVDD from internal LDO */

/* CTRL2 bits */
#define CTRL2_CALS      (1u << 2)
#define CTRL2_CAL_ERR   (1u << 3)
/* CALMOD[1:0] = 00 -> internal offset calibration */

/******************************************************************************/
/* Function Declarations                                                      */
/******************************************************************************/
static void task_loadcell(void *param);

static bool lc_mem_write(uint8_t reg, const uint8_t *data, uint16_t len);
static bool lc_mem_read(uint8_t reg, uint8_t *data, uint16_t len);
static bool lc_reg_write(uint8_t reg, uint8_t val);
static bool lc_reg_read(uint8_t reg, uint8_t *val);
static bool lc_is_ready(void);
static bool lc_read_sample(int32_t *raw);
static bool lc_chip_init(void);
static bool lc_read_blocking(int32_t *raw);
static bool lc_average_blocking(uint8_t samples, int32_t *avg);
static bool lc_poll_sample(void);
static void lc_check_ball(void);
static void lc_reset_filter(void);
static void lc_handle_cmd(const loadcell_msg_t *msg);

static int  fmt_milli(char *buf, size_t len, float v);

static BaseType_t cli_handler_loadcell(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString);

/******************************************************************************/
/* Global / Static Variables                                                  */
/******************************************************************************/

QueueHandle_t q_loadcell;

static volatile int32_t lc_raw_filtered = 0;
static volatile int32_t lc_offset       = 0;
static volatile float   lc_scale        = 1.0f;
static volatile bool    lc_have_sample  = false;
static volatile bool    lc_online       = false;

static int32_t  avg_ring[LC_AVG_SAMPLES];
static uint8_t  avg_idx   = 0;
static uint8_t  avg_count = 0;

static volatile TickType_t lc_sample_tick = 0;
static int32_t  ball_baseline = 0;      /* sign-corrected reading before the next ball */
static bool     baseline_valid = false;
static uint8_t  ball_confirm  = 0;      /* samples in a row that look like a new ball */
static uint8_t  drop_confirm  = 0;      /* samples in a row that look like a removal  */

static const CLI_Command_Definition_t xLcRead = {
    "lc_read", "\r\nlc_read\r\n", cli_handler_loadcell, 0 };
static const CLI_Command_Definition_t xLcTare = {
    "lc_tare", "\r\nlc_tare\r\n", cli_handler_loadcell, 0 };
static const CLI_Command_Definition_t xLcCal = {
    "lc_cal", "\r\nlc_cal <weight>\r\n", cli_handler_loadcell, 1 };
static const CLI_Command_Definition_t xLcScale = {
    "lc_scale", "\r\nlc_scale <counts/unit>\r\n", cli_handler_loadcell, 1 };

/******************************************************************************/
/* Static Function Definitions                                                */
/******************************************************************************/

/* ---- Low level I2C ------------------------------------------------------ */

/* Every transfer takes Semaphore_I2C so other tasks can share the bus. Each
 * call is one complete transaction (reads use a repeated START). Transfers are
 * retried a few times because the chip is at the far end of a long PCA9615
 * cable, where an occasional NAK from noise is more likely than on-board. */
static bool lc_mem_write(uint8_t reg, const uint8_t *data, uint16_t len)
{
    for (uint8_t attempt = 0; attempt < LC_I2C_RETRIES; attempt++)
    {
        if (xSemaphoreTake(Semaphore_I2C, pdMS_TO_TICKS(LC_I2C_LOCK_MS)) != pdTRUE)
        {
            continue;
        }
        cy_rslt_t rslt = cyhal_i2c_master_mem_write(
            &i2c_master_obj, LC_I2C_ADDR, reg, 1, data, len, LC_I2C_TIMEOUT_MS);
        xSemaphoreGive(Semaphore_I2C);
        if (CY_RSLT_SUCCESS == rslt)
        {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false;
}

static bool lc_mem_read(uint8_t reg, uint8_t *data, uint16_t len)
{
    for (uint8_t attempt = 0; attempt < LC_I2C_RETRIES; attempt++)
    {
        if (xSemaphoreTake(Semaphore_I2C, pdMS_TO_TICKS(LC_I2C_LOCK_MS)) != pdTRUE)
        {
            continue;
        }
        cy_rslt_t rslt = cyhal_i2c_master_mem_read(
            &i2c_master_obj, LC_I2C_ADDR, reg, 1, data, len, LC_I2C_TIMEOUT_MS);
        xSemaphoreGive(Semaphore_I2C);
        if (CY_RSLT_SUCCESS == rslt)
        {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false;
}

static bool lc_reg_write(uint8_t reg, uint8_t val)
{
    return lc_mem_write(reg, &val, 1);
}

static bool lc_reg_read(uint8_t reg, uint8_t *val)
{
    return lc_mem_read(reg, val, 1);
}

/* PU_CTRL.CR = 1 -> a new conversion is waiting (same info as the DRDY pin) */
static bool lc_is_ready(void)
{
    uint8_t v;
    if (!lc_reg_read(NAU_REG_PU_CTRL, &v))
    {
        return false;
    }
    return (v & PU_CR) != 0;
}

/* Burst read the 24-bit result (0x12..0x14, MSB first). Call only when ready.
 * Reading 0x12 latches the whole sample, so all 3 bytes belong together. */
static bool lc_read_sample(int32_t *raw)
{
    uint8_t b[3];

    if (!lc_mem_read(NAU_REG_ADCO_B2, b, 3))
    {
        return false;
    }

    uint32_t value = ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | b[2];

    /* 24-bit two's complement -> int32 */
    if (value & 0x800000u)
    {
        value |= 0xFF000000u;
    }
    *raw = (int32_t)value;
    return true;
}

/* ---- Chip bring-up (datasheet 2.1 power-on sequence) -------------------- */

static bool lc_chip_init(void)
{
    uint8_t v = 0;

    /* 1. Register reset, then release reset with digital section powered */
    if (!lc_reg_write(NAU_REG_PU_CTRL, PU_RR))  return false;
    vTaskDelay(pdMS_TO_TICKS(2));
    if (!lc_reg_write(NAU_REG_PU_CTRL, PU_PUD)) return false;
    vTaskDelay(pdMS_TO_TICKS(2));

    /* 2. Configure: LDO voltage + PGA gain, sample rate, ADC reg per datasheet */
    if (!lc_reg_write(NAU_REG_CTRL1, (uint8_t)((LC_LDO_CODE << 3) | LC_GAIN_CODE))) return false;
    if (!lc_reg_write(NAU_REG_CTRL2, (uint8_t)(LC_RATE_CODE << 4)))                 return false;
    if (!lc_reg_write(NAU_REG_ADC_CTRL1, 0x30))                                     return false;

    /* 3. Power up analog, AVDD from internal LDO (feeds the load cell) */
    if (!lc_reg_write(NAU_REG_PU_CTRL, PU_AVDDS | PU_PUA | PU_PUD)) return false;

    /* 4. Wait for power-up ready (~200 us typ) */
    uint32_t t = 0;
    do
    {
        vTaskDelay(pdMS_TO_TICKS(1));
        if (!lc_reg_read(NAU_REG_PU_CTRL, &v)) return false;
        if (t++ > 100) return false;
    } while (!(v & PU_PUR));

    /* LDO / analog settle (datasheet: ~600 ms to first good data at 10 SPS) */
    vTaskDelay(pdMS_TO_TICKS(600));

    /* 5. Internal offset calibration (CALMOD = 00). Recalibrate any time gain,
     *    sample rate or supply changes. */
    if (!lc_reg_write(NAU_REG_CTRL2, (uint8_t)((LC_RATE_CODE << 4) | CTRL2_CALS))) return false;

    t = 0;
    do
    {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (!lc_reg_read(NAU_REG_CTRL2, &v)) return false;
        if (t++ > 300) return false;          /* ~3 s */
    } while (v & CTRL2_CALS);

    if (v & CTRL2_CAL_ERR)
    {
        return false;
    }

    /* 6. Kick off continuous conversions */
    if (!lc_reg_write(NAU_REG_PU_CTRL, PU_AVDDS | PU_CS | PU_PUA | PU_PUD)) return false;

    return true;
}

/* ---- Sample acquisition ------------------------------------------------- */

/* Wait (yielding to other tasks) for a fresh sample, then read it. */
static bool lc_read_blocking(int32_t *raw)
{
    uint32_t waited = 0;
    while (!lc_is_ready())
    {
        if (waited++ >= LC_TIMEOUT_MS)
        {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return lc_read_sample(raw);
}

static bool lc_average_blocking(uint8_t samples, int32_t *avg)
{
    int64_t sum = 0;
    int32_t v;

    /* Drop one sample so we don't average a stale pre-command value */
    if (!lc_read_blocking(&v))
    {
        return false;
    }

    for (uint8_t i = 0; i < samples; i++)
    {
        if (!lc_read_blocking(&v))
        {
            return false;
        }
        sum += v;
    }
    *avg = (int32_t)(sum / samples);
    return true;
}

static void lc_reset_filter(void)
{
    avg_idx   = 0;
    avg_count = 0;
}

/* Non-blocking: grab a sample if one is ready and update the moving average.
 * Returns true if a new sample was added. */
static bool lc_poll_sample(void)
{
    int32_t v;

    if (!lc_is_ready())
    {
        return false;
    }
    if (!lc_read_sample(&v))
    {
        return false;
    }

    avg_ring[avg_idx] = v;
    avg_idx = (avg_idx + 1) % LC_AVG_SAMPLES;
    if (avg_count < LC_AVG_SAMPLES)
    {
        avg_count++;
    }

    int64_t sum = 0;
    for (uint8_t i = 0; i < avg_count; i++)
    {
        sum += avg_ring[i];
    }
    lc_raw_filtered = (int32_t)(sum / avg_count);
    lc_sample_tick  = xTaskGetTickCount();
    lc_have_sample  = true;
    return true;
}

/* Called once per new sample. Between putts the baseline simply follows the
 * reading, so balls can be left in or taken out of the cup. During a putt it is
 * held, apart from slow drift, and a lasting rise past the threshold is a ball. */
static void lc_check_ball(void)
{
    /* Sign-corrected so a ball always pushes the level up (see LC_BALL_SIGN). */
    int32_t level = LC_BALL_SIGN * lc_raw_filtered;

    /* Don't judge until the moving average is full (boot, after tare/cal) */
    if (avg_count < LC_AVG_SAMPLES)
    {
        ball_confirm = 0;
        drop_confirm = 0;
        return;
    }

    if (!baseline_valid || !task_motion_putt_in_play())
    {
        ball_baseline  = level;
        baseline_valid = true;
        ball_confirm   = 0;
        drop_confirm   = 0;
        return;
    }

    int32_t step = level - ball_baseline;

    if (step > -LC_DRIFT_BAND && step < LC_DRIFT_BAND)
    {
        ball_baseline += (step > 0) - (step < 0);
    }

    /* One ball per putt: any lasting rise past the threshold is the ball */
    ball_confirm = (step > LC_BALL_THRESHOLD) ? ball_confirm + 1 : 0;
    drop_confirm = (step <= -LC_DRIFT_BAND) ? drop_confirm + 1 : 0;

    if (ball_confirm >= LC_BALL_CONFIRM)
    {
        ball_confirm  = 0;
        ball_baseline = level;
        task_debug_printf(none, "Ball in cup: step=%ld\r\n", (long)step);
        task_motion_ball_detected();
    }
    else if (drop_confirm >= LC_DROP_CONFIRM)
    {
        /* Balls were taken out mid-putt: measure the next ball from here */
        drop_confirm  = 0;
        ball_baseline = level;
        task_debug_printf(none, "Cup lightened: step=%ld\r\n", (long)step);
    }
}

/* ---- Commands received from the CLI ------------------------------------- */

static void lc_handle_cmd(const loadcell_msg_t *msg)
{
    char s[24];
    int32_t avg;

    switch (msg->cmd)
    {
        case LC_CMD_TARE:
            if (lc_average_blocking(LC_CAL_SAMPLES, &avg))
            {
                lc_offset = avg;
                lc_reset_filter();
                task_debug_printf(none, "lc_tare: offset=%ld\r\n", (long)avg);
            }
            else
            {
                task_debug_printf(none, "lc_tare: no sample - check wiring\r\n");
            }
            break;

        case LC_CMD_CAL:
            if (msg->value == 0.0f)
            {
                task_debug_printf(none, "lc_cal: weight must be non-zero\r\n");
            }
            else if (!lc_average_blocking(LC_CAL_SAMPLES, &avg))
            {
                task_debug_printf(none, "lc_cal: no sample - check wiring\r\n");
            }
            else if (avg == lc_offset)
            {
                task_debug_printf(none, "lc_cal: no change from tare - is the weight on?\r\n");
            }
            else
            {
                lc_scale = (float)(avg - lc_offset) / msg->value;
                lc_reset_filter();
                fmt_milli(s, sizeof(s), lc_scale);
                task_debug_printf(none, "lc_cal: scale=%s counts/unit\r\n", s);
            }
            break;

        case LC_CMD_SET_SCALE:
            if (msg->value == 0.0f)
            {
                task_debug_printf(none, "lc_scale: must be non-zero\r\n");
            }
            else
            {
                lc_scale = msg->value;
                fmt_milli(s, sizeof(s), lc_scale);
                task_debug_printf(none, "lc_scale: scale=%s counts/unit\r\n", s);
            }
            break;
    }
}

static void task_loadcell(void *param)
{
    loadcell_msg_t msg;
    TickType_t last_print = 0;
    (void)param;

    /* Bring up the NAU7802; retry until it answers */
    while (!lc_chip_init())
    {
        task_debug_printf(none, "NAU7802 init failed - check PCA9615 cable / remote power\r\n");
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    lc_online = true;

    /* Auto-tare: the cup at boot becomes zero weight for lc_read. Ball detection
     * has its own baseline, so it does not need the cup to be empty. */
    int32_t avg;
    while (!lc_average_blocking(LC_CAL_SAMPLES, &avg))
    {
        task_debug_printf(none, "Auto-tare: no sample - retrying\r\n");
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    lc_offset = avg;
    lc_reset_filter();
    task_debug_printf(none, "Auto-tare: offset=%ld\r\n", (long)avg);

    for (;;)
    {
        /* The queue wait doubles as the poll delay, so we never spin */
        if (xQueueReceive(q_loadcell, &msg, pdMS_TO_TICKS(LC_POLL_MS)) == pdTRUE)
        {
            lc_handle_cmd(&msg);
        }

        if (lc_poll_sample())
        {
            lc_check_ball();
        }

#if LC_PRINT_MS
        if (lc_have_sample &&
            (xTaskGetTickCount() - last_print) >= pdMS_TO_TICKS(LC_PRINT_MS))
        {
            last_print = xTaskGetTickCount();
            task_debug_printf(none, "raw=%ld net=%ld step=%ld\r\n", (long)lc_raw_filtered,
                              (long)(lc_raw_filtered - lc_offset),
                              (long)(LC_BALL_SIGN * lc_raw_filtered - ball_baseline));
        }
#endif
    }
}

/* Print float with 3 decimals without needing printf float support */
static int fmt_milli(char *buf, size_t len, float v)
{
    int32_t  m = (int32_t)(v * 1000.0f + (v >= 0.0f ? 0.5f : -0.5f));
    uint32_t a = (m < 0) ? (uint32_t)(-m) : (uint32_t)m;
    return snprintf(buf, len, "%s%lu.%03lu",
                    (m < 0) ? "-" : "",
                    (unsigned long)(a / 1000u),
                    (unsigned long)(a % 1000u));
}

static BaseType_t cli_handler_loadcell(
    char *pcWriteBuffer,
    size_t xWriteBufferLen,
    const char *pcCommandString)
{
    const char *pcParam;
    BaseType_t  len = 0;
    loadcell_msg_t msg;
    char arg[16];

    pcWriteBuffer[0] = '\0';

    if (strncmp(pcCommandString, "lc_read", 7) == 0)
    {
        char w[24], s[24];
        float scale = lc_scale;
        int32_t raw = lc_raw_filtered;
        int32_t off = lc_offset;

        if (!lc_online)
        {
            snprintf(pcWriteBuffer, xWriteBufferLen, "NAU7802 not responding - check I2C wiring.\r\n");
            return pdFALSE;
        }
        if (!lc_have_sample)
        {
            snprintf(pcWriteBuffer, xWriteBufferLen, "No sample yet - check wiring.\r\n");
            return pdFALSE;
        }
        fmt_milli(w, sizeof(w), (float)(raw - off) / scale);
        fmt_milli(s, sizeof(s), scale);
        snprintf(pcWriteBuffer, xWriteBufferLen,
                 "raw=%ld offset=%ld scale=%s weight=%s\r\n",
                 (long)raw, (long)off, s, w);
        return pdFALSE;
    }

    if (strncmp(pcCommandString, "lc_tare", 7) == 0)
    {
        msg.cmd   = LC_CMD_TARE;
        msg.value = 0.0f;
    }
    else if (strncmp(pcCommandString, "lc_cal", 6) == 0 ||
             strncmp(pcCommandString, "lc_scale", 8) == 0)
    {
        bool is_cal = (strncmp(pcCommandString, "lc_cal", 6) == 0);

        pcParam = FreeRTOS_CLIGetParameter(pcCommandString, 1, &len);
        if (pcParam == NULL || len <= 0 || len >= (BaseType_t)sizeof(arg))
        {
            snprintf(pcWriteBuffer, xWriteBufferLen, "Missing or invalid argument.\r\n");
            return pdFALSE;
        }
        memcpy(arg, pcParam, (size_t)len);
        arg[len] = '\0';

        msg.cmd   = is_cal ? LC_CMD_CAL : LC_CMD_SET_SCALE;
        msg.value = strtof(arg, NULL);
    }
    else
    {
        return pdFALSE;
    }

    if (xQueueSendToBack(q_loadcell, &msg, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "OK (result will print shortly)\r\n");
    }
    else
    {
        snprintf(pcWriteBuffer, xWriteBufferLen, "Load cell task busy.\r\n");
    }
    return pdFALSE;
}

/******************************************************************************/
/* Public Function Definitions                                                */
/******************************************************************************/
int32_t task_loadcell_get_raw(void)
{
    return lc_raw_filtered;
}

bool task_loadcell_get_weight(float *weight)
{
    if (!lc_have_sample)
    {
        return false;
    }
    *weight = (float)(lc_raw_filtered - lc_offset) / lc_scale;
    return true;
}

bool task_loadcell_is_live(void)
{
    return lc_have_sample &&
           (xTaskGetTickCount() - lc_sample_tick) < pdMS_TO_TICKS(LC_STALE_MS);
}

BaseType_t task_loadcell_init(void)
{
    /* The shared bus (and Semaphore_I2C) is owned by i2c_init() in main.c */
    if (Semaphore_I2C == NULL || q_loadcell != NULL)
    {
        return pdFAIL;
    }

    q_loadcell = xQueueCreate(2, sizeof(loadcell_msg_t));
    if (q_loadcell == NULL)
    {
        return pdFAIL;
    }

    FreeRTOS_CLIRegisterCommand(&xLcRead);
    FreeRTOS_CLIRegisterCommand(&xLcTare);
    FreeRTOS_CLIRegisterCommand(&xLcCal);
    FreeRTOS_CLIRegisterCommand(&xLcScale);

    return xTaskCreate(
        task_loadcell,
        "Task_LoadCell",
        configMINIMAL_STACK_SIZE * 2,
        NULL,
        configMAX_PRIORITIES - 6,   /* just below the stepper task */
        NULL);
}
