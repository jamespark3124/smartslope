#include "task_speaker.h"
#include "ece453_pins.h"
#include <math.h>
#include <string.h>

// Function to parse, validate, and send cli command to queue
static BaseType_t speaker_buzz_command(char *output, size_t output_size, const char *command);
static BaseType_t speaker_sound_command(char *output, size_t output_size, const char *command);

// Defines the speaker_buzz command
static const CLI_Command_Definition_t speaker_command = {
    "speaker_buzz", "speaker_buzz <freq_hz> <duration_ms> <volume_percent>: play a tone\r\n",
    speaker_buzz_command, 3
};

// Defines the sound command (test the sound effects from the console)
static const CLI_Command_Definition_t sound_command = {
    "sound", "sound <putting|make|miss|stop>: play a sound effect\r\n",
    speaker_sound_command, 1
};

// MCU DAC pin (IO_1 on the carrier board)
#define PIN_DAC_OUT PIN_IO_1

// Sine table size
#define SINE_TABLE_SIZE 256u

// The input clock frequency
#define TIMER_CLOCK_HZ 1000000u
// 1Mhz / 48 Khz
// number of timer clock ticks that elapse before the hardware timer triggers an interrupt
#define TIMER_PERIOD_TICKS 22u

// The derived audio sampling frequency in Hertz (New DAC value written every 5.33 mS)
#define SAMPLE_RATE_HZ (TIMER_CLOCK_HZ / TIMER_PERIOD_TICKS)

// Testing showed the hardware was unstable above an amplitude of 6,400
#define SPEAKER_MAX_AMPLITUDE 6400.0f

// Maximum accepted tone frequency is half the sample rate (Nyquist limit)
#define MAX_TONE_HZ ((uint32_t)SAMPLE_RATE_HZ / 2u)

// Volume for the sound effects. The bench notes (docs/speaker-bringup.md)
// show 100% can trip the amp's undervoltage fault, so stay well below it.
// 75% was uncomfortably loud in use.
#define SOUND_VOLUME_PERCENT    35u
#define PUTTING_VOLUME_PERCENT  15u

// One note of a sound effect; frequency 0 is a rest (silence)
typedef struct
{
    uint16_t frequency_hz;
    uint16_t duration_ms;
} note_t;

// Note frequencies (Hz). Kept below the speaker's loudest range (~2-3.7 kHz)
// because notes up there sound shrill.
#define NOTE_G5  784
#define NOTE_C6  1047
#define NOTE_E6  1319
#define NOTE_F6  1397
#define NOTE_FS6 1480
#define NOTE_G6  1568
#define REST     0

// Soft two-note chime, then a pause; repeats while the user is putting
static const note_t sound_putting[] = {
    {NOTE_C6, 80}, {REST, 120}, {NOTE_E6, 80}, {REST, 1220},
};

// Rising C-major arpeggio for a made putt
static const note_t sound_make[] = {
    {NOTE_G5, 120}, {NOTE_C6, 120}, {NOTE_E6, 120}, {NOTE_G6, 400},
};

// Falling "wah-wah" for a missed putt
static const note_t sound_miss[] = {
    {NOTE_G6, 250}, {NOTE_FS6, 250}, {NOTE_F6, 250}, {NOTE_E6, 600},
};

#define NOTE_COUNT(x) (sizeof(x) / sizeof((x)[0]))

QueueHandle_t xSpeakerQueue;

// Static persistent private local variables
static cyhal_dac_t dac;
static cyhal_timer_t timer;
static uint16_t sine_lut[SINE_TABLE_SIZE];
static volatile uint16_t speaker_volume_percent = 100;
static volatile bool speaker_muted;
static volatile uint32_t phase_accumulator;
static volatile uint32_t phase_increment;

