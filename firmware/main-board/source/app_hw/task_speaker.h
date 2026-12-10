#ifndef TASK_SPEAKER_H
#define TASK_SPEAKER_H

#include "main.h"

// Built-in sound effects. SOUND_TONE is a single raw tone (speaker_buzz).
typedef enum
{
    SOUND_TONE = 0,
    SOUND_PUTTING,      // soft repeating chime; loops until another sound or SOUND_STOP
    SOUND_MAKE,         // rising arpeggio, plays once
    SOUND_MISS,         // falling "wah-wah", plays once
    SOUND_STOP,         // silence whatever is playing
} speaker_sound_t;

// Struct used as message payload to pass requests to tasks
typedef struct
{
    speaker_sound_t sound;
    uint32_t frequency_hz;      // SOUND_TONE only
    uint32_t duration_ms;       // SOUND_TONE only
    uint16_t volume_percent;    // SOUND_TONE only
} speaker_msg_t;

// Expose speaker queue handle globally
extern QueueHandle_t xSpeakerQueue;
// Initializes all hardware and software dependencies for the speaker module
BaseType_t task_speaker_init(void);
// The task entry point
void task_speaker(void *argument);

// Start a sound effect from any task. Doesn't block; a new sound cuts off the
// one currently playing. Returns pdFAIL if the request queue is full.
BaseType_t speaker_play_sound(speaker_sound_t sound);

// Silence everything the speaker plays, including a sound already in progress.
// Sounds keep their timing while muted. Never blocks; starts unmuted at reset.
void speaker_set_muted(bool muted);
bool speaker_is_muted(void);

#endif
