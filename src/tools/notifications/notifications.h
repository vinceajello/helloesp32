#pragma once

#include <Arduino.h>
#include <cJSON.h>

#define NOTIFICATIONS_DIR_PATH "/notifications"

/**
 * @brief Initialize /notifications directory on the microSD card, update the UI
 *        notification dot, and start the background watchdog task that monitors
 *        /reminders and /timers.
 *
 * @return true if initialized and watchdog started, false on SD error.
 */
bool notifications_init();

/**
 * @brief Return the number of pending notifications currently in /notifications.
 */
int notifications_count();

/**
 * @brief Read notifications from /notifications.
 *        If notification_id is empty, returns all pending notifications.
 *        If notification_id is provided (e.g. "ntf_1"), returns that specific notification.
 */
String read_notification(const String& notification_id = "");

/**
 * @brief Remove a single notification by its notification_id (e.g. "ntf_1").
 */
bool remove_notification(const String& notification_id);

/**
 * @brief Remove all notifications in /notifications.
 * @return Number of notifications deleted.
 */
int clear_notifications();

/**
 * @brief Attach Gemini Live functionDeclarations for read_notification,
 *        remove_notification, and clear_notifications to a setup cJSON object.
 */
void notifications_add_declarations(cJSON* setup_obj);

/**
 * @brief Execute a notifications tool call by name and JSON arguments.
 *
 * @param name Tool name ("read_notification", "remove_notification", or "clear_notifications").
 * @param args JSON object of tool arguments (may be nullptr).
 * @return Result string to send back in Gemini toolResponse.
 */
String notifications_execute(const char* name, cJSON* args);