static void timer_callback(void *arg, cyhal_timer_event_t event)
{
    (void)arg;
    (void)event;

    // Prevents cyhal_dac_write() from consuming 100% CPU time when idle.
    if (phase_increment == 0)
    {
        return;
    }

    uint8_t index = (uint8_t)(phase_accumulator >> 24);
    int32_t centered_sample = (int32_t)sine_lut[index] - 32768;
    // Muted: hold the DAC at its midpoint, which is silence at the amplifier
    int32_t volume = speaker_muted ? 0 : speaker_volume_percent;
    int32_t scaled_sample = centered_sample * volume / 100;
    cyhal_dac_write(&dac, (uint16_t)(32768 + scaled_sample));
    phase_accumulator += phase_increment;
}

BaseType_t task_speaker_init(void)
{
    cy_rslt_t result;

    // Create the Queue
    xSpeakerQueue = xQueueCreate(8, sizeof(speaker_msg_t));
    if (xSpeakerQueue == NULL) return pdFAIL;
    // Register the speaker_buzz and sound commands
    if (FreeRTOS_CLIRegisterCommand(&speaker_command) != pdPASS) return pdFAIL;
    if (FreeRTOS_CLIRegisterCommand(&sound_command) != pdPASS) return pdFAIL;

    // Initialize the DAC
    result = cyhal_dac_init(&dac, PIN_DAC_OUT);
    if (result != CY_RSLT_SUCCESS) return pdFAIL;

    // Sine wave lookup table (LUT) generation
    for (uint32_t i = 0; i < SINE_TABLE_SIZE; ++i)
    {
        // 2*pi*(i/256) for each i = 0...255
        float angle = 6.28318530718f * (float)i / (float)SINE_TABLE_SIZE;
        // 32768 + max amp * sin(theta) (32768 shifts the sine wave upward into pure positive numbers)
        sine_lut[i] = (uint16_t)(32768.0f + SPEAKER_MAX_AMPLITUDE * sinf(angle));
    }

    // Hardware timer for 
    const cyhal_timer_cfg_t cfg = {
        .compare_value = 0,
        .period = TIMER_PERIOD_TICKS - 1u, // 21 not 22 because starts at 0
        .direction = CYHAL_TIMER_DIR_UP,
        .is_compare = false,
        .is_continuous = true, // runs timer indefinetly
        .value = 0
    };

    // Initialize the timer
    result = cyhal_timer_init(&timer, NC, NULL);
    if (result != CY_RSLT_SUCCESS) return pdFAIL;

    // Set .period and .is_continuous settings into the timer peripheral registers.
    result = cyhal_timer_configure(&timer, &cfg);
    if (result != CY_RSLT_SUCCESS) return pdFAIL;

    // Configures the timer clock to run at 1 MHz
    result = cyhal_timer_set_frequency(&timer, TIMER_CLOCK_HZ);
    if (result != CY_RSLT_SUCCESS) return pdFAIL;

    // Register timer_callback pointer to timer interrupt 
    cyhal_timer_register_callback(&timer, timer_callback, NULL);
    // Enable the interrupt
    cyhal_timer_enable_event(&timer, CYHAL_TIMER_IRQ_TERMINAL_COUNT, 5, true);
    
    // Anti-pop pre charge & timer start
    Cy_SysLib_Delay(10);
    cyhal_dac_write(&dac, 32768u);
    result = cyhal_timer_start(&timer);
    return result == CY_RSLT_SUCCESS ? pdPASS : pdFAIL;
}

