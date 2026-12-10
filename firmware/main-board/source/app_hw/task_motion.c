/** Putt sequencing: a BLE motion event (ball dispensed) locks the actuators
 * and shows Ready; a putt made or missed unlocks them, shows the result and
 * tells the dispenser it may release the next ball. The camera (through the
 * phone) says when a putt has ended and the load cell says when a ball went in;
 * resolve_putt() combines them into one result per putt. One worker handles every
 * event so the lock and reset steps never interleave.
 */
#include "task_motion.h"
#include "task_actuator_control.h"
#include "task_oled.h"
#include "task_speaker.h"
#include "task_eeprom.h"
#include "task_ble.h"
#include "task_loadcell.h"
#include "task_console.h"

/* After the camera says the putt ended, how long the load cell gets to notice a
 * ball (it needs about 0.25 s) before the putt is a miss. */
#define PUTT_SETTLE_MS 400u
#define PUTT_CHECK_MS 10u

typedef enum
{
    PUTT_EVENT_MOTION,
    PUTT_EVENT_MADE,
    PUTT_EVENT_MISSED,
    PUTT_EVENT_RESET,
    PUTT_EVENT_STATS_RESET
} putt_event_type_t;

typedef struct
{
    putt_event_type_t type;
    uint16_t sequence;
    TickType_t received_tick;
} putt_event_t;

static QueueHandle_t putt_events;
/* Putt state, shared between tasks; access in a critical section. */
/* Set by the first motion of a putt; cleared once its result is handled. */
static bool motion_latched;
/* Set once the current putt has a result or is being cancelled, so nothing can
 * score it again; cleared when the next putt starts. */
static bool result_posted;
static bool ball_seen;
static bool end_seen;
static TickType_t end_tick;
static putt_result_t last_result;

/* Dispense-ready sequence: one per finished putt (made, missed or reset), so
 * the dispenser sees a new value every time. Not a putt count; the EEPROM
 * keeps that. */
static uint16_t putts_finished;

BaseType_t task_motion_post(uint16_t sequence)
{
    if (putt_events == NULL)
        return pdFAIL;
    putt_event_t event = {
        .type = PUTT_EVENT_MOTION, .sequence = sequence,
        .received_tick = xTaskGetTickCount()
    };
    taskENTER_CRITICAL();
    BaseType_t result = pdPASS;
    if (!motion_latched)
    {
        result = xQueueSend(putt_events, &event, 0u);
        if (result == pdPASS)
        {
            motion_latched = true;
            result_posted = false;
            ball_seen = false;
            end_seen = false;
            last_result = PUTT_RESULT_NONE;
        }
    }
    taskEXIT_CRITICAL();
    return result;
}

bool task_motion_putt_in_play(void)
{
    taskENTER_CRITICAL();
    bool in_play = motion_latched && !result_posted;
    taskEXIT_CRITICAL();
    return in_play;
}

void task_motion_ball_detected(void)
{
    taskENTER_CRITICAL();
    if (motion_latched && !result_posted)
        ball_seen = true;
    taskEXIT_CRITICAL();
}

BaseType_t task_motion_putt_ended(void)
{
    if (!task_loadcell_is_live())
    {
        task_print_warning("Putt end rejected: load cell not responding.\r\n");
        return pdFAIL;
    }
    TickType_t now = xTaskGetTickCount();
    taskENTER_CRITICAL();
    bool accepted = motion_latched && !result_posted;
    if (accepted && !end_seen)
    {
        end_seen = true;
        end_tick = now;
    }
    taskEXIT_CRITICAL();
    if (accepted)
        task_print_info("Camera: putt ended; checking the load cell.\r\n");
    else
        task_print_warning("Putt end rejected: no putt in play or already scored.\r\n");
    return accepted ? pdPASS : pdFAIL;
}

putt_result_t task_motion_last_result(void)
{
    taskENTER_CRITICAL();
    putt_result_t result = last_result;
    taskEXIT_CRITICAL();
    return result;
}

/* Console commands only: not limited to a putt in play. */
static BaseType_t post_result(putt_event_type_t type)
{
    if (putt_events == NULL)
        return pdFAIL;
    putt_event_t event = {.type = type, .received_tick = xTaskGetTickCount()};
    taskENTER_CRITICAL();
    BaseType_t result = xQueueSend(putt_events, &event, 0u);
    if (result == pdPASS)
        result_posted = true;
    taskEXIT_CRITICAL();
    return result;
}

