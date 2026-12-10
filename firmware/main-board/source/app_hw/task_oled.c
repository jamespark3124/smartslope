/** Display CLI text on the SSD1306 connected to the shared I2C bus through the PCA9615. */
#include "task_oled.h"
#include "app_hw/i2c.h"
#include "app_hw/task_console.h"
#include "mtb_ssd1306.h"
#include "GUI.h"
#include <string.h>

// The fixed 6x8 font fits 21 columns and 8 rows on the 128x64 panel.
#define OLED_TEXT_COLUMNS 21u
#define OLED_TEXT_ROWS    8u
#define OLED_TEXT_MAX     (OLED_TEXT_COLUMNS * OLED_TEXT_ROWS)

/* Both commands use the same worker and I2C lock. */
typedef enum
{
    OLED_REQUEST_TEXT,
    OLED_REQUEST_READY,
    OLED_REQUEST_PUTT_MADE,
    OLED_REQUEST_PUTT_MISSED
} oled_request_type_t;

// Struct to hold a copied request and any text the user enters
typedef struct
{
    oled_request_type_t type;
    char text[OLED_TEXT_MAX + 1u];
} oled_request_t;

// Queue owns a copy: the console's input buffer is reused after the callback.
static QueueHandle_t oled_requests;

static BaseType_t oled_post(oled_request_type_t type, TickType_t wait_ticks)
{
    if (oled_requests == NULL)
        return pdFAIL;
    oled_request_t request = {.type = type};
    return xQueueSend(oled_requests, &request, wait_ticks);
}

BaseType_t task_oled_show_ready(TickType_t wait_ticks)
{
    return oled_post(OLED_REQUEST_READY, wait_ticks);
}

BaseType_t task_oled_show_putt_made(TickType_t wait_ticks)
{
    return oled_post(OLED_REQUEST_PUTT_MADE, wait_ticks);
}

BaseType_t task_oled_show_putt_missed(TickType_t wait_ticks)
{
    return oled_post(OLED_REQUEST_PUTT_MISSED, wait_ticks);
}

static BaseType_t oled_command(char *output, size_t size, const char *command)
{
    /* Keep the complete remainder, including spaces between words. The CLI
     * has already matched the command name and its separating space. */
    const char *text = command + sizeof("oled_demo") - 1u;
    while (*text == ' ')
        ++text;

    size_t length = 0;
    while (length <= OLED_TEXT_MAX && text[length] != '\0')
    {
        unsigned char character = (unsigned char)text[length];
        if (character < 0x20u || character > 0x7Eu)
        {
            snprintf(output, size, "Use printable ASCII text (spaces allowed).\r\n");
            return pdFALSE;
        }
        ++length;
    }
    if (length == 0 || length > OLED_TEXT_MAX)
    {
        snprintf(output, size, "Usage: oled_demo <text>; maximum %u characters.\r\n",
            (unsigned)OLED_TEXT_MAX);
        return pdFALSE;
    }

    oled_request_t request = {.type = OLED_REQUEST_TEXT};
    memcpy(request.text, text, length);
    snprintf(output, size, xQueueSend(oled_requests, &request, 0) == pdPASS ?
        "OLED text queued.\r\n" : "OLED queue full; retry.\r\n");
    return pdFALSE;
}
static const CLI_Command_Definition_t oled_cli = {
    "oled_demo", "oled_demo <text>: replace OLED text (max 168 characters)\r\n",
    oled_command, -1 /* Variable word count; validate the entire message ourselves. */
};

/* The CLI queues work; only the worker is allowed to call emWin. */
static BaseType_t oled_ready_command(char *output, size_t size, const char *command)
{
    (void)command;
    snprintf(output, size, task_oled_show_ready(0u) == pdPASS ?
        "OLED Ready screen queued.\r\n" : "OLED queue full; retry.\r\n");
    return pdFALSE;
}
static const CLI_Command_Definition_t oled_ready_cli = {
    "oled_ready", "oled_ready: display a large centered Ready message\r\n",
    oled_ready_command, 0
};

/* Call from the OLED worker to display a short status message centered in
 * the largest bold font (32, 24 or 16 px) that fits the panel width. */
static void draw_status(const char *text)
{
    static const GUI_FONT *const fonts[] = {
        GUI_FONT_32B_ASCII, GUI_FONT_24B_ASCII, GUI_FONT_16B_ASCII
    };
    GUI_SetBkColor(GUI_BLACK);
    GUI_SetColor(GUI_WHITE);
    GUI_Clear();
    for (unsigned i = 0; i < sizeof(fonts) / sizeof(fonts[0]); ++i)
    {
        GUI_SetFont(fonts[i]);
        if (GUI_GetStringDistX(text) <= 124)
            break;
    }
    int x = (128 - GUI_GetStringDistX(text)) / 2;
    int y = (64 - GUI_GetFontSizeY()) / 2;
    GUI_DispStringAt(text, x, y);
}