/////////////////////////////////////////////////////////////////
// Handler callback function for the FreeRTOS-CLI
/////////////////////////////////////////////////////////////////
static BaseType_t speaker_buzz_command(char *output, size_t output_size, const char *command)
{
    BaseType_t length;

    // Retrieve and validate the frequency parameter
    const char *frequency = FreeRTOS_CLIGetParameter(command, 1, &length);
    if (frequency == NULL || length <= 0 || length >= 12)
    {
        snprintf(output, output_size, "Usage: speaker_buzz <freq_hz> <duration_ms> <volume_percent>\r\n");
        return pdFALSE;
    }
    char number[12];
    memcpy(number, frequency, (size_t)length);
    number[length] = '\0'; // Copies the argument into a temporary local array and null terminates
    char *end;
    unsigned long hz = strtoul(number, &end, 10); // Converts string to integer
    if (*end != '\0' || hz == 0 || hz > MAX_TONE_HZ)
    {
        snprintf(output, output_size, "Frequency must be 1..%lu Hz.\r\n", (unsigned long)MAX_TONE_HZ);
        return pdFALSE;
    }

    // Retrieve and validate the duration (in ms) parameter
    const char *duration = FreeRTOS_CLIGetParameter(command, 2, &length);
    if (duration == NULL || length <= 0 || length >= 12)
    {
        snprintf(output, output_size, "Usage: speaker_buzz <freq_hz> <duration_ms> <volume_percent>\r\n");
        return pdFALSE;
    }
    memcpy(number, duration, (size_t)length);
    number[length] = '\0'; // Copies the argument into a temporary local array and null terminates
    unsigned long ms = strtoul(number, &end, 10); // Converts string to integer
    if (*end != '\0' || ms == 0 || ms > 60000)
    {
        snprintf(output, output_size, "Duration must be 1..60000 ms.\r\n");
        return pdFALSE;
    }

    // Retrieve and validate the volume parameter
    const char *volume = FreeRTOS_CLIGetParameter(command, 3, &length);
    if (volume == NULL || length <= 0 || length >= 4)
    {
        snprintf(output, output_size, "Usage: speaker_buzz <freq_hz> <duration_ms> <volume_percent>\r\n");
        return pdFALSE;
    }
    memcpy(number, volume, (size_t)length);
    number[length] = '\0'; // Copies the argument into a temporary local array and null terminates
    unsigned long percent = strtoul(number, &end, 10); // Converts string to integer
    if (*end != '\0' || percent > 100)
    {
        snprintf(output, output_size, "Volume must be 0..100 percent.\r\n");
        return pdFALSE;
    }

    // Pack values extracted int ospeaker_msg_t struct
    speaker_msg_t message = {
        .sound = SOUND_TONE,
        .frequency_hz = (uint32_t)hz,
        .duration_ms = (uint32_t)ms,
        .volume_percent = (uint16_t)percent
    };
    // Non-blocking queue send, because CLI is interactive so need xQueueSend to fail if full
    if (xSpeakerQueue == NULL || xQueueSend(xSpeakerQueue, &message, 0) != pdPASS)
    {
        snprintf(output, output_size, "Speaker busy; request was not queued.\r\n");
        return pdFALSE;
    }
    snprintf(output, output_size, "Queued %lu Hz for %lu ms at %lu%%  volume.\r\n", hz, ms, percent);
    return pdFALSE;
}

/////////////////////////////////////////////////////////////////
// Handler for the 'sound' CLI command
/////////////////////////////////////////////////////////////////
static BaseType_t speaker_sound_command(char *output, size_t output_size, const char *command)
{
    BaseType_t length;
    const char *name = FreeRTOS_CLIGetParameter(command, 1, &length);
    speaker_sound_t sound;

    if (name != NULL && length == 7 && strncmp(name, "putting", 7) == 0)    sound = SOUND_PUTTING;
    else if (name != NULL && length == 4 && strncmp(name, "make", 4) == 0)  sound = SOUND_MAKE;
    else if (name != NULL && length == 4 && strncmp(name, "miss", 4) == 0)  sound = SOUND_MISS;
    else if (name != NULL && length == 4 && strncmp(name, "stop", 4) == 0)  sound = SOUND_STOP;
    else
    {
        snprintf(output, output_size, "Usage: sound <putting|make|miss|stop>\r\n");
        return pdFALSE;
    }

    snprintf(output, output_size, speaker_play_sound(sound) == pdPASS ?
             "Sound queued.\r\n" : "Speaker busy; request was not queued.\r\n");
    return pdFALSE;
}

/////////////////////////////////////////////////////////////////
// Playback helpers (speaker task only)
/////////////////////////////////////////////////////////////////