BaseType_t task_motion_manual_miss(void)
{
    if (putt_events == NULL)
        return pdFAIL;
    putt_event_t event = {.type = PUTT_EVENT_MISSED, .received_tick = xTaskGetTickCount()};
    taskENTER_CRITICAL();
    BaseType_t result = pdFAIL;
    if (motion_latched && !result_posted)
    {
        result = xQueueSend(putt_events, &event, 0u);
        if (result == pdPASS)
            result_posted = true;
    }
    taskEXIT_CRITICAL();
    if (result == pdPASS)
        task_print_info("Manual miss from the phone queued.\r\n");
    else
        task_print_warning("Manual miss rejected: no putt in play or result already queued.\r\n");
    return result;
}

BaseType_t task_motion_stats_reset(void)
{
    if (putt_events == NULL)
        return pdFAIL;
    putt_event_t event = {.type = PUTT_EVENT_STATS_RESET, .received_tick = xTaskGetTickCount()};
    return xQueueSend(putt_events, &event, 0u);
}

BaseType_t task_motion_reset(void)
{
    if (putt_events == NULL)
        return pdFAIL;
    putt_event_t event = {.type = PUTT_EVENT_RESET, .received_tick = xTaskGetTickCount()};
    taskENTER_CRITICAL();
    BaseType_t result = xQueueSend(putt_events, &event, 0u);
    /* A cancelled putt must not be scored while the reset waits its turn. */
    if (result == pdPASS)
        result_posted = true;
    taskEXIT_CRITICAL();
    return result;
}

static void handle_motion(const putt_event_t *event)
{
    task_actuator_request_lock();
    task_print_info("Motion %u: actuator lock requested; Ready after one second.\r\n",
                    (unsigned)event->sequence);
    /* Never report Ready while the brake write is still failing.
     * Confirmation is successful I2C completion, not mechanical feedback.
     */
    while (!task_actuator_lock_confirmed())
        vTaskDelay(pdMS_TO_TICKS(20u));
    TickType_t elapsed = xTaskGetTickCount() - event->received_tick;
    if (elapsed < pdMS_TO_TICKS(1000u))
        vTaskDelay(pdMS_TO_TICKS(1000u) - elapsed);
    while (task_oled_show_ready(pdMS_TO_TICKS(100u)) != pdPASS)
        vTaskDelay(pdMS_TO_TICKS(100u));
    task_print_info("Motion Ready screen queued; actuators locked until the putt is scored.\r\n");
}

/* Shared end-of-putt reset, and the only place putts are counted. */
static void handle_putt_result(bool made, bool record)
{
    taskENTER_CRITICAL();
    last_result = made ? PUTT_RESULT_MADE : PUTT_RESULT_MISSED;
    taskEXIT_CRITICAL();
    ++putts_finished;
    speaker_play_sound(made ? SOUND_MAKE : SOUND_MISS);
    if (record && eeprom_putt_record(made) != pdPASS)
        task_print_error("Putt %s could not be saved to the EEPROM.\r\n", made ? "make" : "miss");
    task_actuator_request_unlock();
    while ((made ? task_oled_show_putt_made(pdMS_TO_TICKS(100u))
                 : task_oled_show_putt_missed(pdMS_TO_TICKS(100u))) != pdPASS)
        vTaskDelay(pdMS_TO_TICKS(100u));
    task_ble_send_dispense_ready(putts_finished);
    /* Re-arm last, after the reset is queued, so the next ball starts a new putt. */
    taskENTER_CRITICAL();
    motion_latched = false;
    taskEXIT_CRITICAL();
    task_print_info("Putt %s: actuators unlocking, dispenser released (sequence=%u).\r\n",
                    made ? "made" : "missed", (unsigned)putts_finished);
}