/* Call from the OLED worker to display the input text from the CLI. */
static void draw_text(const char *text)
{
    GUI_SetBkColor(GUI_BLACK);
    GUI_SetColor(GUI_WHITE); /* Lit pixels take the panel's fixed zone color. */
    GUI_SetFont(GUI_FONT_6X8);
    GUI_Clear();

    /* Explicit character wrapping makes the screen limit predictable. Words
     * may span rows; input validation guarantees the complete message fits. */
    for (unsigned row = 0; row < OLED_TEXT_ROWS && *text != '\0'; ++row)
    {
        char line[OLED_TEXT_COLUMNS + 1u];
        unsigned count = 0;
        while (count < OLED_TEXT_COLUMNS && text[count] != '\0')
        {
            line[count] = text[count];
            ++count;
        }
        line[count] = '\0';
        GUI_DispStringAt(line, 0, (int)(row * 8u));
        text += count;
    }
}

static void oled_worker(void *argument)
{
    (void)argument;
    oled_request_t request;
    bool gui_initialized = false;
    bool retry_ready = false;

    // Runs after the scheduler starts; allow buffer power-up/idle detection.
    vTaskDelay(pdMS_TO_TICKS(25u));

    for (;;)
    {
        // Suspend oled_worker until a command is posted in the CLI
        if (!retry_ready && xQueueReceive(oled_requests, &request, portMAX_DELAY) != pdPASS)
        {    
            continue;
        }

        // Take the semaphore in case there are other I2C peripherals. This guarantees exclusive control
        if (xSemaphoreTake(Semaphore_I2C, pdMS_TO_TICKS(50u)) != pdTRUE)
        {
            task_print_warning("OLED bus lock timed out.\r\n");
            retry_ready = request.type != OLED_REQUEST_TEXT;
            if (retry_ready)
                vTaskDelay(pdMS_TO_TICKS(500u));
            continue;
        }

        // Initialize the OLED display
        cy_rslt_t result = mtb_ssd1306_init_i2c(&i2c_master_obj);
        uint32_t asserts_before = app_assert_count;
        int gui_result = 0;
        if (result == CY_RSLT_SUCCESS)
        {
            /* Use the library's original display configuration and timer.
             * Initialize emWin once; its timer remains allocated afterward. */
            if (!gui_initialized)
            {
                gui_result = GUI_Init();
                gui_initialized = (gui_result == 0);
            }
            if (gui_result == 0)
            {
                if (request.type == OLED_REQUEST_READY)
                    draw_status("Ready");
                else if (request.type == OLED_REQUEST_PUTT_MADE)
                    draw_status("Putt Made");
                else if (request.type == OLED_REQUEST_PUTT_MISSED)
                    draw_status("Putt Missed");
                else
                    draw_text(request.text);
            }
        }

        // Return the semaphore
        xSemaphoreGive(Semaphore_I2C);

        /* The SSD1306 driver has no error return; failed writes surface as asserts. */
        if (app_assert_count != asserts_before)
            task_print_warning("OLED: %lu I2C write(s) failed during draw.\r\n",
                               (unsigned long)(app_assert_count - asserts_before));

        // Check for errors
        if (result != CY_RSLT_SUCCESS || gui_result != 0)
        {
            task_print_error("OLED setup failed: binding=0x%08lx GUI=%d.\r\n", (unsigned long)result, gui_result);
            retry_ready = request.type != OLED_REQUEST_TEXT;
            if (retry_ready)
                vTaskDelay(pdMS_TO_TICKS(500u));
        }
        else
        {
            retry_ready = false;
            if (request.type == OLED_REQUEST_READY)
                task_print_info("OLED Ready displayed.\r\n");
            else if (request.type == OLED_REQUEST_PUTT_MADE)
                task_print_info("OLED Putt Made displayed.\r\n");
            else if (request.type == OLED_REQUEST_PUTT_MISSED)
                task_print_info("OLED Putt Missed displayed.\r\n");
        }
    }
}

BaseType_t task_oled_init(void)
{
    // Called once during startup, the shared I2C bus must already be initialized by i2c_init().
    if (oled_requests != NULL || Semaphore_I2C == NULL)
        return pdFAIL;

    // Create the queue for the requests
    oled_requests = xQueueCreate(2u, sizeof(oled_request_t));
    if (oled_requests == NULL)
        return pdFAIL;

    // Spawn oled_worker as a FreeRTOS task
    TaskHandle_t worker;
    if (xTaskCreate(oled_worker, "OLED", 2048u, NULL, tskIDLE_PRIORITY + 1u, &worker) != pdPASS)
    {
        // Release everything created and fail. The I2C bus stays up for the other tasks.
        vQueueDelete(oled_requests);
        oled_requests = NULL;
        return pdFAIL;
    }

    // Register the cli command to display text to the screen
    if (FreeRTOS_CLIRegisterCommand(&oled_cli) != pdPASS)
    {
        // Release everything created and fail. The I2C bus stays up for the other tasks.
        vTaskDelete(worker);
        vQueueDelete(oled_requests);
        oled_requests = NULL;
        return pdFAIL;
    }

    // Register additional ready cli command, continue with only oled_demo command if fails
    return FreeRTOS_CLIRegisterCommand(&oled_ready_cli);
}
