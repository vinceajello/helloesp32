#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define TIMERS_DIR_PATH "/timers"

/**
 * @brief Initialize the timers storage directory on the microSD card (/timers).
 *        Creates /timers if it does not exist.
 *
 * @return true if timers directory is ready for read/write, false on SD error.
 */
bool timers_init();

/**
 * @brief Add a new timer saved to /timers/<timer_id>.json.
 *        If duration_seconds > 0, timer_date is computed as (now + duration_seconds).
 *        Otherwise timer_date ("YYYY-MM-DD HH:MM:SS") is used directly.
 *
 * @param timer_name Short label for the timer (e.g. "Pasta").
 * @param duration_seconds Optional countdown duration in seconds.
 * @param timer_date Optional explicit local target date & time ("YYYY-MM-DD HH:MM:SS").
 * @return Confirmation message containing the generated timer_id and target timer_date, or an error string.
 */
String add_timer(const String& timer_name, int duration_seconds = 0, const String& timer_date = "");

/**
 * @brief Remove a timer file by its timer_id (e.g. "tmr_1").
 *
 * @param timer_id Timer ID to delete.
 * @return true if removed, false if not found or on error.
 */
bool remove_timer(const String& timer_id);

/**
 * @brief List all active timers in /timers/.
 *
 * @return Formatted list of timers (ID, name, target date), or "(No timers found)".
 */
String list_timers();

/**
 * @brief Attach Gemini Live functionDeclarations for add_timer, remove_timer,
 *        and list_timers to a setup cJSON object.
 */
void timers_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute a timers tool call by name and JSON arguments.
 *
 * @param name Tool name ("add_timer", "remove_timer", or "list_timers").
 * @param args JSON object of tool arguments (may be nullptr).
 * @return Result string to send back in Gemini toolResponse.
 */
String timers_execute(const char* name, cJSON* args);