static void handle_reset(void)
{
    task_actuator_request_unlock();
    while (task_actuator_is_locked())
        vTaskDelay(pdMS_TO_TICKS(20u));
    /* Release the dispenser too, or it keeps its LED off and its stepper
     * locked waiting for a putt that was cancelled. This only re-arms it; it
     * releases a ball only when the player waves again. */
    ++putts_finished;
    task_ble_send_dispense_ready(putts_finished);
    taskENTER_CRITICAL();
    motion_latched = false;
    taskEXIT_CRITICAL();
    task_print_info("Putt cancelled: actuators unlocked, dispenser re-armed (sequence=%u); "
                    "no putt counted.\r\n", (unsigned)putts_finished);
}

/* Scores a make as soon as the load cell sees a ball, or a miss once the camera
 * says the putt ended and no ball turned up. Claiming the
 * result in the same critical section as the decision is what limits a putt to
 * one make or miss. */
static void resolve_putt(void)
{
    bool scored = false;
    bool made = false;
    taskENTER_CRITICAL();
    TickType_t now = xTaskGetTickCount();
    if (motion_latched && !result_posted)
    {
        made = ball_seen;
        scored = made ||
                 (end_seen && (now - end_tick) >= pdMS_TO_TICKS(PUTT_SETTLE_MS));
        if (scored)
            result_posted = true;
    }
    taskEXIT_CRITICAL();
    if (scored)
        handle_putt_result(made, true);
}

static void putt_worker(void *argument)
{
    (void)argument;
    putt_event_t event;
    for (;;)
    {
        if (xQueueReceive(putt_events, &event, pdMS_TO_TICKS(PUTT_CHECK_MS)) != pdPASS)
        {
            resolve_putt();
            continue;
        }
        if (event.type == PUTT_EVENT_MOTION)
            handle_motion(&event);
        else if (event.type == PUTT_EVENT_MADE)
            handle_putt_result(true, false);    /* console bench test: not counted */
        else if (event.type == PUTT_EVENT_MISSED)
            handle_putt_result(false, true);
        else if (event.type == PUTT_EVENT_STATS_RESET)
        {
            /* Done here rather than in the BLE callback because the EEPROM
             * request waits for the SPI write. The game state is untouched. */
            if (eeprom_putt_reset() == pdPASS)
                task_print_info("Putt stats cleared from the phone.\r\n");
            else
                task_print_error("Putt stats reset could not be saved to the EEPROM.\r\n");
        }
        else
            handle_reset();
    }
}

/* Bench test without the load cell: runs the putt-made reset and sound (no
 * EEPROM count). */
static BaseType_t putt_made_command(char *output, size_t size, const char *command)
{
    (void)command;
    snprintf(output, size, post_result(PUTT_EVENT_MADE) == pdPASS ?
             "Putt-made reset queued.\r\n" : "Putt queue full; retry.\r\n");
    return pdFALSE;
}

static const CLI_Command_Definition_t putt_made_cli = {
    "putt_made", "putt_made: play make sound, unlock actuators, show Putt Made, release dispenser\r\n",
    putt_made_command, 0
};

/* Ends the putt as a miss; unlike putt_made this also counts it in the EEPROM. */
static BaseType_t putt_miss_command(char *output, size_t size, const char *command)
{
    (void)command;
    snprintf(output, size, post_result(PUTT_EVENT_MISSED) == pdPASS ?
             "Putt-miss reset queued.\r\n" : "Putt queue full; retry.\r\n");
    return pdFALSE;
}

static const CLI_Command_Definition_t putt_miss_cli = {
    "putt_miss", "putt_miss: record a miss, play miss sound, unlock actuators, show Putt Missed, release dispenser\r\n",
    putt_miss_command, 0
};

BaseType_t task_motion_init(void)
{
    if (putt_events != NULL)
        return pdFAIL;
    /* Room for a motion and a putt-made event queued behind a slow lock. */
    putt_events = xQueueCreate(4u, sizeof(putt_event_t));
    if (putt_events == NULL)
        return pdFAIL;
    if (xTaskCreate(putt_worker, "Motion", 512u, NULL,
                    tskIDLE_PRIORITY + 2u, NULL) != pdPASS)
    {
        vQueueDelete(putt_events);
        putt_events = NULL;
        return pdFAIL;
    }
    if (FreeRTOS_CLIRegisterCommand(&putt_made_cli) != pdPASS)
        return pdFAIL;
    return FreeRTOS_CLIRegisterCommand(&putt_miss_cli);
}