// Start a tone (or silence for frequency 0). The phase keeps running between
// notes so the waveform doesn't jump.
static void speaker_output(uint32_t frequency_hz, uint16_t volume_percent)
{
    if (frequency_hz == 0)
    {
        phase_increment = 0;
        cyhal_dac_write(&dac, 32768u);  // park at the midpoint
        return;
    }

    // Variable read by timer_callback() to scale outgoing DAC signal
    speaker_volume_percent = volume_percent;
    // Converts human-readable frequency into 32-bit step size added each timer interrupt tick
    phase_increment = (uint32_t)((((uint64_t)frequency_hz << 32) * TIMER_PERIOD_TICKS) / TIMER_CLOCK_HZ);
}

// Keep the current output for duration_ms. Returns false early if a sound
// effect or stop request arrives (it stays in the queue for the main loop).
// Raw tones from speaker_buzz don't interrupt; they wait their turn.
static bool speaker_hold(uint32_t duration_ms)
{
    TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(duration_ms);
    speaker_msg_t next;

    for (;;)
    {
        TickType_t remaining = end - xTaskGetTickCount();
        if ((int32_t)remaining <= 0)
        {
            return true;
        }
        if (xQueuePeek(xSpeakerQueue, &next, remaining) != pdPASS)
        {
            return true;            // timed out: note finished normally
        }
        if (next.sound != SOUND_TONE)
        {
            return false;           // preempted by a sound effect / stop
        }
        // A queued raw tone doesn't interrupt: finish this note, then return
        remaining = end - xTaskGetTickCount();
        if ((int32_t)remaining > 0)
        {
            vTaskDelay(remaining);
        }
        return true;
    }
}

// Play a list of notes once. Returns false if it was cut off.
static bool speaker_play_notes(const note_t *notes, size_t count, uint16_t volume_percent)
{
    for (size_t i = 0; i < count; i++)
    {
        speaker_output(notes[i].frequency_hz, volume_percent);
        if (!speaker_hold(notes[i].duration_ms))
        {
            return false;
        }
    }
    return true;
}

void task_speaker(void *argument)
{
    speaker_msg_t message;
    (void)argument;

    // Infinite loop to process incoming work
    for (;;)
    {
        // Wait for message (suspends the task until one arrives)
        if (xQueueReceive(xSpeakerQueue, &message, portMAX_DELAY) != pdPASS)
            continue;

        switch (message.sound)
        {
            case SOUND_TONE:
                // Safe handling to ensure all user-input values are valid
                if (message.frequency_hz == 0 || message.frequency_hz > MAX_TONE_HZ ||
                    message.duration_ms == 0 || message.volume_percent > 100)
                    break;
                speaker_output(message.frequency_hz, message.volume_percent);
                vTaskDelay(pdMS_TO_TICKS(message.duration_ms));
                break;

            case SOUND_PUTTING:
                // Loop until something else is requested
                while (speaker_play_notes(sound_putting, NOTE_COUNT(sound_putting), PUTTING_VOLUME_PERCENT))
                {
                }
                break;

            case SOUND_MAKE:
                speaker_play_notes(sound_make, NOTE_COUNT(sound_make), SOUND_VOLUME_PERCENT);
                break;

            case SOUND_MISS:
                speaker_play_notes(sound_miss, NOTE_COUNT(sound_miss), SOUND_VOLUME_PERCENT);
                break;

            case SOUND_STOP:
            default:
                break;
        }

        // Silence and park the output at the midpoint of the waveform
        speaker_output(0, 0);
    }
}

void speaker_set_muted(bool muted)
{
    speaker_muted = muted;
}

bool speaker_is_muted(void)
{
    return speaker_muted;
}

BaseType_t speaker_play_sound(speaker_sound_t sound)
{
    speaker_msg_t message = {.sound = sound};

    if (xSpeakerQueue == NULL || sound == SOUND_TONE)
    {
        return pdFAIL;
    }
    // Front of the queue so it cuts in ahead of any waiting tones
    return xQueueSendToFront(xSpeakerQueue, &message, 0);
}
