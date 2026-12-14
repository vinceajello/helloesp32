#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define REMINDERS_DIR_PATH "/reminders"

/**
 * @brief Initialize the reminders storage directory on the microSD card (/reminders).
 *        Creates /reminders if it does not exist.
 *
 * @return true if reminders directory is ready for read/write, false on SD error.
 */
bool reminders_init();

/**
 * @brief Add a new reminder saved to /reminders/<reminder_id>.json.
 *
 * @param reminder_name Short reminder title.
 * @param reminder_text Reminder details/message.
 * @param reminder_date Target local date & time ("YYYY-MM-DD HH:MM:SS").
 * @return Confirmation message containing the generated reminder_id, or an error string.
 */
String add_reminder(const String& reminder_name, const String& reminder_text, const String& reminder_date);

/**
 * @brief Remove a reminder file by its reminder_id (e.g. "rem_1").
 *
 * @param reminder_id Reminder ID to delete.
 * @return true if removed, false if not found or on error.
 */
bool remove_reminder(const String& reminder_id);

/**
 * @brief List all active reminders in /reminders/.
 *
 * @return Formatted list of reminders (ID, name, text, date), or "(No reminders found)".
 */
String list_reminders();

/**
 * @brief Attach Gemini Live functionDeclarations for add_reminder, remove_reminder,
 *        and list_reminders to a setup cJSON object.
 */
void reminders_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute a reminders tool call by name and JSON arguments.
 *
 * @param name Tool name ("add_reminder", "remove_reminder", or "list_reminders").
 * @param args JSON object of tool arguments (may be nullptr).
 * @return Result string to send back in Gemini toolResponse.
 */
String reminders_execute(const char* name, cJSON* args);
